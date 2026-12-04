// gpu_world_cell_pages.cpp — 新しい世界(GpuWorld)がティックの初めにセルのページの器の段と C-6 の制御を回す所(T-1565・ADR-0607)。
//
// 器を持つ世界(GpuWorldOptions::cellPages)だけ。刻む単位(単位 1)の初めに、同じルート署名で次の順に並べる:
//   1. CpsPushFlowQuiet(押す物質の流れが止まったページに返す要求を足す。T-1561)
//   2. 器の段(cell_page_store.hlsl の 8 つのパス。前置和で並べて回す。T-1540)= 前のティックの法則の段とこのティックの 1. が書いた要求を当てる
//   3. GwCellCoarsenControl(断った要求を数え、⑤ の制御を回して計器をこのティックの要約へ。眠らせている時は計器だけ)
//   4. GwCellPageClearRequests(要求を 0 に戻す)
// 段は shaders/sim/gpu_world_cell_pages.hlsl・cell_page_store.hlsl。CPU の参照は CellPageStore::Step + CellCoarsenControl::Step(同じ順)。
// 要求を書く法則の段(液体の境目・スリープ・押す物質の流れの式)と、輪のセルを粗くする段はまだ無い(T-1565 の段 2・段 3)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include <array>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"

namespace bicameral::sim {
    namespace {

        // ルート署名: u0 見出し + 密な並び・u1 置き場の束・u2 要求・u3 前置和の作業・u4 制御・u5 このティックの要約 / 定数 4 語
        constexpr uint32_t CELL_PAGE_UAVS = 6;
        constexpr uint32_t CELL_PAGE_CONSTANTS = 4;
        constexpr uint32_t APPLY_THREADS = 64;  // cell_page_store.hlsl の CPS_APPLY_THREADS・GwCellPageClearRequests
        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;

        // 段(m_cellPagePipelines の順)
        enum CellPageShader : uint32_t {
            ReleaseScan,
            ReleaseGrant,
            ReleaseApply,
            Side,
            TakeScan,
            TakeGrant,
            TakeApply,
            TakeClear,
            PushFlowQuiet,
            CoarsenControl,
            ClearRequests,
            ShaderCount,
        };

        constexpr std::array<const char*, ShaderCount> CELL_PAGE_SHADERS = {
            "sim/cell_page_store_release_scan.cso",       "sim/cell_page_store_release_grant.cso",
            "sim/cell_page_store_release_apply.cso",      "sim/cell_page_store_side.cso",
            "sim/cell_page_store_take_scan.cso",          "sim/cell_page_store_take_grant.cso",
            "sim/cell_page_store_take_apply.cso",         "sim/cell_page_store_take_clear.cso",
            "sim/cell_page_store_push_flow_quiet.cso",    "sim/gpu_world_cell_coarsen_control.cso",
            "sim/gpu_world_cell_page_clear_requests.cso",
        };

        uint32_t DivideUp(uint32_t value, uint32_t divisor) {
            return (value + divisor - 1) / divisor;
        }

    }  // namespace

    bool GpuWorld::CreateCellPageStep(ID3D12Device5* device) {
        const uint32_t pool = m_options.cellPages.poolPages;
        if (pool > 65535) {
            Log(Channel::Sim, Level::Error, "GpuWorld のセルのページのプール {} は段の起動の上限(65535)を超える", pool);
            return false;
        }

        // --- 制御の並び(作り手の値 + 状態)・要求の語・前置和の作業 ---
        const std::vector<uint32_t> control = MakeCellCoarsenImage(m_options.coarsen);
        if (control.empty()) {
            Log(Channel::Sim, Level::Error, "GpuWorld の C-6 の値が並びに入らない(段の上限 {} まで・HOLD ≤ 上限など)",
                cell_coarsen::CC_STACK_MAX);
            return false;
        }

        m_cellCoarsenBytes = control.size() * 4;
        m_cellCoarsenUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(control)));
        m_cellCoarsen = gpu::CreateBuffer(device, m_cellCoarsenBytes, gpu::BufferKind::UnorderedAccess);
        m_cellPageRequests = gpu::CreateBuffer(device, uint64_t{pool} * 4, gpu::BufferKind::UnorderedAccess);
        m_cellPageScan = gpu::CreateBuffer(device, uint64_t{cell_page::CpsScanWords(pool)} * 4,
                                           gpu::BufferKind::UnorderedAccess);
        if (!m_cellCoarsenUpload || !m_cellCoarsen || !m_cellPageRequests || !m_cellPageScan)
            return false;

        // --- 段 ---
        const gpu::RootSignatureLayout layout{.uavCount = CELL_PAGE_UAVS, .rootConstantCount = CELL_PAGE_CONSTANTS};
        m_cellPageRoot = gpu::CreateRootSignature(device, layout);
        if (!m_cellPageRoot)
            return false;

        for (const char* name : CELL_PAGE_SHADERS) {
            const auto bytecode = gpu::LoadShader(name);
            if (!bytecode)
                return false;

            m_cellPagePipelines.push_back(gpu::CreateComputePipeline(device, m_cellPageRoot.Get(), *bytecode));
            if (!m_cellPagePipelines.back())
                return false;
        }

        return true;
    }

    void GpuWorld::RecordCellPageTick(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex,
                                      uint64_t tick) {
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);  // 前の段(当てる単位・法則の段の要求)を書き終える

        const uint32_t pool = m_options.cellPages.poolPages;
        const uint32_t constants[CELL_PAGE_CONSTANTS] = {pool, 0, static_cast<uint32_t>(tick), 0};
        const D3D12_GPU_VIRTUAL_ADDRESS summary = m_slots[slot].summaries->GetGPUVirtualAddress() +
                                                  (uint64_t{summaryIndex} * SUMMARY_BYTES);
        list->SetComputeRootSignature(m_cellPageRoot.Get());
        list->SetComputeRootUnorderedAccessView(0, m_cellPageSide->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, m_cellPageBundle->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, m_cellPageRequests->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, m_cellPageScan->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, m_cellCoarsen->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(5, summary);
        list->SetComputeRoot32BitConstants(CELL_PAGE_UAVS, CELL_PAGE_CONSTANTS, constants, 0);

        const auto dispatch = [&](CellPageShader shader, uint32_t x, uint32_t y) {
            list->SetPipelineState(m_cellPagePipelines[shader].Get());
            list->Dispatch(x, y, 1);
        };

        // 1. 押す物質の流れが止まったページを返す要求
        dispatch(PushFlowQuiet, pool, 1);
        list->ResourceBarrier(1, &barrier);

        // 2. 器の段(返す → 見出しと密な並び → 取る。順と場面は cell_page_store.hlsl の頭)
        const uint32_t scanGroups = page_scan::PsGroupCount(pool);
        const uint32_t applyGroups = DivideUp(pool, APPLY_THREADS);
        const uint32_t fields = cell_page::CPS_FIELD_COUNT;
        dispatch(ReleaseScan, scanGroups, fields);
        list->ResourceBarrier(1, &barrier);
        dispatch(ReleaseGrant, 1, fields);
        list->ResourceBarrier(1, &barrier);
        dispatch(ReleaseApply, applyGroups, fields);
        dispatch(Side, applyGroups, 1);
        list->ResourceBarrier(1, &barrier);
        dispatch(TakeScan, scanGroups, fields);
        list->ResourceBarrier(1, &barrier);
        dispatch(TakeGrant, 1, fields);
        list->ResourceBarrier(1, &barrier);
        dispatch(TakeApply, applyGroups, fields);
        dispatch(TakeClear, cell_page::CPS_CLEAR_GROUPS, fields);
        list->ResourceBarrier(1, &barrier);

        // 3. C-6 の制御と計器 → 4. 要求を 0 に(制御は要求を読まないので続けてよい)
        dispatch(CoarsenControl, 1, 1);
        dispatch(ClearRequests, applyGroups, 1);
        list->ResourceBarrier(1, &barrier);
    }

}  // namespace bicameral::sim
