// gpu_world_save_point.cpp — 新しい世界(GpuWorld)の保存点と、そこへ戻す(R-8a・T-1512・ADR-0583)。
//
// 巻き戻し = 保存点 + 再生(docs/design/14 §2。仮の世界の probe_save_point と同じ約束): 刻み t の境界の状態 S(t) を VRAM の保存点に写しておき、
// 戻すときは写しを世界へ書き戻し、待っていたコマンドを捨てる。呼ぶ側が刻み t 以降のコマンドを足し直すと、同じ機械では最初から流した時と
// 同じハッシュ列になる(D-709。tests/gpu_world_test.cpp)。
//
// 仮の世界は保存点ごとに世界を丸ごと写していた(1 個 333 MiB × 8 で VRAM の最大の使い手になり budget を超えた。T-1479・Q218)。
// ここでは状態(GpuMultires::SaveSpans の置き場の列)を 1 KiB のチャンクに切り、保存点は「チャンク → プールのスロット」の表だけを持つ。
// 写す時は前の保存点(最後に写した・戻した保存点)の同じチャンクと GPU で比べ、同じならスロットを共有し、違うチャンクだけ新しいスロットへ写す。
// = VRAM は「変わったチャンクの数」だけ使う。動いていない所(眠った所・何も起きない所)は保存点どうしで 1 つを共有する。
// 段は shaders/sim/gpu_world_save.hlsl、置き場の並びは common/gpu_world.hlsli。CPU への読み戻しは見出し(使った数・失敗の印)の 1 KiB だけ。
//
// どれもフレームのリストの先頭(コマンドを足す前・単位の前)で記録する: 置き場を空にする(最初だけ)→ 捨てる → 戻す / 写す → 締め。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <utility>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"

namespace bicameral::sim {
    namespace {

        constexpr uint64_t CHUNK_BYTES = uint64_t{gpuworld::GW_SAVE_CHUNK_WORDS} * 4;
        constexpr uint64_t STATUS_BYTES = uint64_t{gpuworld::GW_SAVE_HEADER_WORDS} * 4;
        constexpr uint64_t MAX_STORE_WORDS = UINT32_MAX;  // 段は置き場の語の位置を 32bit で数える
        constexpr uint32_t GROUP_THREADS = gpuworld::GW_GROUP_THREADS;
        constexpr uint32_t MAX_GROUPS = gpuworld::GW_SAVE_MAX_GROUPS;
        constexpr uint64_t MIB = uint64_t{1} << 20;

        [[nodiscard]] constexpr uint64_t DivideUp(uint64_t value, uint64_t divisor) {
            return (value + divisor - 1) / divisor;
        }

        void GlobalUavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        // 置き場の自動のスロットの数: どの保存点も全部変わっても入る数(丸ごと × 個数)。上限を超えるなら、上限か 2 個ぶんの大きい方
        [[nodiscard]] uint64_t AutoPoolChunks(uint64_t stateChunks, uint32_t count) {
            const uint64_t worst = stateChunks * count;
            const uint64_t limit = GpuWorld::SAVE_POOL_AUTO_LIMIT_BYTES / CHUNK_BYTES;

            return std::min(worst, std::max(stateChunks * 2, limit));
        }

    }  // namespace

    // --- 状態の置き場(T-1541): 木の置き場 + セルのページの器(持つ時。C-6 の制御の並び = 輪の境の状態も。T-1565)---
    std::vector<GpuMultires::StateSpan> GpuWorld::StateSpans() const {
        std::vector<GpuMultires::StateSpan> spans = m_box.Nest().SaveSpans();
        if (m_cellPageSide) {
            spans.push_back({.address = m_cellPageSide->GetGPUVirtualAddress(), .bytes = m_cellPageSideBytes});
            spans.push_back({.address = m_cellPageBundle->GetGPUVirtualAddress(), .bytes = m_cellPageBundleBytes});
            spans.push_back({.address = m_cellCoarsen->GetGPUVirtualAddress(), .bytes = m_cellCoarsenBytes});
        }

        // ページの道(T-1652): 表・プール・一様の値(見出しと密な並びは上の器の置き場)
        if (m_pageTable) {
            spans.push_back({.address = m_pageTable->GetGPUVirtualAddress(), .bytes = m_pageTableBytes});
            spans.push_back({.address = m_pagePool->GetGPUVirtualAddress(), .bytes = m_pagePoolBytes});
            spans.push_back({.address = m_pageUniform->GetGPUVirtualAddress(), .bytes = m_pageUniformBytes});
        }

        // 物(T-1685): 刻みをまたいで残る物の物理の状態(一時的なものも含めて全部。仮の世界の保存点と同じ)
        if (m_physics) {
            for (const ComPtr<ID3D12Resource>& buffer : m_physics->StateBuffers())
                spans.push_back({.address = buffer->GetGPUVirtualAddress(), .bytes = buffer->GetDesc().Width});
        }

        return spans;
    }

    // ページの道の置き場(T-1652・ADR-0648): 初めの世界の像(BuildGpuWorldPages)を写す元に置き、最初のフレームで既定のヒープへ写す
    bool GpuWorld::CreatePageTruth(ID3D12Device5* device) {
        if (!m_pagesInitial)
            return true;

        const GpuWorldPagesImage& image = *m_pagesInitial;
        m_pageTableBytes = image.table.size() * 4;
        m_pagePoolBytes = image.pool.size() * 4;
        m_pageUniformBytes = image.uniform.size() * 4;
        m_pageTableUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(image.table)));
        m_pagePoolUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(image.pool)));
        m_pageUniformUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(image.uniform)));
        m_pageTable = gpu::CreateBuffer(device, m_pageTableBytes, gpu::BufferKind::UnorderedAccess);
        m_pagePool = gpu::CreateBuffer(device, m_pagePoolBytes, gpu::BufferKind::UnorderedAccess);
        m_pageUniform = gpu::CreateBuffer(device, m_pageUniformBytes, gpu::BufferKind::UnorderedAccess);
        if (!m_pageTableUpload || !m_pagePoolUpload || !m_pageUniformUpload || !m_pageTable || !m_pagePool ||
            !m_pageUniform)
            return false;

        Log(Channel::Sim, Level::Info,
            "GpuWorld のページの道: 表 {} 語・プール {} ページ(初め {})・一様 {} スロット(初め {})・{} KiB",
            image.table.size(), image.poolPages, image.usedPages, image.uniformSlots, image.usedUniform,
            (m_pageTableBytes + m_pagePoolBytes + m_pageUniformBytes) >> 10);
        const GpuWorldPagesStats& stats = image.stats;
        if (stats.missingDensity + stats.idTooLarge + stats.tooManySpecies + stats.clamped != 0) {
            Log(Channel::Sim, Level::Warning,
                "GpuWorld のページの道の入口の直し: 密度の無い物質 {}・ID が u8 を超える {}・9 種以上 {}・65535 "
                "で止めた {} セル",
                stats.missingDensity, stats.idTooLarge, stats.tooManySpecies, stats.clamped);
        }

        return true;
    }

    // 最初のフレーム: 表・プール・一様の値を既定のヒープへ(器の見出しは CreateCellPageStore の像 = 同じ像から)
    void GpuWorld::RecordPageTruthUpload(ID3D12GraphicsCommandList10* list) {
        if (!m_pageTable)
            return;

        const std::array<std::pair<ID3D12Resource*, ID3D12Resource*>, 3> copies = {
            {{m_pageTable.Get(), m_pageTableUpload.Get()},
             {m_pagePool.Get(), m_pagePoolUpload.Get()},
             {m_pageUniform.Get(), m_pageUniformUpload.Get()}}};
        for (const auto& [to, from] : copies) {
            list->CopyBufferRegion(to, 0, from, 0, to->GetDesc().Width);
            const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(to, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);
        }

        // Pages の道の物質の印(T-1653)と物質の熱の表(T-1654)。段は gpu_world_page_steps.cpp
        const std::array<std::pair<ID3D12Resource*, ID3D12Resource*>, 2> tables = {
            {{m_pageMask.Get(), m_pageMaskUpload.Get()}, {m_pageHeat.Get(), m_pageHeatUpload.Get()}}};
        for (const auto& [to, from] : tables) {
            if (to == nullptr)
                continue;

            list->CopyBufferRegion(to, 0, from, 0, to->GetDesc().Width);
            const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(to, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);
        }
    }

    // セルのページの器(T-1541・ADR-0598): 空の器の像(CellPageStore と同じ並び)を最初のフレームで既定のヒープへ写す
    bool GpuWorld::CreateCellPageStore(ID3D12Device5* device) {
        if (m_options.cellPages.poolPages == 0)
            return true;

        // ページの道なら器の像は初めの世界の像(使うスロットに CP_FLAG_IN_USE。T-1652)・ほかは空の器
        const CellPageStore empty(m_options.cellPages);
        const std::vector<uint32_t>& sideImage = m_pagesInitial ? m_pagesInitial->side : empty.SideImage();
        const std::vector<uint32_t>& bundleImage = m_pagesInitial ? m_pagesInitial->bundle : empty.BundleImage();
        m_cellPageSideBytes = sideImage.size() * 4;
        m_cellPageBundleBytes = bundleImage.size() * 4;
        m_cellPageSideUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(sideImage)));
        m_cellPageBundleUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(bundleImage)));
        m_cellPageSide = gpu::CreateBuffer(device, m_cellPageSideBytes, gpu::BufferKind::UnorderedAccess);
        m_cellPageBundle = gpu::CreateBuffer(device, m_cellPageBundleBytes, gpu::BufferKind::UnorderedAccess);
        if (!m_cellPageSideUpload || !m_cellPageBundleUpload || !m_cellPageSide || !m_cellPageBundle)
            return false;

        Log(Channel::Sim, Level::Info,
            "GpuWorld のセルのページの器: {} ページ・見出し + 密な並び {} KiB・置き場の束 {} KiB",
            m_options.cellPages.poolPages, m_cellPageSideBytes >> 10, m_cellPageBundleBytes >> 10);
        return CreateCellPageStep(device);  // 器の段と C-6 の制御(T-1565。gpu_world_cell_pages.cpp)
    }

    // --- 作る ---

    bool GpuWorld::CreateSavePoints(ID3D12Device5* device, uint32_t count) {
        if (count == 0)
            return true;

        if (!m_saveRows.empty() || count > gpuworld::GW_SAVE_MAX_ROWS || m_box.Nest().HasExternalStore()) {
            Log(Channel::Sim, Level::Error,
                "GpuWorld の保存点を作れない({} 個。作り直し・数の上限 {}・層や欄を持つ木はまだ)", count,
                gpuworld::GW_SAVE_MAX_ROWS);
            return false;
        }

        // --- 状態の置き場をチャンクに切る ---
        m_saveSpans = StateSpans();
        uint64_t chunks = 0;
        for (const GpuMultires::StateSpan& span : m_saveSpans) {
            m_saveSpanFirstChunk.push_back(static_cast<uint32_t>(chunks));
            chunks += DivideUp(span.bytes, CHUNK_BYTES);
        }

        const uint64_t pool = m_options.savePointPoolChunks != 0 ? m_options.savePointPoolChunks
                                                                 : AutoPoolChunks(chunks, count);
        const uint64_t words = gpuworld::GW_SAVE_HEADER_WORDS + (chunks * count) + (pool * 2) +
                               (pool * gpuworld::GW_SAVE_CHUNK_WORDS);
        if (words > MAX_STORE_WORDS || pool == 0) {
            Log(Channel::Sim, Level::Error, "GpuWorld の保存点の置き場が大きすぎる({} 語)", words);
            return false;
        }

        m_saveChunks = static_cast<uint32_t>(chunks);
        m_savePool = static_cast<uint32_t>(pool);
        m_saveStoreBytes = words * 4;
        m_saveStore = gpu::CreateBuffer(device, m_saveStoreBytes, gpu::BufferKind::UnorderedAccess);
        if (!m_saveStore)
            return false;

        // --- 段 ---
        const auto init = gpu::LoadShader("sim/gpu_world_save_init.cso");
        const auto release = gpu::LoadShader("sim/gpu_world_save_release.cso");
        const auto save = gpu::LoadShader("sim/gpu_world_save_chunks.cso");
        const auto restore = gpu::LoadShader("sim/gpu_world_save_restore.cso");
        const auto finish = gpu::LoadShader("sim/gpu_world_save_finish.cso");
        if (!init || !release || !save || !restore || !finish)
            return false;

        ID3D12RootSignature* root = m_box.Nest().RootSignature();
        m_saveInitPipeline = gpu::CreateComputePipeline(device, root, *init);
        m_saveReleasePipeline = gpu::CreateComputePipeline(device, root, *release);
        m_saveChunksPipeline = gpu::CreateComputePipeline(device, root, *save);
        m_saveRestorePipeline = gpu::CreateComputePipeline(device, root, *restore);
        m_saveFinishPipeline = gpu::CreateComputePipeline(device, root, *finish);
        if (!m_saveInitPipeline || !m_saveReleasePipeline || !m_saveChunksPipeline || !m_saveRestorePipeline ||
            !m_saveFinishPipeline)
            return false;

        for (FrameSlot& frame : m_slots) {
            frame.saveStatusReadback = gpu::CreateBuffer(device, STATUS_BYTES, gpu::BufferKind::Readback);
            if (!frame.saveStatusReadback)
                return false;
        }

        m_saveRows.resize(count);
        m_saveInitPending = true;
        Log(Channel::Sim, Level::Info,
            "GpuWorld の保存点 {} 個: 状態 {} チャンク({} KiB。1 個を丸ごと写すとこの大きさ)・プール {} "
            "スロット・置き場 {} MiB",
            count, m_saveChunks, (chunks * CHUNK_BYTES) >> 10, m_savePool, m_saveStoreBytes / MIB);

        return true;
    }

    // --- CPU の側 ---

    uint64_t GpuWorld::SavePointTick(uint32_t index) const {
        return index < m_saveRows.size() ? m_saveRows[index].tick : UINT64_MAX;
    }

    void GpuWorld::DiscardSavePointsAfter(uint64_t tick) {
        for (SaveRow& row : m_saveRows) {
            if (row.tick == UINT64_MAX || row.tick <= tick)
                continue;

            row.tick = UINT64_MAX;
            row.releasePending = true;
            row.table.reset();
        }
    }

    uint64_t GpuWorld::SavePointBytes() const {
        return m_saveRows.empty() ? 0 : m_saveStoreBytes / m_saveRows.size();
    }

    GpuWorld::SavePointUsage GpuWorld::SavePointUse() const {
        return {.stateChunks = m_saveChunks,
                .poolChunks = m_savePool,
                .usedChunks = m_saveUsed,
                .storeBytes = m_saveStoreBytes};
    }

    bool GpuWorld::ValidateSaveInput(const WorldFrameInput& input) const {
        const bool saving = input.saveTo != WORLD_NO_SAVE_POINT;
        const bool restoring = input.restoreFrom != WORLD_NO_SAVE_POINT;
        if (!saving && !restoring)
            return true;

        const auto rows = static_cast<uint32_t>(m_saveRows.size());
        // 刻みの境界(単位 0 の前)だけ。(E, 1) からは写さない・戻さない(当てた後の状態は S(E) ではない。T-1513)
        const bool valid = input.firstUnit == 0 && !(saving && restoring) && (!saving || input.saveTo < rows) &&
                           (!restoring ||
                            (input.restoreFrom < rows && m_saveRows[input.restoreFrom].tick == input.firstTick));
        if (!valid) {
            Log(Channel::Sim, Level::Error, "GpuWorld の保存点の頼みが不正: 写す {} 戻す {}(保存点 {} 個・刻み {})",
                input.saveTo, input.restoreFrom, rows, input.firstTick);
        }

        return valid;
    }

    // --- 記録する ---

    bool GpuWorld::RecordSavePoints(ID3D12GraphicsCommandList10* list, FrameSlot& frame, const WorldFrameInput& input) {
        if (m_saveRows.empty())
            return true;

        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_saveStore->GetGPUVirtualAddress(), 0);
        bool recorded = false;

        // --- 置き場を空にする(最初のフレームだけ)---
        if (m_saveInitPending) {
            const auto rows = static_cast<uint32_t>(m_saveRows.size());
            const uint64_t entries = std::max(
                {uint64_t{m_savePool}, uint64_t{m_saveChunks} * rows, uint64_t{gpuworld::GW_SAVE_HEADER_WORDS}});
            const uint64_t groups = DivideUp(entries, GROUP_THREADS);
            for (uint64_t first = 0; first < groups; first += MAX_GROUPS) {
                const auto count = static_cast<uint32_t>(std::min<uint64_t>(MAX_GROUPS, groups - first));
                nest.RecordExternalDispatch(
                    list, m_ring.GpuAddress(), m_saveInitPipeline.Get(), count,
                    {m_savePool, m_saveChunks, rows, static_cast<uint32_t>(first * GROUP_THREADS)});
            }

            GlobalUavBarrier(list);
            m_saveInitPending = false;
            recorded = true;
        }

        // --- 捨てる: 捨てた保存点 + 写し先の前の中身(比べる保存点を捨てるなら、比べずに写す)---
        if (input.saveTo != WORLD_NO_SAVE_POINT)
            m_saveRows[input.saveTo].releasePending = true;

        bool released = false;
        for (uint32_t row = 0; row < m_saveRows.size(); ++row) {
            if (!m_saveRows[row].releasePending)
                continue;

            RecordSaveRelease(list, row);
            m_saveRows[row].releasePending = false;
            m_saveReference = m_saveReference == row ? WORLD_NO_SAVE_POINT : m_saveReference;
            released = true;
        }

        if (released)
            GlobalUavBarrier(list);

        recorded = recorded || released;

        // --- 戻す: 状態を書き戻し、待っていたコマンドを捨て、保存点の境界の表へ ---
        if (input.restoreFrom != WORLD_NO_SAVE_POINT) {
            RecordSaveSpans(list, m_saveRestorePipeline.Get(), input.restoreFrom);
            ResetObjectsCursor(input.firstTick);
            RecordRingClear(list);
            if (!RecordRestoreTable(list, frame, input.restoreFrom))
                return false;

            m_saveReference = input.restoreFrom;
            recorded = true;
        }

        // --- 写す: 比べる保存点と同じチャンクは共有、違うチャンクだけ新しいスロットへ ---
        if (input.saveTo != WORLD_NO_SAVE_POINT) {
            const uint32_t reference = m_saveReference == WORLD_NO_SAVE_POINT ? gpuworld::GW_SAVE_NO_ROW
                                                                              : m_saveReference;
            RecordSaveSpans(list, m_saveChunksPipeline.Get(), input.saveTo | (reference << 16));
            if (!m_tableSnapshot)
                m_tableSnapshot = std::make_shared<const BakedReactionTable>(m_table);

            SaveRow& row = m_saveRows[input.saveTo];
            row.tick = input.firstTick;
            row.table = m_tableSnapshot;
            row.generation += 1;
            frame.savedRow = input.saveTo;
            frame.savedGeneration = row.generation;
            m_saveReference = input.saveTo;
            recorded = true;
        }

        // --- 締め: 空きの頂を 0 に戻し、使っている数を見出しへ ---
        if (recorded) {
            nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_saveFinishPipeline.Get(), 1, {});
            GlobalUavBarrier(list);
        }

        frame.saveStatusRecorded = recorded;

        return true;
    }

    // 保存点 row の表を捨てる(スレッドごとに 1 チャンク)
    void GpuWorld::RecordSaveRelease(ID3D12GraphicsCommandList10* list, uint32_t row) {
        const uint64_t groups = DivideUp(m_saveChunks, GROUP_THREADS);
        for (uint64_t first = 0; first < groups; first += MAX_GROUPS) {
            const auto count = static_cast<uint32_t>(std::min<uint64_t>(MAX_GROUPS, groups - first));
            m_box.Nest().RecordExternalDispatch(list, m_ring.GpuAddress(), m_saveReleasePipeline.Get(), count,
                                                {row, static_cast<uint32_t>(first * GROUP_THREADS), 0, 0});
        }
    }

    // 状態の置き場ごとに 1 グループ = 1 チャンク(u5 = 置き場の始め。置き場どうしは書く所が重ならないので間にバリアは要らない)
    void GpuWorld::RecordSaveSpans(ID3D12GraphicsCommandList10* list, ID3D12PipelineState* pipeline, uint32_t rowWord) {
        std::vector<GpuMultires::ExternalDispatch> dispatches;
        for (size_t i = 0; i < m_saveSpans.size(); ++i) {
            const GpuMultires::StateSpan& span = m_saveSpans[i];
            const uint64_t chunks = DivideUp(span.bytes, CHUNK_BYTES);
            for (uint64_t first = 0; first < chunks; first += MAX_GROUPS) {
                dispatches.push_back(
                    {.second = span.address,
                     .groupCount = static_cast<uint32_t>(std::min<uint64_t>(MAX_GROUPS, chunks - first)),
                     .external = {static_cast<uint32_t>(span.bytes / 4), m_saveSpanFirstChunk[i], rowWord,
                                  static_cast<uint32_t>(first)}});
            }
        }

        m_box.Nest().RecordExternalDispatches(list, m_ring.GpuAddress(), pipeline, dispatches);
        GlobalUavBarrier(list);
    }

    // 保存点の境界の表へ(差し替えをまたいで戻る。呼ぶ側が戻した刻み以降の差し替えをまた頼む = 世界の口の約束・T-0548)
    // 状態は保存点の表の ID で戻るので、セルは付け替えない(表から決まる帳簿の印(液体・押す物質)・見る物質は RecordTableChange が一緒に。T-1542)
    bool GpuWorld::RecordRestoreTable(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t row) {
        const std::shared_ptr<const BakedReactionTable>& table = m_saveRows[row].table;
        if (!table || table == m_tableSnapshot)
            return true;

        if (!RecordTableChange(list, frame, *table, false)) {
            Log(Channel::Sim, Level::Error, "GpuWorld の表を保存点の表へ戻せない");
            return false;
        }

        m_tableSnapshot = table;

        return true;
    }

    // --- 読み戻し(置き場の見出しだけ)---

    void GpuWorld::RecordSaveStatus(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        if (!frame.saveStatusRecorded)
            return;

        const D3D12_RESOURCE_BARRIER toSource = gpu::Transition(
            m_saveStore.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &toSource);
        list->CopyBufferRegion(frame.saveStatusReadback.Get(), 0, m_saveStore.Get(), 0, STATUS_BYTES);
    }

    void GpuWorld::ReadSaveStatus(FrameSlot& frame) {
        if (!frame.saveStatusRecorded)
            return;

        frame.saveStatusRecorded = false;
        std::vector<uint32_t> header(gpuworld::GW_SAVE_HEADER_WORDS);
        if (!gpu::ReadBuffer(frame.saveStatusReadback.Get(), std::as_writable_bytes(std::span(header))))
            return;

        m_saveUsed = header[gpuworld::GW_SAVE_USED];
        if (frame.savedRow == WORLD_NO_SAVE_POINT || header[gpuworld::GW_SAVE_FAILED_BASE + frame.savedRow] == 0)
            return;

        // --- プールが尽きて写せなかった: 戻れない印にし、写せた分は次のフレームで捨てる ---
        SaveRow& row = m_saveRows[frame.savedRow];
        if (row.generation != frame.savedGeneration || row.tick == UINT64_MAX)
            return;

        Log(Channel::Sim, Level::Warning,
            "GpuWorld の保存点 {}(刻み {})はプールが尽きて写せなかった(戻れない。プール {} スロット)", frame.savedRow,
            row.tick, m_savePool);
        row.tick = UINT64_MAX;
        row.releasePending = true;
        row.table.reset();
    }

}  // namespace bicameral::sim
