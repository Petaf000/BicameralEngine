// gpu_world.cpp — 新しい世界の骨組み GpuWorld(gpu_world.h。R-6・T-1434・T-1436・ADR-0557・ADR-0561)。段は shaders/sim/gpu_world.hlsl。
#include "sim/gpu_world.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/multires_nest_internal.h"
#include "sim/world_layout.h"

namespace bicameral::sim {

    namespace {

        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;
        constexpr uint64_t FRAME_SUMMARY_BYTES = SUMMARY_BYTES * GpuWorld::MAX_UNITS_PER_FRAME;
        constexpr uint64_t FRAME_COMMAND_BYTES = uint64_t{GpuWorld::COMMAND_CAPACITY} * COMMAND_BYTES;
        constexpr uint32_t TIMESTAMPS_PER_SLOT = GpuWorld::MAX_UNITS_PER_FRAME + 2;  // 始め・単位ごと・終わり
        constexpr uint32_t MAX_LOGGED_DEBUG_MESSAGES = 32;
        constexpr uint64_t RING_BYTES = uint64_t{gpuworld::GW_RING_WORDS} * 4;
        constexpr uint64_t RING_HEADER_BYTES = uint64_t{gpuworld::GW_RING_HEADER_WORDS} * 4;
        static_assert(gpuworld::GW_COMMAND_WORDS * 4 == COMMAND_BYTES);
        static_assert(RING_HEADER_BYTES <= FRAME_SUMMARY_BYTES);  // 見出しを 0 にする元は要約の 0 の写しを使う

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

    // --- 初めの世界 ---

    namespace {

        // 組み立ての格子から箱の根を置く(根のセル 1 つ = 格子のセル 1 つ。sim::PlaceLayoutRootBlock と同じ LayoutCellAt の読み方)。
        // コマンドは頁のセルにだけ当たるので、どの根も頁を持たせる: 1 つだけ違うセルで置いてすぐ戻す(MakeLabBoxNest と同じ)
        MultiresNest MakeLayoutBoxNest(const BakedReactionTable& table, lab::LabBoxShape shape) {
            MultiresNest nest = MakeMultiresNest(LabBoxCapacity(table, shape));
            std::vector<reaction::RxCell> cells(multires::MR_BLOCK_CELLS);
            for (uint32_t rootZ = 0; rootZ < shape.rootsZ; ++rootZ) {
                for (uint32_t rootY = 0; rootY < shape.rootsY; ++rootY) {
                    for (uint32_t rootX = 0; rootX < shape.rootsX; ++rootX) {
                        const uint32_t originX = rootX * LAB_BOX_EDGE;
                        const uint32_t originY = rootY * LAB_BOX_EDGE;
                        const uint32_t originZ = rootZ * LAB_BOX_EDGE;
                        for (uint32_t index = 0; index < multires::MR_BLOCK_CELLS; ++index) {
                            cells[index] = LayoutCellAt(table.worldLayout, originX + multires::MrCellX(index),
                                                        originY + multires::MrCellY(index),
                                                        originZ + multires::MrCellZ(index))
                                               .cell;
                        }

                        const reaction::RxCell first = cells[0];
                        const reaction::RxCell empty = reaction::RxMakeEmptyCell(0);
                        cells[0] = multires::MrSameCell(first, empty) ? reaction::RxMakeEmptyCell(1) : empty;
                        const uint32_t slot = PlaceRootBlock(nest, originX, originY, originZ, cells);
                        FX_ASSERT(slot == lab::LabRootSlot(shape, rootX, rootY, rootZ) &&
                                  !multires::MrIsUniform(nest.blocks[slot]));
                        nest_detail::StoreCellAt(nest, slot, 0, first);
                    }
                }
            }

            EnableRefineCellPlacement(nest, table);  // MakeLabBoxNest と同じ(細かくする時の寄せ方。T-1188)

            return nest;
        }

    }  // namespace

    MultiresNest MakeGpuWorldNest(const BakedReactionTable& table, const GpuWorldOptions& options) {
        if (options.start == GpuWorldStart::Layout)
            return MakeLayoutBoxNest(table, options.shape);

        return MakeLabBoxNest(table, options.shape);
    }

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
            new GpuWorld(table, std::move(*box), std::move(*ring), MakeGpuWorldNest(table, options), options));
        if (!world->CreateResources(device))
            return std::unexpected("GpuWorld のバッファ・段を作れない");

        return world;
    }

    bool GpuWorld::CreateResources(ID3D12Device5* device) {
        const auto enqueue = gpu::LoadShader("sim/gpu_world_enqueue.cso");
        const auto apply = gpu::LoadShader("sim/gpu_world_apply.cso");
        const auto summarize = gpu::LoadShader("sim/gpu_world_summarize.cso");
        const auto extract = gpu::LoadShader("sim/gpu_world_extract.cso");
        if (!enqueue || !apply || !summarize || !extract)
            return false;

        ID3D12RootSignature* root = m_box.Nest().RootSignature();
        m_enqueuePipeline = gpu::CreateComputePipeline(device, root, *enqueue);
        m_applyPipeline = gpu::CreateComputePipeline(device, root, *apply);
        m_summarizePipeline = gpu::CreateComputePipeline(device, root, *summarize);
        m_extractPipeline = gpu::CreateComputePipeline(device, root, *extract);
        if (!m_enqueuePipeline || !m_applyPipeline || !m_summarizePipeline || !m_extractPipeline)
            return false;

        m_commandRing = gpu::CreateBuffer(device, RING_BYTES, gpu::BufferKind::UnorderedAccess);
        if (!m_commandRing)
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

    bool GpuWorld::TakeFrameCommands(FrameSlot& frame, const WorldFrameInput& input) {
        // --- 刻みを過ぎたコマンド(CPU の約束違反)はリングへ足さず、出来事に ---
        frame.cpuEvents.clear();
        frame.newCommands.clear();
        const uint64_t nextApplyTick = NextApplyTick(input.firstTick, input.firstUnit);
        std::optional<Command> previous = m_lastEnqueued;
        for (const Command& command : input.commands) {
            if (command.targetTick < nextApplyTick) {
                frame.cpuEvents.push_back({.tick = input.firstTick,
                                           .type = WorldEventType::CommandLate,
                                           .rawType = command.type,
                                           .detail = command.type});
                continue;
            }

            // --- リングは (targetTick, sequence) の昇順(GPU は先頭から順に当て、刻みを超えたら止まる)---
            if (previous && !CommandPrecedes(*previous, command)) {
                Log(Channel::Sim, Level::Error,
                    "GpuWorld のコマンドの並びが不正: 刻み {} 番号 {}(前のコマンド {} / {})", command.targetTick,
                    command.sequence, previous->targetTick, previous->sequence);
                frame.cpuEvents.clear();
                frame.newCommands.clear();
                return false;
            }

            frame.newCommands.push_back(command);
            previous = command;
        }

        return true;
    }

    void GpuWorld::RetireQueuedTicks(uint64_t endTick) {
        const auto applied = std::ranges::find_if(
            m_queuedTicks, [&](const QueuedTick& queued) { return queued.targetTick >= endTick; });
        for (auto queued = m_queuedTicks.begin(); queued != applied; ++queued)
            m_queuedCommandCount -= queued->count;

        m_queuedTicks.erase(m_queuedTicks.begin(), applied);
    }

    ID3D12CommandList* GpuWorld::RecordFrame(uint32_t slot, const WorldFrameInput& input) {
        if (!ValidateInput(slot, input))
            return nullptr;

        FrameSlot& frame = m_slots[slot];
        frame.keepAlive.clear();  // この枠の前のリストは GPU が終えている(呼ぶ側の約束)
        if (!TakeFrameCommands(frame, input))
            return nullptr;

        frame.firstTick = input.firstTick;
        frame.tickCount = input.unitCount;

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

            RecordRingClear(list);
            m_uploaded = true;
            GlobalUavBarrier(list);
        }

        if (!RecordEnqueue(list, frame))
            return nullptr;

        RecordSummaryClear(list, frame);
        if (!RecordUnits(list, slot, input))
            return nullptr;

        RetireQueuedTicks(input.firstTick + input.unitCount);
        if (input.extract)
            RecordExtract(list, slot, input);

        // --- 試験用: 世界の木を読み戻す(ReadState)---
        if (input.readBodies) {
            GlobalUavBarrier(list);
            m_box.RecordReadback(list);
        }

        m_box.Nest().SetExternalViews(0, 0);  // 枠のバッファを次のフレームの段に結んだままにしない
        RecordReadbacks(list, slot);
        if (FAILED(list->Close())) {
            Log(Channel::Sim, Level::Error, "GpuWorld のリストを閉じられない(slot {})", slot);
            return nullptr;
        }

        return list;
    }

    // 最初のフレーム: リングの見出し(先頭・末尾)を 0 に
    void GpuWorld::RecordRingClear(ID3D12GraphicsCommandList10* list) {
        list->CopyBufferRegion(m_commandRing.Get(), 0, m_summaryZeros.Get(), 0, RING_HEADER_BYTES);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(m_commandRing.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    // 新しいコマンドを枠の写しへ書き、GPU のリングの末尾へ足す(EnqueueWorldCommands)
    bool GpuWorld::RecordEnqueue(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        if (frame.newCommands.empty())
            return true;

        void* mapped = nullptr;
        const D3D12_RANGE noRead{.Begin = 0, .End = 0};
        if (FAILED(frame.commandUpload->Map(0, &noRead, &mapped)))
            return false;

        const std::span<const Command> commands = frame.newCommands;
        std::memcpy(mapped, commands.data(), commands.size_bytes());
        frame.commandUpload->Unmap(0, nullptr);

        // 列のバッファは COMMON から COPY_DEST へ暗黙に上がる(バッファはリストの終わりに COMMON へ戻る)
        list->CopyBufferRegion(frame.commands.Get(), 0, frame.commandUpload.Get(), 0, commands.size_bytes());
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(frame.commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);

        const auto count = static_cast<uint32_t>(commands.size());
        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_commandRing->GetGPUVirtualAddress(), frame.commands->GetGPUVirtualAddress());
        nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_enqueuePipeline.Get(),
                                    DivideUp(count, gpuworld::GW_GROUP_THREADS), {count, m_ringTail, 0, 0});

        // --- CPU の側: 末尾・刻みごとの数・最後のコマンド ---
        m_ringTail += count;
        for (const Command& command : commands) {
            if (m_queuedTicks.empty() || m_queuedTicks.back().targetTick != command.targetTick)
                m_queuedTicks.push_back({.targetTick = command.targetTick});

            ++m_queuedTicks.back().count;
        }

        m_queuedCommandCount += count;
        m_lastEnqueued = commands.back();

        return true;
    }

    // 刻み tick のコマンドをリングの先頭から当てる(1 グループ 256 スレッド。ApplyWorldCommands)
    void GpuWorld::RecordApply(ID3D12GraphicsCommandList10* list, uint64_t tick) {
        GlobalUavBarrier(list);  // 前の段(Enqueue・前の刻みの要約)がリングとセルを読み書きし終える

        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_commandRing->GetGPUVirtualAddress(), 0);
        nest.RecordExternalDispatch(
            list, m_ring.GpuAddress(), m_applyPipeline.Get(), 1,
            {static_cast<uint32_t>(tick), static_cast<uint32_t>(tick >> 32), lab::LabPackShape(m_options.shape),
             static_cast<uint32_t>(m_table.species.size())});

        GlobalUavBarrier(list);  // 刻みの段が当てたセルを読む
    }

    void GpuWorld::RecordSummaryClear(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        list->CopyBufferRegion(frame.summaries.Get(), 0, m_summaryZeros.Get(), 0, FRAME_SUMMARY_BYTES);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(frame.summaries.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    // 刻みごと: 表の差し替え → リングからコマンドを当てる → 刻む → 要約 → タイムスタンプ
    bool GpuWorld::RecordUnits(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input) {
        FrameSlot& frame = m_slots[slot];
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

            // コマンドは当てる段が当てたので、箱の刻みにはコマンドなしで(細かくする印も無い = 細かくする枠を持たない箱)
            RecordApply(list, tick);
            if (!m_box.RecordTickFromBuffer(list, m_ring.GpuAddress(), tick, {}, 0)) {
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
