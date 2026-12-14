// gpu_world_page_steps.cpp — 新しい世界(GpuWorld)の Pages の道(GpuWorldOptions::truth = Pages)の入口と出口の段を並べる所
// (T-1653・ADR-0654・design-gpuworld-pages §4 の段 3)。段は shaders/sim/gpu_world_pages.hlsl、1 セルの式は common/cell_page_edit.hlsli
// (CPU の参照 sim/gpu_world_pages.cpp の ApplyGpuWorldPagesCommand など = 同じ関数でビット単位で同じ)。
//   当てる単位: ApplyWorldPageCommands(つつく・Pages の道の置く)/ 刻む単位: 器の段の後に SummarizeWorldPages(ledger)+ 区画のハッシュ
//   (区画 = ページの置き場。木の区画は外す)/ 見る体積: ExtractWorldPageView(+ 固い物の印)/ 表の差し替え: RemapWorldPages + 物質の印・熱の表。
//   刻む単位の法則: 温度の伝導 ConductWorldPages*(T-1654 の段 4a。1 セルの式は common/cell_page_conduct.hlsli = CPU の参照 StepGpuWorldPagesConduction)。
// 木は Pages の道では真実ではない(刻まない・当てない・要約しない)。ほかの法則(反応・気体・液体)は段 5〜7 で足す。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include <array>
#include <cstring>
#include <format>
#include <tuple>

#include "common/cell_page_conduct.hlsli"
#include "common/cell_page_edit.hlsli"
#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"
#include "sim/species_remap.h"

namespace bicameral::sim {
    namespace {

        constexpr uint32_t PAGE_UAVS = 6;
        constexpr uint32_t PAGE_CONSTANTS = 8;  // 0〜3 = 段ごと・4 = プールのスロットの数・5 = 一様の値のスロットの数
        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;
        constexpr uint64_t MASK_BYTES = uint64_t{cell_page_edit::CPE_MASK_TOTAL_WORDS} * 4;
        constexpr uint64_t HEAT_BYTES = uint64_t{cell_page_conduct::CPC_HEAT_TOTAL_WORDS} * 4;

        // 段(m_pagePipelines の順)
        enum PageShader : uint32_t {
            Apply,
            Summarize,
            Extract,
            ExtractSolid,
            Remap,
            ConductMark,
            ConductPlan,
            ConductCache,
            Conduct,
            ShaderCount,
        };

        constexpr std::array<const char*, ShaderCount> PAGE_SHADERS = {
            "sim/gpu_world_pages_apply.cso",        "sim/gpu_world_pages_summarize.cso",
            "sim/gpu_world_pages_extract.cso",      "sim/gpu_world_pages_extract_solid.cso",
            "sim/gpu_world_pages_remap.cso",        "sim/gpu_world_pages_conduct_mark.cso",
            "sim/gpu_world_pages_conduct_plan.cso", "sim/gpu_world_pages_conduct_cache.cso",
            "sim/gpu_world_pages_conduct.cso",
        };

        constexpr uint32_t DivideUp(uint32_t value, uint32_t divisor) {
            return (value + divisor - 1) / divisor;
        }

        void UavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        void Transition(ID3D12GraphicsCommandList10* list, ID3D12Resource* buffer, D3D12_RESOURCE_STATES from,
                        D3D12_RESOURCE_STATES to) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(buffer, from, to);
            list->ResourceBarrier(1, &barrier);
        }

    }  // namespace

    std::expected<void, std::string> GpuWorld::CheckTableSwap(const BakedReactionTable& table) const {
        auto checked = CheckTableChange(m_table, table);
        if (!checked || m_options.truth == GpuWorldTruth::Tree)
            return checked;

        // --- Pages の道: ID が u8 に入る・消える物質が無い(元素に分ける形は体積の単位でまだ決めていない = 段 5)---
        if (table.species.size() > size_t{cell_page_edit::CPE_MASK_WORDS} * 32)
            return std::unexpected("Pages の道の物質 ID は u8(256 種)まで");

        if (table.speciesNames == m_table.speciesNames)
            return {};

        const auto remap = BuildSpeciesRemap(m_table, table);
        if (!remap)
            return std::unexpected(remap.error());

        for (size_t species = 1; species < remap->newIds.size(); ++species) {
            if (remap->newIds[species] == 0) {
                return std::unexpected(std::format("Pages の道は物質が消える差し替えをまだ断る({} が新しい表に無い)",
                                                   m_table.speciesNames.at(species)));
            }
        }

        return {};
    }

    bool GpuWorld::CreatePageSteps(ID3D12Device5* device) {
        if (m_options.truth == GpuWorldTruth::Tree)
            return true;

        const gpu::RootSignatureLayout layout{.uavCount = PAGE_UAVS, .rootConstantCount = PAGE_CONSTANTS};
        m_pageRoot = gpu::CreateRootSignature(device, layout);
        if (!m_pageRoot)
            return false;

        for (const char* name : PAGE_SHADERS) {
            const auto bytecode = gpu::LoadShader(name);
            if (!bytecode)
                return false;

            m_pagePipelines.push_back(gpu::CreateComputePipeline(device, m_pageRoot.Get(), *bytecode));
            if (!m_pagePipelines.back())
                return false;
        }

        // --- 物質の印(液体・押す物質・固い物。最初のフレームで写す)---
        m_pageMaskWords = MakePageSpeciesMasks(m_table);
        m_pageMaskUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(m_pageMaskWords)));
        m_pageMask = gpu::CreateBuffer(device, MASK_BYTES, gpu::BufferKind::UnorderedAccess);

        // --- 物質の熱の表(最初のフレームで写す)と伝導の作業の置き場(印 P・使い始めた 2P・温度の控え プール × 256 語)---
        m_pageHeatWords = MakePageHeatWords(m_table, CELL_SIZE_MM);
        m_pageHeatUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(m_pageHeatWords)));
        m_pageHeat = gpu::CreateBuffer(device, HEAT_BYTES, gpu::BufferKind::UnorderedAccess);
        const uint64_t conductWords = (3 * uint64_t{Level0PageCount()}) +
                                      (uint64_t{m_options.cellPages.poolPages} * (cell_planes::CELL_PAGE_CELLS / 2));
        m_pageConduct = gpu::CreateBuffer(device, conductWords * 4, gpu::BufferKind::UnorderedAccess);
        return m_pageMaskUpload && m_pageMask && m_pageHeatUpload && m_pageHeat && m_pageConduct;
    }

    void GpuWorld::MakePageStateRegions() {
        m_regions.clear();
        const auto add = [&](const char* name, ID3D12Resource* buffer, uint64_t bytes) {
            if (buffer != nullptr && bytes != 0) {
                m_regions.push_back({.name = name,
                                     .readAs = gpuworld::GW_REGION_WORDS,
                                     .spans = {{.address = buffer->GetGPUVirtualAddress(), .bytes = bytes}}});
            }
        };

        // 順は試験の CPU の参照(SummarizeGpuWorldPages の regionHashes = 表・プール・一様の値)と同じ頭 3 つ
        add("page_table", m_pageTable.Get(), m_pageTableBytes);
        add("page_pool", m_pagePool.Get(), m_pagePoolBytes);
        add("page_uniform", m_pageUniform.Get(), m_pageUniformBytes);
        add("page_side", m_cellPageSide.Get(), m_cellPageSideBytes);
        add("page_bundle", m_cellPageBundle.Get(), m_cellPageBundleBytes);
        add("page_coarsen", m_cellCoarsen.Get(), m_cellCoarsenBytes);
    }

    uint32_t GpuWorld::PackedPages() const {
        const std::array<uint32_t, 3> cells = GpuWorldBoxCells(m_options.shape);
        const uint32_t edge = cell_table::CPT_PAGE_EDGE;
        return (cells[0] / edge) | ((cells[1] / edge) << 8) | ((cells[2] / edge) << 16);
    }

    uint32_t GpuWorld::Level0PageCount() const {
        const uint32_t packed = PackedPages();
        return (packed & 0xFFu) * ((packed >> 8) & 0xFFu) * ((packed >> 16) & 0xFFu);
    }

    void GpuWorld::BindPageSteps(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS out,
                                 D3D12_GPU_VIRTUAL_ADDRESS in, const std::array<uint32_t, 4>& constants) {
        list->SetComputeRootSignature(m_pageRoot.Get());
        list->SetComputeRootUnorderedAccessView(0, m_pageTable->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, m_pagePool->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, m_pageUniform->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, m_cellPageSide->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, out);
        list->SetComputeRootUnorderedAccessView(5, in);
        const std::array<uint32_t, PAGE_CONSTANTS> words = {constants[0],
                                                            constants[1],
                                                            constants[2],
                                                            constants[3],
                                                            m_options.cellPages.poolPages,
                                                            m_options.uniformSlots,
                                                            0,
                                                            0};
        list->SetComputeRoot32BitConstants(PAGE_UAVS, PAGE_CONSTANTS, words.data(), 0);
    }

    // 当てる単位: リングの先頭からこの刻みのコマンド(1 グループ)
    void GpuWorld::RecordPageApply(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick) {
        const uint32_t speciesCount = static_cast<uint32_t>(m_table.species.size());
        BindPageSteps(list, m_commandRing->GetGPUVirtualAddress(), frame.events->GetGPUVirtualAddress(),
                      {static_cast<uint32_t>(tick), static_cast<uint32_t>(tick >> 32), PackedPages(), speciesCount});
        list->SetPipelineState(m_pagePipelines[Apply].Get());
        list->Dispatch(1, 1, 1);
    }

    // 要約の ledger(1 グループ = 表の入り口 1 つ)。状態のハッシュの区画は呼ぶ側(RecordSummarize)が続けて回す
    void GpuWorld::RecordPageSummarize(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex) {
        const auto tableWords = static_cast<uint32_t>(m_pageTableBytes / 4);
        const D3D12_GPU_VIRTUAL_ADDRESS summary = m_slots[slot].summaries->GetGPUVirtualAddress() +
                                                  (uint64_t{summaryIndex} * SUMMARY_BYTES);
        BindPageSteps(list, summary, m_pageMask->GetGPUVirtualAddress(), {tableWords, 0, PackedPages(), 0});
        list->SetPipelineState(m_pagePipelines[Summarize].Get());
        list->Dispatch(tableWords - cell_table::CPT_LEVELS, 1, 1);
    }

    // 温度の伝導(T-1654 の段 4a): 一様なページの印 → 使い始める → 温度の控え → 伝導。段の間は UAV の壁
    void GpuWorld::RecordPageConduct(ID3D12GraphicsCommandList10* list, uint64_t tick) {
        const uint32_t pages = Level0PageCount();
        const uint32_t pool = m_options.cellPages.poolPages;
        if (pages == 0 || pool == 0)
            return;

        BindPageSteps(list, m_pageConduct->GetGPUVirtualAddress(), m_pageHeat->GetGPUVirtualAddress(),
                      {static_cast<uint32_t>(tick), 0, PackedPages(), 0});
        UavBarrier(list);
        list->SetPipelineState(m_pagePipelines[ConductMark].Get());
        list->Dispatch(pages, 1, 1);
        UavBarrier(list);
        list->SetPipelineState(m_pagePipelines[ConductPlan].Get());
        list->Dispatch(1, 1, 1);
        UavBarrier(list);
        list->SetPipelineState(m_pagePipelines[ConductCache].Get());
        list->Dispatch(DivideUp(pool * (cell_planes::CELL_PAGE_CELLS / 2), gpuworld::GW_GROUP_THREADS), 1, 1);
        UavBarrier(list);
        list->SetPipelineState(m_pagePipelines[Conduct].Get());
        list->Dispatch(cell_planes::CELL_PAGE_CELLS / gpuworld::GW_GROUP_THREADS, pages, 1);
        UavBarrier(list);
    }

    void GpuWorld::RecordPageView(ID3D12GraphicsCommandList10* list, uint32_t target, bool writeSolidMark) {
        ID3D12Resource* view = m_views[target].Get();
        const uint32_t side = ViewCellsPerSide();
        const std::array<uint32_t, 3> offset = BoxOffsetInView();
        const std::array<uint32_t, VIEW_VOLUME_SPECIES_COUNT>& species = m_viewSpecies;
        BindPageSteps(list, view->GetGPUVirtualAddress(), m_pageMask->GetGPUVirtualAddress(),
                      {side | (offset[0] << 8) | (offset[1] << 16) | (offset[2] << 24), PackedPages(),
                       species[0] | (species[1] << 16), species[2]});
        list->SetPipelineState(m_pagePipelines[Extract].Get());
        list->Dispatch(DivideUp(side * side * side, gpuworld::GW_GROUP_THREADS), 1, 1);

        // 固い物の印(頼まれたフレームだけ。区画は別の語なので見る体積の段と並んでよい)
        if (writeSolidMark && m_options.viewSolidMark) {
            list->SetPipelineState(m_pagePipelines[ExtractSolid].Get());
            list->Dispatch(DivideUp(ViewVolumeSolidMarkWords(side), gpuworld::GW_GROUP_THREADS), 1, 1);
        }
    }

    bool GpuWorld::RecordPageRemap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                   std::span<const uint32_t> newIds) {
        ComPtr<ID3D12Device> device;
        if (newIds.empty() || FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
            return false;

        // --- 付け替えの表(今の ID → 新しい ID)を既定のヒープへ ---
        const uint64_t bytes = newIds.size_bytes();
        ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(device.Get(), std::as_bytes(newIds));
        ComPtr<ID3D12Resource> table = gpu::CreateBuffer(device.Get(), bytes, gpu::BufferKind::UnorderedAccess);
        if (!upload || !table)
            return false;

        list->CopyBufferRegion(table.Get(), 0, upload.Get(), 0, bytes);
        Transition(list, table.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        UavBarrier(list);  // 前の段が書いたセルを読む

        const uint32_t pool = m_options.cellPages.poolPages;
        const uint32_t uniform = m_options.uniformSlots;
        BindPageSteps(list, m_pageMask->GetGPUVirtualAddress(), table->GetGPUVirtualAddress(),
                      {0, 0, static_cast<uint32_t>(newIds.size()), 0});
        list->SetPipelineState(m_pagePipelines[Remap].Get());
        list->Dispatch(DivideUp((pool * cell_planes::CELL_PAGE_CELLS) + uniform, gpuworld::GW_GROUP_THREADS), 1, 1);
        UavBarrier(list);

        frame.keepAlive.push_back(std::move(upload));
        frame.keepAlive.push_back(std::move(table));
        return true;
    }

    bool GpuWorld::RecordPageMasks(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                   const BakedReactionTable& table) {
        std::vector<uint32_t> masks = MakePageSpeciesMasks(table);
        std::vector<uint32_t> heat = MakePageHeatWords(table, CELL_SIZE_MM);
        ComPtr<ID3D12Device> device;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
            return false;

        // 物質の印と熱の表(変わったものだけ写し直す。物質の ID が変わる差し替えでは熱の表も変わる = T-1654)
        const std::array<std::tuple<std::vector<uint32_t>*, std::vector<uint32_t>*, ID3D12Resource*>, 2> parts = {
            {{&masks, &m_pageMaskWords, m_pageMask.Get()}, {&heat, &m_pageHeatWords, m_pageHeat.Get()}}};
        for (const auto& [words, current, buffer] : parts) {
            if (*words == *current)
                continue;

            ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(device.Get(), std::as_bytes(std::span(*words)));
            if (!upload)
                return false;

            Transition(list, buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(buffer, 0, upload.Get(), 0, words->size() * 4);
            Transition(list, buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            frame.keepAlive.push_back(std::move(upload));
            *current = std::move(*words);
        }

        return true;
    }

}  // namespace bicameral::sim
