// gpu_world_adopt.cpp — 新しい世界(GpuWorld)のスナップショットの早送りの写す側(R-8b・T-1528・design-rehome §2.1 の adoptFrom)。
//
// WorldFrameInput::adoptFrom: 同じ作りの別の GpuWorld(写す元)の、ティックの境界の状態 S(firstTick) をこの世界へ GPU → GPU で写す。
// 写す元は読むだけ(D-403)。写すのはセーブポイントが写すのと同じ状態の置き場(GpuMultires::SaveSpans)と、写す元が今使っている表。
// 写した後は待っていたコマンドを捨てる(戻すと同じ。呼ぶ側が firstTick からのコマンドを足す)。
// 同じ機械・同じプロセスなので、写しに本物と同じコマンドを当てれば本物と同じ要約の列になる(design-rehome §4。tests/gpu_world_test)。
// 呼ぶ側の約束: 写す元の最後のリストがティック firstTick の境界で終わった後・写す元の次のリストより前に、同じキューに投げる
// (キューの順で写す元の状態が決まる)。段は shaders/sim/gpu_world_adopt.hlsl。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include <algorithm>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"

namespace bicameral::sim {
    namespace {

        constexpr uint32_t GROUP_THREADS = gpuworld::GW_GROUP_THREADS;
        constexpr uint64_t MAX_WORDS_PER_DISPATCH = uint64_t{65535} * GROUP_THREADS;  // 1 回の起動のグループの数の上限

        void GlobalUavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

    }  // namespace

    bool GpuWorld::CreateAdoptPipeline(ID3D12Device5* device) {
        const auto adopt = gpu::LoadShader("sim/gpu_world_adopt.cso");
        if (!adopt)
            return false;

        m_adoptPipeline = gpu::CreateComputePipeline(device, m_box.Nest().RootSignature(), *adopt);
        return m_adoptPipeline != nullptr;
    }

    // 写す元が同じ作り(状態の置き場の並びと大きさが同じ・物質の一覧が同じ表)で、もう初めの箱を GPU へ写したか
    std::expected<const GpuWorld*, std::string> GpuWorld::CheckAdoptSource(const WorldFrameInput& input) const {
        const auto* source = dynamic_cast<const GpuWorld*>(input.adoptFrom);
        if (source == nullptr || source == this)
            return std::unexpected("写す元が別の GpuWorld でない");

        if (input.firstUnit != 0 || input.restoreFrom != WORLD_NO_SAVE_POINT)
            return std::unexpected("写すのはティックの境界(単位 0 の前)だけ・セーブポイントへ戻すのと一緒にはできない");

        if (!source->m_uploaded)
            return std::unexpected("写す元がまだ最初のフレームを投げていない");

        const std::vector<GpuMultires::StateSpan> to = m_box.Nest().SaveSpans();
        const std::vector<GpuMultires::StateSpan> from = source->m_box.Nest().SaveSpans();
        const bool sameShape = to.size() == from.size() &&
                               std::ranges::equal(to, from, {}, &GpuMultires::StateSpan::bytes,
                                                  &GpuMultires::StateSpan::bytes);
        if (!sameShape)
            return std::unexpected("写す元と状態の置き場の並び・大きさが違う(箱の形か容量が違う)");

        if (auto swap = CheckTableSwap(source->m_table); !swap)
            return std::unexpected("写す元の表へ替えられない: " + swap.error());

        return source;
    }

    // 状態の置き場ごとに写す → 待っていたコマンドを捨てる(GPU のリングの見出し)→ 写す元の表へ
    bool GpuWorld::RecordAdopt(ID3D12GraphicsCommandList10* list, FrameSlot& frame, const GpuWorld& source) {
        GlobalUavBarrier(list);  // 前の段(初めの箱・セーブポイントの置き場)を書き終える

        GpuMultires& nest = m_box.Nest();
        const std::vector<GpuMultires::StateSpan> to = nest.SaveSpans();
        const std::vector<GpuMultires::StateSpan> from = source.m_box.Nest().SaveSpans();
        for (size_t i = 0; i < to.size(); ++i) {
            const uint64_t words = to[i].bytes / 4;
            nest.SetExternalViews(to[i].address, from[i].address);
            for (uint64_t first = 0; first < words; first += MAX_WORDS_PER_DISPATCH) {
                const uint64_t count = std::min(MAX_WORDS_PER_DISPATCH, words - first);
                nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_adoptPipeline.Get(),
                                            static_cast<uint32_t>((count + GROUP_THREADS - 1) / GROUP_THREADS),
                                            {static_cast<uint32_t>(words), static_cast<uint32_t>(first), 0, 0});
            }
        }

        RecordRingClear(list);
        GlobalUavBarrier(list);  // 写した状態を、後ろの段(セーブポイント・単位)が読む

        // --- 写す元の表へ(同じ表でも替える = 写しの表はいつも写す元と同じ)---
        auto retired = m_box.ReplaceTable(source.m_table);
        if (!retired) {
            Log(Channel::Sim, Level::Error, "GpuWorld の表を写す元の表へ替えられない: {}", retired.error());
            return false;
        }

        frame.keepAlive.insert(frame.keepAlive.end(), retired->begin(), retired->end());
        m_table = source.m_table;
        m_tableSnapshot.reset();

        return true;
    }

}  // namespace bicameral::sim
