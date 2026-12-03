// lab_world_session.cpp — 新しい世界の箱の形の実験室。使い方とデータの流れは lab_world_session.h。
#include "sim/lab_world_session.h"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <iterator>
#include <utility>

#include "core/aliases.h"
#include "core/log.h"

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

        // セルごと: エネルギーと、どちらかに出る物質の量の差(gpu_world_reference_test と同じ見方)
        LabWorldComparison CompareNests(const MultiresNest& gpu, const MultiresNest& cpu,
                                        const BakedReactionTable& table, lab::LabBoxShape shape,
                                        const LabWorldTolerance& tolerance) {
            LabWorldComparison result{.cells = LabBoxCellCount(shape)};
            const auto speciesCount = static_cast<uint32_t>(table.species.size());
            const auto divisor = static_cast<int64_t>(std::max<uint64_t>(tolerance.relativeDivisor, 1));
            for (uint32_t index = 0; index < result.cells; ++index) {
                const reaction::RxCell a = LabBoxCell(gpu, index, shape);
                const reaction::RxCell b = LabBoxCell(cpu, index, shape);
                const int64_t energyDifference = std::abs(a.energy - b.energy);
                bool inside = energyDifference <= std::max(tolerance.energyMilliJoules, std::abs(b.energy) / divisor);
                result.maxEnergyDifference = std::max(result.maxEnergyDifference, energyDifference);

                for (uint32_t species = 0; species < speciesCount; ++species) {
                    const uint64_t amountB = AmountOf(b, species);
                    const uint64_t difference = Distance(AmountOf(a, species), amountB);
                    result.maxAmountDifference = std::max(result.maxAmountDifference, difference);
                    inside = inside && difference <= std::max(tolerance.amountMicromoles,
                                                              amountB / static_cast<uint64_t>(divisor));
                }

                if (!inside && result.outside++ == 0) {
                    result.first = std::format("セル ({}, {}, {}): エネルギー GPU {} / CPU {} mJ", lab::LabCellX(index),
                                               lab::LabCellY(index), lab::LabCellZ(index), a.energy, b.energy);
                }
            }

            return result;
        }

    }  // namespace

    // --- 作る ---

    bool LabWorldSession::SupportsShape(lab::LabBoxShape shape) {
        return shape.rootsX == shape.rootsY && shape.rootsY == shape.rootsZ && shape.refineBlocks == 0;
    }

    GpuWorldOptions LabWorldSession::WorldOptions(lab::LabBoxShape shape) {
        return {.listType = D3D12_COMMAND_LIST_TYPE_COMPUTE, .shape = shape, .start = GpuWorldStart::LabFill};
    }

    std::expected<LabWorldSession, std::string> LabWorldSession::Create(ID3D12Device5* device,
                                                                        const BakedReactionTable& table,
                                                                        uint64_t tableVersion, lab::LabBoxShape shape) {
        if (!SupportsShape(shape)) {
            return std::unexpected(std::format("新しい世界の実験室は立方体に並べた根だけ({}×{}×{}・細かくする枠 {})",
                                               shape.rootsX, shape.rootsY, shape.rootsZ, shape.refineBlocks));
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
          m_table(std::move(table)),
          m_tableVersion(tableVersion),
          m_shape(shape),
          m_world(std::move(world)),
          m_queue(std::move(queue)) {}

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

    std::expected<void, std::string> LabWorldSession::Finish() {
        while (Busy()) {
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
        const uint32_t ticksPerFrame = m_world->MaxUnitsPerFrame() / m_world->UnitsPerTick();
        while (m_recordedTicks < m_scheduledTicks && !m_slots[m_nextSlot].busy) {
            const uint64_t remaining = m_scheduledTicks - m_recordedTicks;
            if (auto submitted = SubmitFrame(static_cast<uint32_t>(std::min<uint64_t>(remaining, ticksPerFrame)),
                                             false);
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

        const WorldFrameInput input{.firstTick = m_recordedTicks,
                                    .unitCount = tickCount * m_world->UnitsPerTick(),
                                    .commands = commands,
                                    .readBodies = readState};
        ID3D12CommandList* list = m_world->RecordFrame(m_nextSlot, input);
        if (list == nullptr)
            return std::unexpected(std::format("実験室: ティック {} からの枠を記録できない", m_recordedTicks));

        m_slots[m_nextSlot] = {.fence = m_queue->Submit(list), .busy = true};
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

        // --- 今のティックの状態を読み戻す(単位の無い枠。置いて未だの操作は次の Step まで残す)---
        std::vector<Command> held = std::exchange(m_pending, {});
        if (!m_slots[m_nextSlot].busy) {
            auto submitted = SubmitFrame(0, true);
            m_pending = std::move(held);
            if (!submitted)
                return std::unexpected(submitted.error());
        }

        while (m_slots[m_oldestSlot].busy) {
            auto read = ReadOldest(true);
            if (!read)
                return std::unexpected(read.error());
        }

        m_state = MakeGpuWorldNest(m_table, WorldOptions(m_shape));
        if (!m_world->ReadState(m_state))
            return std::unexpected("実験室: 世界の木を読み戻せない");

        m_stateTick = m_recordedTicks;

        // --- CPU の参照: 初めの箱から、ティックごとに同じコマンドを当てて刻む ---
        MultiresNest cpu = MakeGpuWorldNest(m_table, WorldOptions(m_shape));
        size_t next = 0;
        for (uint64_t tick = 0; tick < m_recordedTicks; ++tick) {
            std::vector<Command> now;
            while (next < m_history.size() && m_history[next].targetTick == tick)
                now.push_back(m_history[next++]);

            StepLabBox(cpu, m_table, tick, now, m_shape);
        }

        LabWorldComparison comparison = CompareNests(m_state, cpu, m_table, m_shape, tolerance);
        comparison.tick = m_recordedTicks;

        return comparison;
    }

    // --- 初めから・記録・再生 ---

    std::expected<void, std::string> LabWorldSession::Reset() {
        m_queue->WaitIdle();
        auto world = GpuWorld::Create(m_device, m_table, WorldOptions(m_shape));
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
        m_hashes.clear();
        m_replayHashes.clear();
        m_replayEnd = 0;
        m_replayDivergence.reset();

        return {};
    }

    LabRecording LabWorldSession::Recording() const {
        // 確かめられたティック(ハッシュを読んだ所)までに当たるコマンドだけ
        LabRecording recording{
            .shape = m_shape, .tableVersion = m_tableVersion, .tickCount = m_hashes.size(), .hashes = m_hashes};
        std::ranges::copy_if(m_history, std::back_inserter(recording.commands),
                             [&](const Command& command) { return command.targetTick < recording.tickCount; });

        return recording;
    }

    std::expected<void, std::string> LabWorldSession::Replay(const LabRecording& recording) {
        if (!SameLabShape(recording.shape, m_shape))
            return std::unexpected("記録の箱の形がこの実験室と違う");

        if (std::ranges::any_of(recording.commands, [](const Command& c) { return LabTableVersionOf(c).has_value(); }))
            return std::unexpected("表を替えた記録は新しい世界の実験室ではまだ流せない(T-1533)");

        if (auto reset = Reset(); !reset)
            return reset;

        m_scheduled = recording.commands;
        m_replayHashes = recording.hashes;
        m_replayEnd = recording.tickCount;
        m_sequence = recording.commands.empty() ? 0 : recording.commands.back().sequence + 1;

        return Step(static_cast<uint32_t>(recording.tickCount));
    }

}  // namespace bicameral::sim
