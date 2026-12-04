// lab_world_session.cpp — 新しい世界の箱の形の実験室。使い方とデータの流れは lab_world_session.h。
#include "sim/lab_world_session.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <iterator>
#include <string_view>
#include <utility>

#include "core/aliases.h"
#include "core/log.h"
#include "sim/species_remap.h"

namespace bicameral::sim {
    namespace {

        [[nodiscard]] uint64_t AmountOf(const reaction::RxCell& cell, uint32_t species) {
            for (uint32_t i = 0; i < cell.speciesCount; ++i) {
                if (cell.species[i] == species)
                    return cell.amounts[i];
            }

            return 0;
        }

        [[nodiscard]] uint64_t Distance(uint64_t a, uint64_t b) {
            return a > b ? a - b : b - a;
        }

        // セル 1 つ: エネルギーと、どちらかに出る物質の量の差(gpu_world_reference_test と同じ見方)。外れたら数え、最初の 1 つを説明する
        void CompareCell(LabWorldComparison& result, const reaction::RxCell& a, const reaction::RxCell& b,
                         uint32_t speciesCount, const LabWorldTolerance& tolerance, std::string_view where) {
            const auto divisor = static_cast<int64_t>(std::max<uint64_t>(tolerance.relativeDivisor, 1));
            const int64_t energyDifference = std::abs(a.energy - b.energy);
            bool inside = energyDifference <= std::max(tolerance.energyMilliJoules, std::abs(b.energy) / divisor);
            result.maxEnergyDifference = std::max(result.maxEnergyDifference, energyDifference);

            for (uint32_t species = 0; species < speciesCount; ++species) {
                const uint64_t amountB = AmountOf(b, species);
                const uint64_t difference = Distance(AmountOf(a, species), amountB);
                result.maxAmountDifference = std::max(result.maxAmountDifference, difference);
                inside = inside &&
                         difference <= std::max(tolerance.amountMicromoles, amountB / static_cast<uint64_t>(divisor));
            }

            if (!inside && result.outside++ == 0)
                result.first = std::format("{}: エネルギー GPU {} / CPU {} mJ", where, a.energy, b.energy);
        }

        // 細かくしたブロック(レベル 1 以上の本物。T-1557): CPU の本物のブロックごとに、同じ場所の GPU のブロックの覆われていない
        // セルを比べる。GPU に無いブロック・細かくしたブロックの数の違いは外れ(木の形が違う)
        void CompareFineBlocks(LabWorldComparison& result, const MultiresNest& gpu, const MultiresNest& cpu,
                               uint32_t speciesCount, const LabWorldTolerance& tolerance) {
            const uint32_t gpuRefined = LabRefinedBlockCount(gpu);
            const uint32_t cpuRefined = LabRefinedBlockCount(cpu);
            if (gpuRefined != cpuRefined && result.outside++ == 0)
                result.first = std::format("細かくしたブロックの数: GPU {} / CPU {}", gpuRefined, cpuRefined);

            for (uint32_t slot = 0; slot < cpu.capacity.worldBlocks; ++slot) {
                const multires::MrBlock& block = cpu.blocks[slot];
                if (block.kind != multires::MR_BLOCK_REAL || block.level == 0)
                    continue;

                const uint32_t gpuSlot = LookupBlock(gpu, block.level, block.originX, block.originY, block.originZ);
                if (gpuSlot == multires::MR_NO_BLOCK) {
                    if (result.outside++ == 0) {
                        result.first = std::format("レベル {} のブロック ({}, {}, {}) が GPU に無い", block.level,
                                                   block.originX, block.originY, block.originZ);
                    }

                    continue;
                }

                for (uint32_t index = 0; index < multires::MR_BLOCK_CELLS; ++index) {
                    if (multires::MrIsCoveredCell(block, index))
                        continue;

                    result.cells += 1;
                    const std::string where = std::format(
                        "レベル {} のセル ({}, {}, {})", block.level, block.originX + multires::MrCellX(index),
                        block.originY + multires::MrCellY(index), block.originZ + multires::MrCellZ(index));
                    CompareCell(result, LoadNestCell(gpu, gpuSlot, index), LoadNestCell(cpu, slot, index), speciesCount,
                                tolerance, where);
                }
            }
        }

        // 箱のセル(レベル 0)と、細かくしたブロックのセル(T-1557)
        LabWorldComparison CompareNests(const MultiresNest& gpu, const MultiresNest& cpu,
                                        const BakedReactionTable& table, lab::LabBoxShape shape,
                                        const LabWorldTolerance& tolerance) {
            LabWorldComparison result{.cells = LabBoxCellCount(shape)};
            const auto speciesCount = static_cast<uint32_t>(table.species.size());
            for (uint32_t index = 0; index < result.cells; ++index) {
                const std::string where = std::format("セル ({}, {}, {})", lab::LabCellX(index), lab::LabCellY(index),
                                                      lab::LabCellZ(index));
                CompareCell(result, LabBoxCell(gpu, index, shape), LabBoxCell(cpu, index, shape), speciesCount,
                            tolerance, where);
            }

            if (shape.refineBlocks > 0)
                CompareFineBlocks(result, gpu, cpu, speciesCount, tolerance);

            return result;
        }

    }  // namespace

    // --- 作る ---

    bool LabWorldSession::SupportsShape(lab::LabBoxShape shape) {
        return lab::LabShapeValid(shape);
    }

    GpuWorldOptions LabWorldSession::WorldOptions(lab::LabBoxShape shape) {
        return {.listType = D3D12_COMMAND_LIST_TYPE_COMPUTE, .shape = shape, .start = GpuWorldStart::LabFill};
    }

    std::expected<LabWorldSession, std::string> LabWorldSession::Create(ID3D12Device5* device,
                                                                        const BakedReactionTable& table,
                                                                        uint64_t tableVersion, lab::LabBoxShape shape) {
        if (!SupportsShape(shape)) {
            return std::unexpected(
                std::format("新しい世界の実験室は細かくする枠を持たない箱だけ({}×{}×{}・細かくする枠 {})", shape.rootsX,
                            shape.rootsY, shape.rootsZ, shape.refineBlocks));
        }

        auto world = GpuWorld::Create(device, table, WorldOptions(shape));
        if (!world)
            return std::unexpected(world.error());

        auto queue = gpu::Queue::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, L"LabWorld");
        if (!queue)
            return std::unexpected(queue.error());

        return LabWorldSession(device, table, tableVersion, shape, std::move(*world), std::move(*queue));
    }

    LabWorldSession::LabWorldSession(ID3D12Device5* device, BakedReactionTable table, uint64_t tableVersion,
                                     lab::LabBoxShape shape, std::unique_ptr<GpuWorld> world, gpu::Queue queue)
        : m_device(device),
          m_initialVersion(tableVersion),
          m_latestVersion(tableVersion),
          m_shape(shape),
          m_world(std::move(world)),
          m_queue(std::move(queue)) {
        m_tables.emplace(tableVersion, std::move(table));
    }

    LabWorldSession::~LabWorldSession() {
        // 動かした後(世界が無い)は何もしない。GPU が使っている間に世界を捨てない
        if (m_world != nullptr && m_queue)
            m_queue->WaitIdle();
    }

    // --- 置く ---

    bool LabWorldSession::Queue(const Command& command) {
        if (m_pending.size() + 1 >= LAB_MAX_COMMANDS_PER_TICK || Replaying())
            return false;

        m_pending.push_back(command);
        m_sequence += 1;

        return true;
    }

    bool LabWorldSession::Place(LabCellPosition cell, std::span<const SpeciesAmount> contents,
                                uint32_t temperatureMilliKelvin) {
        return Queue(MakeLabFillCommand(m_scheduledTicks, m_sequence, cell, contents, temperatureMilliKelvin));
    }

    bool LabWorldSession::SetTemperature(LabCellPosition cell, uint32_t temperatureMilliKelvin) {
        return Queue(MakeLabTemperatureCommand(m_scheduledTicks, m_sequence, cell, temperatureMilliKelvin));
    }

    bool LabWorldSession::PlaceRegion(LabCellRange range, std::span<const SpeciesAmount> contents,
                                      uint32_t temperatureMilliKelvin) {
        return Queue(MakeLabFillRegionCommand(m_scheduledTicks, m_sequence, range, contents, temperatureMilliKelvin));
    }

    bool LabWorldSession::SetTemperatureRegion(LabCellRange range, uint32_t temperatureMilliKelvin) {
        return Queue(MakeLabTemperatureRegionCommand(m_scheduledTicks, m_sequence, range, temperatureMilliKelvin));
    }

    bool LabWorldSession::Refine(LabCellRange range, uint32_t levels) {
        return Queue(MakeLabRefineCommand(m_scheduledTicks, m_sequence, range, levels));
    }

    // --- 進める ---

    std::expected<void, std::string> LabWorldSession::Step(uint32_t tickCount) {
        m_scheduledTicks += tickCount;

        return Poll();
    }

    std::expected<void, std::string> LabWorldSession::Poll() {
        for (;;) {
            auto read = ReadOldest(false);
            if (!read)
                return std::unexpected(read.error());

            if (!*read)
                break;
        }

        return SubmitFrames();
    }

    bool LabWorldSession::StateReadInFlight() const {
        return std::ranges::any_of(m_slots, [](const Slot& slot) { return slot.busy && slot.readsState; });
    }

    void LabWorldSession::RequestState() {
        if (StateReadInFlight() || m_slots[m_nextSlot].busy)
            return;

        // 置いて未だの操作は次の Step まで残す(単位の無い枠にコマンドを載せない)
        std::vector<Command> held = std::exchange(m_pending, {});
        auto submitted = SubmitFrame(0, true);
        m_pending = std::move(held);
        if (!submitted)
            Log(Channel::Sim, Level::Warning, "実験室: 状態の読み戻しを頼めない: {}", submitted.error());
    }

    std::expected<void, std::string> LabWorldSession::Finish() {
        const auto anyBusy = [&] {
            return std::ranges::any_of(m_slots, [](const Slot& slot) { return slot.busy; });
        };
        while (Busy() || anyBusy()) {
            if (auto submitted = SubmitFrames(); !submitted)
                return submitted;

            auto read = ReadOldest(true);
            if (!read)
                return std::unexpected(read.error());

            if (!*read)
                return std::unexpected("実験室: 予定のティックが残っているのに投げた枠が無い");
        }

        return {};
    }

    std::expected<void, std::string> LabWorldSession::SubmitFrames() {
        // 計器をティックごとに読むなら 1 ティックの枠に読み戻しを付ける(置き場は 1 つなので、前の読み戻しを読むまで待つ)
        const bool everyTick = m_gaugeEveryTick;
        const uint32_t ticksPerFrame = everyTick ? 1u : m_world->MaxUnitsPerFrame() / m_world->UnitsPerTick();
        while (m_recordedTicks < m_scheduledTicks && !m_slots[m_nextSlot].busy) {
            if (everyTick && StateReadInFlight())
                break;

            const uint64_t remaining = m_scheduledTicks - m_recordedTicks;
            if (auto submitted = SubmitFrame(static_cast<uint32_t>(std::min<uint64_t>(remaining, ticksPerFrame)),
                                             everyTick);
                !submitted)
                return submitted;
        }

        return {};
    }

    std::expected<void, std::string> LabWorldSession::SubmitFrame(uint32_t tickCount, bool readState) {
        // --- この枠のティックのコマンド(置いた物は最初のティック・再生の記録はその刻みまで)---
        const uint64_t endTick = m_recordedTicks + tickCount;
        std::vector<Command> commands = std::exchange(m_pending, {});
        const auto due = std::ranges::stable_partition(m_scheduled,
                                                       [&](const Command& c) { return c.targetTick < endTick; });
        commands.insert(commands.begin(), m_scheduled.begin(), due.begin());
        m_scheduled.erase(m_scheduled.begin(), due.begin());
        std::ranges::sort(commands, [](const Command& a, const Command& b) { return CommandPrecedes(a, b); });

        if (commands.size() > m_world->FreeCommandSlots())
            return std::unexpected(std::format("実験室: コマンド {} 個がリングに入らない", commands.size()));

        // --- この枠のティックの表の差し替え(印。GpuWorld は記録の時に表を写す)---
        std::vector<WorldTableSwap> swaps;
        for (const TableMark& mark : m_marks) {
            if (mark.tick >= m_recordedTicks && mark.tick < endTick)
                swaps.push_back({.tick = mark.tick, .table = &m_tables.at(mark.version)});
        }

        const WorldFrameInput input{.firstTick = m_recordedTicks,
                                    .unitCount = tickCount * m_world->UnitsPerTick(),
                                    .commands = commands,
                                    .readBodies = readState,
                                    .tableSwaps = swaps};
        ID3D12CommandList* list = m_world->RecordFrame(m_nextSlot, input);
        if (list == nullptr)
            return std::unexpected(std::format("実験室: ティック {} からの枠を記録できない", m_recordedTicks));

        m_slots[m_nextSlot] = {
            .fence = m_queue->Submit(list), .busy = true, .readsState = readState, .stateTick = endTick};
        m_nextSlot = (m_nextSlot + 1) % GpuWorld::FRAME_SLOT_COUNT;
        m_history.insert(m_history.end(), commands.begin(), commands.end());
        m_recordedTicks = endTick;

        return {};
    }

    std::expected<bool, std::string> LabWorldSession::ReadOldest(bool wait) {
        Slot& slot = m_slots[m_oldestSlot];
        if (!slot.busy)
            return false;

        if (!m_queue->IsComplete(slot.fence)) {
            if (!wait)
                return false;

            if (!m_queue->WaitCpu(slot.fence))
                return std::unexpected("実験室: GPU のデバイスが失われた");
        }

        const WorldFrameReadback readback = m_world->ReadFrame(m_oldestSlot);
        slot.busy = false;
        if (slot.readsState) {
            m_state = MakeGpuWorldNest(m_tables.at(m_initialVersion), WorldOptions(m_shape));
            if (!m_world->ReadState(m_state))
                return std::unexpected("実験室: 世界の木を読み戻せない");

            m_stateTick = slot.stateTick;
            m_hasState = true;
            RecordGauge();
        }

        m_oldestSlot = (m_oldestSlot + 1) % GpuWorld::FRAME_SLOT_COUNT;
        m_assertCount += readback.debugAssertCount;

        // --- ハッシュの列と、再生なら記録との突き合わせ ---
        for (const WorldTickSummary& summary : readback.summaries) {
            const uint64_t index = m_hashes.size();
            m_hashes.push_back(summary.WorldHash());
            const bool diverged = index < m_replayEnd && index < m_replayHashes.size() &&
                                  m_replayHashes[index] != summary.WorldHash();
            if (diverged && !m_replayDivergence) {
                m_replayDivergence = index;

                Log(Channel::Sim, Level::Warning, "実験室: 再生がティック {} で記録と違った", index);
            }
        }

        return true;
    }

    // --- CPU と並べて比べる ---

    std::expected<LabWorldComparison, std::string> LabWorldSession::CompareWithCpu(const LabWorldTolerance& tolerance) {
        if (auto finished = Finish(); !finished)
            return std::unexpected(finished.error());

        // --- 今のティックの状態を読み戻す(単位の無い枠。Finish で枠は全部空いている)---
        RequestState();
        if (auto finished = Finish(); !finished)
            return std::unexpected(finished.error());

        if (!m_hasState || m_stateTick != m_recordedTicks)
            return std::unexpected("実験室: 今のティックの状態を読み戻せない");

        // --- CPU の参照: 初めの箱から、ティックごとに同じコマンドを当てて刻む ---
        // (印のティックは当てる前に表を替える = GpuWorld の差し替えと同じ順)
        const BakedReactionTable* table = &m_tables.at(m_initialVersion);
        MultiresNest cpu = MakeGpuWorldNest(*table, WorldOptions(m_shape));
        size_t next = 0;
        for (uint64_t tick = 0; tick < m_recordedTicks; ++tick) {
            for (const TableMark& mark : m_marks) {
                if (mark.tick != tick)
                    continue;

                // 物質の一覧が変わる表: 箱の全部のセルを名前で付け替える(GpuWorld と同じ RxRemapCell。T-1542)
                const BakedReactionTable& nextTable = m_tables.at(mark.version);
                const auto remap = BuildSpeciesRemap(*table, nextTable);
                if (!remap)
                    return std::unexpected("実験室: CPU の参照で物質を付け替えられない: " + remap.error());

                static_cast<void>(RemapLabBox(cpu, *remap, nextTable));
                table = &nextTable;
            }

            std::vector<Command> now;
            while (next < m_history.size() && m_history[next].targetTick == tick)
                now.push_back(m_history[next++]);

            StepLabBox(cpu, *table, tick, now, m_shape);
        }

        LabWorldComparison comparison = CompareNests(m_state, cpu, *table, m_shape, tolerance);
        comparison.tick = m_recordedTicks;

        return comparison;
    }

    // --- 初めから・記録・再生 ---

    std::expected<void, std::string> LabWorldSession::Reset() {
        return ResetTo(m_latestVersion);
    }

    std::expected<void, std::string> LabWorldSession::ResetTo(uint64_t version) {
        m_queue->WaitIdle();
        auto world = GpuWorld::Create(m_device, m_tables.at(version), WorldOptions(m_shape));
        if (!world)
            return std::unexpected(world.error());

        m_world = std::move(*world);
        m_slots = {};
        m_nextSlot = 0;
        m_oldestSlot = 0;
        m_recordedTicks = 0;
        m_scheduledTicks = 0;
        m_sequence = 0;
        m_pending.clear();
        m_scheduled.clear();
        m_history.clear();
        m_marks.clear();
        m_initialVersion = version;
        m_hashes.clear();
        m_replayHashes.clear();
        m_replayEnd = 0;
        m_replayDivergence.reset();
        m_hasState = false;
        m_gauge.clear();

        return {};
    }

    LabRecording LabWorldSession::Recording() const {
        // 確かめられたティック(ハッシュを読んだ所)までに当たるコマンドと印だけ。印は仮の世界の記録と同じ形のコマンドにする
        LabRecording recording{.shape = m_shape,
                               .tableVersion = m_initialVersion,
                               .tickCount = m_hashes.size(),
                               .hashes = m_hashes,
                               .hashKind = LabHashKind::GpuWorldSummary};
        std::ranges::copy_if(m_history, std::back_inserter(recording.commands),
                             [&](const Command& command) { return command.targetTick < recording.tickCount; });

        std::vector<uint64_t> versions = {m_initialVersion};
        for (const TableMark& mark : m_marks) {
            if (mark.tick >= recording.tickCount)
                continue;

            recording.commands.push_back(MakeLabTableCommand(mark.tick, mark.sequence, mark.version));
            versions.push_back(mark.version);
        }

        std::ranges::sort(recording.commands, [](const Command& a, const Command& b) { return CommandPrecedes(a, b); });

        // --- 使った表の中身(版の昇順・重ならない。中身の分からない表は入らない)---
        std::ranges::sort(versions);
        const auto [first, last] = std::ranges::unique(versions);
        versions.erase(first, last);
        for (const uint64_t version : versions) {
            const auto found = m_tableBytes.find(version);
            if (found != m_tableBytes.end() && !found->second.empty())
                recording.tables.push_back({.version = version, .bytes = found->second});
        }

        return recording;
    }

    // --- 表 ---

    void LabWorldSession::AddTable(const BakedReactionTable& table, uint64_t tableVersion, std::string tableBytes) {
        m_tables.insert_or_assign(tableVersion, table);
        if (!tableBytes.empty())
            m_tableBytes.insert_or_assign(tableVersion, std::move(tableBytes));
    }

    std::expected<void, std::string> LabWorldSession::ChangeTable(const BakedReactionTable& table,
                                                                  uint64_t tableVersion, std::string tableBytes) {
        if (tableVersion == 0)
            return std::unexpected("表の版が 0(印が表を指せない)");

        // --- 最新の表(前の印)から替えられるか・まだ投げていない置く操作の材料を新しい表の ID へ(T-1542)---
        if (auto changeable = GpuWorld::CheckTableChange(Table(), table); !changeable)
            return changeable;

        const auto remap = BuildSpeciesRemap(Table(), table);
        if (!remap)
            return std::unexpected(remap.error());

        for (Command& command : m_pending)
            command = RemapLabCommand(command, *remap);

        AddTable(table, tableVersion, std::move(tableBytes));

        // --- 同じティックの印は最後の表だけ(今の表に戻したなら印を消す)---
        const uint64_t tick = m_scheduledTicks;
        std::erase_if(m_marks,
                      [&](const TableMark& mark) { return mark.tick == tick && mark.tick >= m_recordedTicks; });
        const uint64_t before = m_marks.empty() ? m_initialVersion : m_marks.back().version;
        if (tableVersion != before) {
            m_marks.push_back({.tick = tick, .sequence = m_sequence, .version = tableVersion});
            m_sequence += 1;
        }

        m_latestVersion = tableVersion;

        return {};
    }

    const BakedReactionTable& LabWorldSession::TableAt(uint64_t tick) const {
        uint64_t version = m_initialVersion;
        for (const TableMark& mark : m_marks) {
            if (mark.tick < tick)
                version = mark.version;
        }

        return m_tables.at(version);
    }

    // --- 計器(T-1543)---

    void LabWorldSession::SetGaugeCell(uint32_t cellWord) {
        if (!lab::LabCellWordInBox(m_shape, cellWord) || cellWord == m_gaugeCell)
            return;

        m_gaugeCell = cellWord;
        m_gauge.clear();
    }

    void LabWorldSession::RecordGauge() {
        // S(0) は刻みを終えていない。同じ状態(単位の無い読み戻し)は 1 回だけ
        if (m_stateTick == 0 || (!m_gauge.empty() && m_gauge.back().tick + 1 >= m_stateTick))
            return;

        // 物質の一覧が変わった表の後は、それまでの値を捨てる(添字は前の表の物質 ID で、意味が変わる。仮の世界の実験室と同じ)
        const BakedReactionTable& table = TableAt(m_stateTick);
        if (table.speciesNames != m_gaugeSpecies) {
            m_gauge.clear();
            m_gaugeSpecies = table.speciesNames;
        }

        // 上限を超えたら古い方の 4 分の 1 を捨てる(毎回詰め直さない)
        if (m_gauge.size() >= LAB_GAUGE_MAX_SAMPLES)
            m_gauge.erase(m_gauge.begin(), m_gauge.begin() + static_cast<std::ptrdiff_t>(LAB_GAUGE_MAX_SAMPLES / 4));

        m_gauge.push_back(SampleLabGauge(m_state, table, m_stateTick - 1, m_gaugeCell, m_shape));
    }

    // --- 再生 ---

    std::expected<void, std::string> LabWorldSession::Replay(const LabRecording& recording) {
        if (!SameLabShape(recording.shape, m_shape))
            return std::unexpected("記録の箱の形がこの実験室と違う");

        // --- 記録の表(ティック 0 と印)を全部持っているか、流す前に確かめる ---
        const uint64_t initial = recording.tableVersion != 0 ? recording.tableVersion : m_latestVersion;
        std::vector<TableMark> marks;
        std::vector<Command> commands;
        for (const Command& command : recording.commands) {
            if (const auto version = LabTableVersionOf(command); version)
                marks.push_back({.tick = command.targetTick, .sequence = command.sequence, .version = *version});
            else
                commands.push_back(command);
        }

        if (!HasTable(initial))
            return std::unexpected(std::format("記録のティック 0 の表(版 {:016x})をこの実験室が持っていない", initial));

        for (const TableMark& mark : marks) {
            if (!HasTable(mark.version))
                return std::unexpected(std::format("記録の印の表(版 {:016x})をこの実験室が持っていない", mark.version));
        }

        const uint64_t latest = m_latestVersion;
        if (auto reset = ResetTo(initial); !reset)
            return reset;

        // 印は 1 つ前の表から替えられること(物質の一覧が続けて変わる記録。T-1542)
        const BakedReactionTable* before = &m_tables.at(initial);
        for (const TableMark& mark : marks) {
            const BakedReactionTable& next = m_tables.at(mark.version);
            if (auto changeable = GpuWorld::CheckTableChange(*before, next); !changeable)
                return std::unexpected(changeable.error());

            before = &next;
        }

        m_latestVersion = marks.empty() ? initial : marks.back().version;
        m_marks = std::move(marks);
        m_scheduled = std::move(commands);
        m_replayHashes = recording.hashes;
        m_replayEnd = recording.tickCount;
        m_sequence = 0;
        for (const Command& command : recording.commands)
            m_sequence = std::max(m_sequence, command.sequence + 1);

        if (auto stepped = Step(static_cast<uint32_t>(recording.tickCount)); !stepped)
            return stepped;

        // 流し終えて最新の表と違えば、次のティックから最新の表に替える(実験室の表は世界と同じ。ADR-0054 の 3)
        if (latest != m_latestVersion)
            return ChangeTable(m_tables.at(latest), latest);

        return {};
    }

}  // namespace bicameral::sim
