// gpu_world_objects.cpp — 新しい世界(GpuWorld)が物(GpuPhysics)を持つ所(T-1685 = T-1641 段 a・ADR-0659 Proposed。R-13a の関門 2)。
//
// GpuWorldOptions::physicsScene があれば、作る時に物の物理(sim/gpu_physics)を作り、最初のフレームで物の初めの状態を置く。
// 刻む単位(単位 1)のセルの段の後ろで物を 1 刻み進め、物の状態のハッシュ(仮の世界と同じ式)を刻みの要約の欄へ書く
// (shaders/sim/gpu_world_bodies.hlsl → WorldTickSummary::bodyHash)。物の状態(GpuPhysics::StateBuffers)は状態の置き場(StateSpans)に
// 入るので、セーブポイントと早送りはセルと同じ形(1 KiB のチャンク)で写す。写した後は物の刻みの位置(CPU の側)をそのティックへ戻す。
// 物の場面が無い世界は何もしない(0 パス・状態の置き場もハッシュも前と同じ)。
// 段 b(T-1686・ADR-0660): 押すコマンドはそのままリングへ入れ(TakeFrameCommands)、刻みの単位 0 のセルの段の前に物へ当てる
// (shaders/sim/gpu_world_bodies.hlsl の ApplyWorldPushes)。物の重力は世界の表の環境の値に従う(表を替えるたび = 差し替え・
// セーブポイントの表へ戻す・写す元の表へ、の全部が RecordTableChange を通る)。
// まだの所(T-1641 の段 c): 物とセルの間(物がセルを押す・物の熱)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include <array>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"
#include "sim/world_physics.h"

namespace bicameral::sim {
    namespace {

        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;

        void GlobalUavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

    }  // namespace

    std::expected<void, std::string> GpuWorld::CreateObjects(ID3D12Device5* device) {
        const PhysicsScene* scene = m_options.physicsScene;
        m_options.physicsScene = nullptr;  // 作る時だけ読む(呼ぶ側の場面を持ち続けない)
        if (scene == nullptr)
            return {};

        auto physics = GpuPhysics::Create(device, *scene, m_options.physicsParameters, m_options.physicsOptions);
        if (!physics)
            return std::unexpected("新しい世界の物の物理を作れない: " + physics.error());

        m_physics = std::make_unique<GpuPhysics>(std::move(*physics));

        const auto shader = gpu::LoadShader("sim/gpu_world_summarize_bodies.cso");
        if (!shader)
            return std::unexpected("新しい世界の物の状態のハッシュの段を読めない");

        m_summarizeBodiesPipeline = gpu::CreateComputePipeline(device, m_box.Nest().RootSignature(), *shader);
        if (!m_summarizeBodiesPipeline)
            return std::unexpected("新しい世界の物の状態のハッシュの段を作れない");

        // --- 押す段(T-1686)。力積の式は物を作った時の 1 秒あたりの小刻みの数を使う(仮の世界の m_physicsRate と同じ)---
        const auto pushShader = gpu::LoadShader("sim/gpu_world_apply_pushes.cso");
        if (!pushShader)
            return std::unexpected("新しい世界の押す段を読めない");

        m_applyPushesPipeline = gpu::CreateComputePipeline(device, m_box.Nest().RootSignature(), *pushShader);
        if (!m_applyPushesPipeline)
            return std::unexpected("新しい世界の押す段を作れない");

        m_physicsRate = physics::PxStepRate(m_options.physicsParameters);

        return {};
    }

    // 刻み tick の単位 0 のセルの段(RecordApply)の前: リングの先頭から刻み tick の押すコマンドを物へ当てる(物が無ければ 0 パス)。
    // セルの段はリングの先頭を進めるので、その前に読む(押すコマンドはセルの段では何もしない型 = 読み飛ばされる)
    void GpuWorld::RecordObjectsCommands(ID3D12GraphicsCommandList10* list, uint64_t tick) {
        if (!m_physics)
            return;

        GlobalUavBarrier(list);  // 前の段(足したコマンド・前の刻みの物の段)がリングと物を書き終える
        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_commandRing->GetGPUVirtualAddress(), m_physics->Bodies()->GetGPUVirtualAddress());
        nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_applyPushesPipeline.Get(), 1,
                                    {m_physics->BodyCount(), static_cast<uint32_t>(tick),
                                     static_cast<uint32_t>(tick >> 32), static_cast<uint32_t>(m_physicsRate)});
    }

    // 表を替える時(RecordTableChange・今の表 m_table を替える前): 環境の重力が変われば、次に記録する物の刻みから新しい重力
    // (仮の世界の ProbeSim::ApplyEnvironment と同じ決まり。差し替えは刻み t の単位 0・物の刻み t は単位 1 なので、刻み t から替わる =
    // --check-physics の CPU の物理と同じ)。戻す・写すも表を替えるので、物の重力はいつも今の表の重力のまま
    void GpuWorld::ChangeObjectsGravity(const BakedReactionTable& table) {
        if (!m_physics ||
            table.environment.gravityMicrometersPerSecond2 == m_table.environment.gravityMicrometersPerSecond2)
            return;

        Log(Channel::Sim, Level::Info, "新しい世界の物: 表の差し替えの刻みから重力を {} µm/s² にする(表の環境の値)",
            table.environment.gravityMicrometersPerSecond2);
        m_physics->SetGravity(PhysicsGravityFor(table.environment));
    }

    void GpuWorld::RecordObjectsUpload(ID3D12GraphicsCommandList10* list) {
        if (m_physics)
            m_physics->RecordInitialize(list, m_ring.GpuAddress());
    }

    // 物はまだセルを読まない・書かない(段 c)ので、セルの段との間に順の約束は無い。物の刻みの番号は世界のティックと同じ
    // (仮の世界の物理の単位と同じ約束。ずれたらログ)。物の物理は自分のルート署名で記録するので、後ろの段(要約)は結び直す
    // (GpuMultires の外の段はいつも結び直す)
    bool GpuWorld::RecordObjectsTick(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex,
                                     uint64_t tick) {
        if (!m_physics)
            return true;

        if (m_physics->Tick() != tick)
            Log(Channel::Sim, Level::Error, "新しい世界の物の刻みがティックとずれた: 物 {} ティック {}",
                m_physics->Tick(), tick);

        m_physics->RecordStep(list, m_ring.GpuAddress());
        GlobalUavBarrier(list);

        // --- 物の状態のハッシュ(S(tick + 1))をこのティックの要約へ ---
        GpuMultires& nest = m_box.Nest();
        const uint64_t stateTick = tick + 1;
        const D3D12_GPU_VIRTUAL_ADDRESS summary = m_slots[slot].summaries->GetGPUVirtualAddress() +
                                                  (uint64_t{summaryIndex} * SUMMARY_BYTES);
        nest.SetExternalViews(summary, m_physics->Bodies()->GetGPUVirtualAddress());
        nest.RecordExternalDispatch(
            list, m_ring.GpuAddress(), m_summarizeBodiesPipeline.Get(), 1,
            {m_physics->BodyCount(), static_cast<uint32_t>(stateTick), static_cast<uint32_t>(stateTick >> 32), 0});
        return true;
    }

    // 物の刻みの位置(CPU の側)だけを戻す。組の枠(half)は小刻みごとに入れ替わる(初めは 1。GpuPhysics::RecordSubstep)ので、
    // ティック tick の境界の枠は tick × 小刻みの数の偶奇で決まる。重力は今のまま(物の重力は今の表に従い、戻す・写すの表の付け替えが
    // ChangeObjectsGravity で合わせる。T-1686。セーブポイントの行に重力を控えなくてよい)
    void GpuWorld::ResetObjectsCursor(uint64_t tick) {
        if (!m_physics)
            return;

        const uint64_t oddSubsteps = (tick & 1) & (uint64_t{m_options.physicsParameters.substeps} & 1);
        m_physics->SetCursor(
            {.tick = tick, .currentHalf = oddSubsteps == 0 ? 1u : 0u, .gravity = m_physics->Gravity()});
    }

}  // namespace bicameral::sim
