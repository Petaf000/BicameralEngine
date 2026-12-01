// gpu_world.cpp — 新しい世界の骨組み GpuWorld(gpu_world.h。R-6・T-1434・ADR-0557)。段は shaders/sim/gpu_world.hlsl。
#include "sim/gpu_world.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "core/log.h"
#include "gpu/resources.h"

namespace bicameral::sim {

    namespace {

        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;
        constexpr uint64_t FRAME_SUMMARY_BYTES = SUMMARY_BYTES * GpuWorld::MAX_UNITS_PER_FRAME;
        constexpr uint64_t FRAME_COMMAND_BYTES = uint64_t{GpuWorld::COMMAND_CAPACITY} * COMMAND_BYTES;
        constexpr uint32_t TIMESTAMPS_PER_SLOT = GpuWorld::MAX_UNITS_PER_FRAME + 2;  // 始め・単位ごと・終わり
        constexpr uint32_t MAX_LOGGED_DEBUG_MESSAGES = 32;

        [[nodiscard]] constexpr uint32_t DivideUp(uint32_t value, uint32_t divisor) {
            return (value + divisor - 1) / divisor;
        }

        [[nodiscard]] uint64_t JoinWords(uint32_t low, uint32_t high) {
            return uint64_t{low} | (uint64_t{high} << 32);
        }

        void GlobalUavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

    }  // namespace

    // --- 作る ---

    GpuWorld::GpuWorld(BakedReactionTable table, GpuLabBox box, gpu::DebugRing ring, MultiresNest initial,
                       const GpuWorldOptions& options)
        : m_table(std::move(table)),
          m_box(std::move(box)),
          m_ring(std::move(ring)),
          m_options(options),
          m_initial(std::move(initial)) {}

    std::expected<std::unique_ptr<GpuWorld>, std::string> GpuWorld::Create(ID3D12Device5* device,
                                                                           const BakedReactionTable& table,
                                                                           const GpuWorldOptions& options) {
        const lab::LabBoxShape shape = options.shape;
        if (shape.rootsX != shape.rootsY || shape.rootsX != shape.rootsZ || shape.refineBlocks != 0)
            return std::unexpected("GpuWorld の箱は根が立方体に並び、細かくする枠を持たない形だけ(今は)");

        auto box = GpuLabBox::Create(device, table, shape);
        if (!box)
            return std::unexpected(box.error());

        auto ring = gpu::DebugRing::Create(device, FRAME_SLOT_COUNT);
        if (!ring)
            return std::unexpected(ring.error());

        std::unique_ptr<GpuWorld> world(
            new GpuWorld(table, std::move(*box), std::move(*ring), MakeLabBoxNest(table, shape), options));
        if (!world->CreateResources(device))
            return std::unexpected("GpuWorld のバッファ・段を作れない");

        return world;
    }

    bool GpuWorld::CreateResources(ID3D12Device5* device) {
        const auto summarize = gpu::LoadShader("sim/gpu_world_summarize.cso");
        const auto extract = gpu::LoadShader("sim/gpu_world_extract.cso");
        if (!summarize || !extract)
            return false;

        ID3D12RootSignature* root = m_box.Nest().RootSignature();
        m_summarizePipeline = gpu::CreateComputePipeline(device, root, *summarize);
        m_extractPipeline = gpu::CreateComputePipeline(device, root, *extract);
        if (!m_summarizePipeline || !m_extractPipeline)
            return false;

        // --- 枠 ---
        for (FrameSlot& frame : m_slots) {
            if (FAILED(device->CreateCommandAllocator(m_options.listType, IID_PPV_ARGS(&frame.allocator))) ||
                FAILED(device->CreateCommandList1(0, m_options.listType, D3D12_COMMAND_LIST_FLAG_NONE,
                                                  IID_PPV_ARGS(&frame.list)))) {
                return false;
            }

            frame.commandUpload = gpu::CreateBuffer(device, FRAME_COMMAND_BYTES, gpu::BufferKind::Upload);
            frame.commands = gpu::CreateBuffer(device, FRAME_COMMAND_BYTES, gpu::BufferKind::UnorderedAccess);
            frame.summaries = gpu::CreateBuffer(device, FRAME_SUMMARY_BYTES, gpu::BufferKind::UnorderedAccess);
            frame.summaryReadback = gpu::CreateBuffer(device, FRAME_SUMMARY_BYTES, gpu::BufferKind::Readback);
            frame.timestampReadback = gpu::CreateBuffer(device, uint64_t{TIMESTAMPS_PER_SLOT} * 8,
                                                        gpu::BufferKind::Readback);
            if (!frame.commandUpload || !frame.commands || !frame.summaries || !frame.summaryReadback ||
                !frame.timestampReadback) {
                return false;
            }
        }

        // --- 見る体積の書き先・要約を 0 にする元・タイムスタンプ ---
        const uint32_t side = ViewCellsPerSide();
        const uint64_t viewBytes = uint64_t{side} * side * side * gpuworld::GW_VIEW_CELL_WORDS * 4;
        for (ComPtr<ID3D12Resource>& view : m_views) {
            view = gpu::CreateBuffer(device, viewBytes, gpu::BufferKind::UnorderedAccess);
            if (!view)
                return false;
        }

        const std::vector<std::byte> zeros(FRAME_SUMMARY_BYTES);
        m_summaryZeros = gpu::CreateFilledUpload(device, zeros);

        const D3D12_QUERY_HEAP_DESC queryDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
                                              .Count = FRAME_SLOT_COUNT * TIMESTAMPS_PER_SLOT};
        if (!m_summaryZeros || FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_timestamps))))
            return false;

        return true;
    }

    // --- 保存点・表・見る体積 ---

    bool GpuWorld::CreateSavePoints(ID3D12Device5* /*device*/, uint32_t count) {
        if (count == 0)
            return true;

        Log(Channel::Sim, Level::Error, "GpuWorld の保存点はまだ作れない(R-8a)");

        return false;
    }

    std::expected<void, std::string> GpuWorld::CheckTableSwap(const BakedReactionTable& table) const {
        if (table.speciesNames != m_table.speciesNames)
            return std::unexpected("GpuWorld は物質の一覧が変わる表へまだ差し替えられない(付け替えは R-8)");

        return {};
    }

    uint32_t GpuWorld::ViewCellsPerSide() const {
        return LAB_BOX_EDGE * m_options.shape.rootsX;
    }

    WorldViewVolume GpuWorld::ViewVolume() const {
        return {.originMm = {},
                .cellSizeMm = CELL_SIZE_MM,
                .cellsPerSide = ViewCellsPerSide(),
                .targetCount = VIEW_TARGET_COUNT};
    }

    // --- フレームを記録する ---

    bool GpuWorld::ValidateInput(uint32_t slot, const WorldFrameInput& input) const {
        const bool inRange = slot < FRAME_SLOT_COUNT && input.firstUnit == 0 &&
                             input.unitCount <= MAX_UNITS_PER_FRAME && input.extractionTarget < VIEW_TARGET_COUNT &&
                             input.commands.size() <= FreeCommandSlots();
        if (!inRange) {
            Log(Channel::Sim, Level::Error,
                "GpuWorld のフレームの入力が範囲外: slot {} 単位 {}+{} コマンド {} 書き先 {}", slot, input.firstUnit,
                input.unitCount, input.commands.size(), input.extractionTarget);
            return false;
        }

        if (input.saveTo != WORLD_NO_SAVE_POINT || input.restoreFrom != WORLD_NO_SAVE_POINT ||
            input.adoptFrom != nullptr) {
            Log(Channel::Sim, Level::Error, "GpuWorld は保存点・戻す・写しの早送りをまだ持たない(R-8a・R-8b)");
            return false;
        }

        // 差し替えはこのフレームの刻みのものだけ(刻みの境の前に当てる)
        for (const WorldTableSwap& swap : input.tableSwaps) {
            const bool inFrame = swap.tick >= input.firstTick && swap.tick < input.firstTick + input.unitCount;
            if (swap.table == nullptr)
                continue;

            if (!inFrame || !CheckTableSwap(*swap.table)) {
                Log(Channel::Sim, Level::Error, "GpuWorld の表の差し替え(刻み {})を当てられない", swap.tick);
                return false;
            }
        }

        return true;
    }

    void GpuWorld::TakeFrameCommands(FrameSlot& frame, const WorldFrameInput& input) {
        m_pending.insert(m_pending.end(), input.commands.begin(), input.commands.end());
        std::ranges::stable_sort(m_pending, CommandPrecedes);

        // --- 刻みを過ぎたコマンド(CPU の約束違反)は捨てて出来事に ---
        frame.cpuEvents.clear();
        auto late = m_pending.begin();
        while (late != m_pending.end() && late->targetTick < input.firstTick) {
            frame.cpuEvents.push_back({.tick = input.firstTick,
                                       .type = WorldEventType::CommandLate,
                                       .rawType = late->type,
                                       .detail = late->type});
            ++late;
        }

        m_pending.erase(m_pending.begin(), late);

        // --- このフレームの刻みの分を移す ---
        frame.frameCommands.clear();
        frame.commandBegin.assign(1, 0);
        auto next = m_pending.begin();
        for (uint32_t unit = 0; unit < input.unitCount; ++unit) {
            const uint64_t tick = input.firstTick + unit;
            while (next != m_pending.end() && next->targetTick == tick)
                frame.frameCommands.push_back(*next++);

            frame.commandBegin.push_back(static_cast<uint32_t>(frame.frameCommands.size()));
        }

        m_pending.erase(m_pending.begin(), next);
    }

    ID3D12CommandList* GpuWorld::RecordFrame(uint32_t slot, const WorldFrameInput& input) {
        if (!ValidateInput(slot, input))
            return nullptr;

        FrameSlot& frame = m_slots[slot];
        frame.keepAlive.clear();  // この枠の前のリストは GPU が終えている(呼ぶ側の約束)
        frame.firstTick = input.firstTick;
        frame.tickCount = input.unitCount;
        TakeFrameCommands(frame, input);

        if (FAILED(frame.allocator->Reset()) || FAILED(frame.list->Reset(frame.allocator.Get(), nullptr))) {
            Log(Channel::Sim, Level::Error, "GpuWorld のリストを記録し直せない(slot {})", slot);
            return nullptr;
        }

        ID3D12GraphicsCommandList10* list = frame.list.Get();
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * TIMESTAMPS_PER_SLOT);
        m_ring.RecordBegin(list);

        // --- 初めの箱(最初のフレームだけ)---
        if (!m_uploaded) {
            if (!m_box.RecordUpload(list, m_initial))
                return nullptr;

            m_uploaded = true;
            GlobalUavBarrier(list);
        }

        if (!RecordCommandUpload(list, frame))
            return nullptr;

        RecordSummaryClear(list, frame);
        if (!RecordUnits(list, slot, input))
            return nullptr;

        if (input.extract)
            RecordExtract(list, slot, input);

        m_box.Nest().SetExternalViews(0, 0);  // 枠のバッファを次のフレームの段に結んだままにしない
        RecordReadbacks(list, slot);
        if (FAILED(list->Close())) {
            Log(Channel::Sim, Level::Error, "GpuWorld のリストを閉じられない(slot {})", slot);
            return nullptr;
        }

        return list;
    }

    bool GpuWorld::RecordCommandUpload(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        if (frame.frameCommands.empty())
            return true;

        void* mapped = nullptr;
        const D3D12_RANGE noRead{.Begin = 0, .End = 0};
        if (FAILED(frame.commandUpload->Map(0, &noRead, &mapped)))
            return false;

        const std::span<const Command> commands = frame.frameCommands;
        std::memcpy(mapped, commands.data(), commands.size_bytes());
        frame.commandUpload->Unmap(0, nullptr);

        // 列のバッファは COMMON から COPY_DEST へ暗黙に上がる(バッファはリストの終わりに COMMON へ戻る)
        list->CopyBufferRegion(frame.commands.Get(), 0, frame.commandUpload.Get(), 0, commands.size_bytes());
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(frame.commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);

        return true;
    }

    void GpuWorld::RecordSummaryClear(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        list->CopyBufferRegion(frame.summaries.Get(), 0, m_summaryZeros.Get(), 0, FRAME_SUMMARY_BYTES);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(frame.summaries.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    // 刻みごと: 表の差し替え → コマンドを当てて刻む → 要約 → タイムスタンプ
    bool GpuWorld::RecordUnits(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input) {
        FrameSlot& frame = m_slots[slot];
        const D3D12_GPU_VIRTUAL_ADDRESS commandBase = frame.commands->GetGPUVirtualAddress();
        for (uint32_t unit = 0; unit < input.unitCount; ++unit) {
            const uint64_t tick = input.firstTick + unit;
            for (const WorldTableSwap& swap : input.tableSwaps) {
                if (swap.table == nullptr || swap.tick != tick)
                    continue;

                auto retired = m_box.ReplaceTable(*swap.table);
                if (!retired) {
                    Log(Channel::Sim, Level::Error, "GpuWorld の表を差し替えられない: {}", retired.error());
                    return false;
                }

                frame.keepAlive.insert(frame.keepAlive.end(), retired->begin(), retired->end());
                m_table = *swap.table;
            }

            const uint32_t begin = frame.commandBegin[unit];
            const uint32_t end = frame.commandBegin[unit + 1];
            const std::span<const Command> commands = std::span<const Command>(frame.frameCommands)
                                                          .subspan(begin, end - begin);
            const D3D12_GPU_VIRTUAL_ADDRESS address = commandBase + (uint64_t{begin} * COMMAND_BYTES);
            if (!m_box.RecordTickFromBuffer(list, m_ring.GpuAddress(), tick, commands, address)) {
                Log(Channel::Sim, Level::Error, "GpuWorld の刻み {} を記録できない", tick);
                return false;
            }

            RecordSummarize(list, frame, unit);
            list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (slot * TIMESTAMPS_PER_SLOT) + unit + 1);
        }

        return true;
    }

    void GpuWorld::RecordSummarize(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t unit) {
        GlobalUavBarrier(list);  // 刻みの段が書いたセルを読む

        GpuMultires& nest = m_box.Nest();
        const uint32_t blocks = nest.BlockCapacity();
        nest.SetExternalViews(frame.summaries->GetGPUVirtualAddress() + (uint64_t{unit} * SUMMARY_BYTES), 0);
        nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_summarizePipeline.Get(),
                                    DivideUp(blocks * multires::MR_BLOCK_CELLS, gpuworld::GW_GROUP_THREADS),
                                    {blocks, 0, 0, 0});
    }

    void GpuWorld::RecordExtract(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input) {
        GlobalUavBarrier(list);

        GpuMultires& nest = m_box.Nest();
        ID3D12Resource* view = m_views[input.extractionTarget].Get();
        const uint32_t side = ViewCellsPerSide();
        const std::array<uint32_t, gpuworld::GW_VIEW_SPECIES_COUNT>& species = m_options.viewSpecies;
        nest.SetExternalViews(view->GetGPUVirtualAddress(), 0);
        nest.RecordExternalDispatch(
            list, m_ring.GpuAddress(), m_extractPipeline.Get(),
            DivideUp(side * side * side, gpuworld::GW_GROUP_THREADS),
            {side, lab::LabPackShape(m_options.shape), species[0] | (species[1] << 16), species[2]});

        if (!input.afterExtract)
            return;

        WorldExtractContext context{.tick = input.firstTick + input.unitCount,
                                    .slot = slot,
                                    .view = view,
                                    .debugRing = m_ring.GpuAddress(),
                                    .keepAlive = &m_slots[slot].keepAlive};
        input.afterExtract(list, context);
    }

    void GpuWorld::RecordReadbacks(ID3D12GraphicsCommandList10* list, uint32_t slot) {
        FrameSlot& frame = m_slots[slot];
        const uint32_t firstQuery = slot * TIMESTAMPS_PER_SLOT;
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery + frame.tickCount + 1);
        list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery, frame.tickCount + 2,
                               frame.timestampReadback.Get(), 0);

        gpu::RecordCopyToReadback(list, frame.summaries.Get(), frame.summaryReadback.Get());
        m_ring.RecordReadbackAndReset(list, slot);
    }

    // --- 読み戻し ---

    WorldFrameReadback GpuWorld::ReadFrame(uint32_t slot) {
        WorldFrameReadback result;
        if (slot >= FRAME_SLOT_COUNT)
            return result;

        const FrameSlot& frame = m_slots[slot];
        result.events = frame.cpuEvents;

        // --- 刻みの要約(刻み i の要約は S(firstTick + i + 1))---
        std::vector<uint32_t> words(size_t{frame.tickCount} * gpuworld::GW_SUMMARY_WORDS);
        if (!words.empty() && gpu::ReadBuffer(frame.summaryReadback.Get(), std::as_writable_bytes(std::span(words)))) {
            for (uint32_t unit = 0; unit < frame.tickCount; ++unit) {
                const std::span<const uint32_t> summary = std::span<const uint32_t>(words).subspan(
                    size_t{unit} * gpuworld::GW_SUMMARY_WORDS, gpuworld::GW_SUMMARY_WORDS);
                result.summaries.push_back({.tick = frame.firstTick + unit + 1,
                                            .cellHash = JoinWords(summary[gpuworld::GW_SUMMARY_HASH_LOW],
                                                                  summary[gpuworld::GW_SUMMARY_HASH_HIGH]),
                                            .energy = JoinWords(summary[gpuworld::GW_SUMMARY_ENERGY_LOW],
                                                                summary[gpuworld::GW_SUMMARY_ENERGY_HIGH]),
                                            .scheduledBlocks = summary[gpuworld::GW_SUMMARY_BLOCKS]});
            }
        }

        // --- GPU の時間 ---
        std::vector<uint64_t> stamps(size_t{frame.tickCount} + 2);
        if (gpu::ReadBuffer(frame.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps)))) {
            for (uint32_t unit = 0; unit < frame.tickCount; ++unit)
                result.unitGpuTicks.push_back(stamps[unit + 1] - stamps[unit]);

            result.gpuBeginTimestamp = stamps.front();
            result.gpuEndTimestamp = stamps.back();
        }

        result.debugAssertCount = m_ring.Drain(MAX_LOGGED_DEBUG_MESSAGES, slot).assertCount;

        return result;
    }

}  // namespace bicameral::sim
