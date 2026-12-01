// probe_world.cpp — 仮の世界の包み(R-1・T-1405。probe_world.h)

#include "sim/probe_world.h"

#include <algorithm>
#include <array>
#include <optional>

#include "core/log.h"

namespace bicameral::sim {
    // 口の値と仮の世界の値をそのまま渡す所(保存点の「使わない」・押した物の「無し」)
    static_assert(NO_SAVE_POINT == WORLD_NO_SAVE_POINT);
    static_assert(PROBE_PUSH_NOTHING == WORLD_PUSHED_NOTHING);

    namespace {
        // 仮の世界の場所の語(x | y << 8 | z << 16。セルの番号)→ セルの中心(mm)
        WorldPointMm ProbePlaceCenter(uint32_t place) {
            return ProbeViewVolume().CellCenter(place & 0xFFu, (place >> 8) & 0xFFu, (place >> 16) & 0xFFu);
        }

        // 世界の点 → 入るセル(格子の外は PROBE_GRID_SIZE = 当てないコマンドになる値)
        std::array<uint32_t, 3> ProbeCellOf(const WorldPointMm& point) {
            const std::optional<std::array<uint32_t, 3>> cell = ProbeViewVolume().CellOf(point);
            return cell ? *cell : std::array<uint32_t, 3>{PROBE_GRID_SIZE, PROBE_GRID_SIZE, PROBE_GRID_SIZE};
        }

        // 長さ(mm)→ セルの数(近い方へ丸める)
        uint32_t ProbeCells(uint32_t lengthMm) {
            return (lengthMm + (PROBE_CELL_SIZE_MM / 2)) / PROBE_CELL_SIZE_MM;
        }

        ProbeCommand ToProbePlaceCommand(const Command& command, const WorldPlaceDecoded& decoded) {
            const WorldPlace& place = decoded.place;
            const std::array<uint32_t, 3> cell = ProbeCellOf(place.center);
            const bool cylinder = place.kind == WorldPlaceKind::Cylinder;
            const ProbePlaceShape shape{.x = cell[0],
                                        .y = cell[1],
                                        .z = cell[2],
                                        .radius = ProbeCells(place.size1Mm),
                                        .replace = place.replace,
                                        .temperatureMilliKelvin = place.temperatureMilliKelvin,
                                        .kind = static_cast<uint32_t>(place.kind),
                                        .size2 = ProbeCells(place.size2Mm),
                                        .size3 = cylinder ? place.axis : ProbeCells(place.size3Mm)};

            // 材料の数は書いたまま(上限を超えたコマンドは仮の世界でも断られる。超えた行の中身は使われない)
            std::vector<SpeciesAmount> contents(decoded.count);
            const uint32_t read = std::min(decoded.count, WORLD_PLACE_MAX_SPECIES);
            for (uint32_t i = 0; i < read; ++i) {
                contents[i] = {
                    .species = decoded.amounts[i].species,
                    .amount = CellAmountFromDensity(decoded.amounts[i].micromolesPerCubicMeter, PROBE_CELL_SIZE_MM)};
            }

            return MakePlaceCommand(command.targetTick, command.sequence, shape, contents);
        }
    }  // namespace

    WorldTickSummary ToWorldSummary(const ProbeTickHash& hash) {
        return {
            .tick = hash.tick,
            .cellHash = hash.hash,
            .bodyHash = hash.bodyHash,
            .energy = hash.energy,
            .sourceEnergy = hash.sourceEnergy,
            .bodyHeatEnergy = hash.physicsHeatEnergy,
            .scheduledBlocks = hash.scheduledBlocks,
            .productsHeld = hash.limits.productsHeld,
            .candidatesLimited = hash.limits.candidatesLimited,
        };
    }

    WorldEvent ToWorldEvent(const ProbeEvent& event) {
        WorldEvent result{.tick = event.tick, .rawType = event.type, .detail = event.place};
        switch (event.type) {
            case PROBE_EVENT_POKE_APPLIED:
                result.type = WorldEventType::PokeApplied;
                result.place = ProbePlaceCenter(event.place);
                break;
            case PROBE_EVENT_COMMAND_LATE: result.type = WorldEventType::CommandLate; break;
            case PROBE_EVENT_BODY_PUSHED: result.type = WorldEventType::BodyPushed; break;
            case PROBE_EVENT_PLACE_APPLIED:
                result.type = WorldEventType::PlaceApplied;
                result.place = ProbePlaceCenter(event.place);
                break;
            default: break;
        }
        return result;
    }

    WorldFrameReadback ToWorldReadback(const ProbeFrameReadback& readback) {
        WorldFrameReadback result;
        result.events.reserve(readback.events.size());
        for (const ProbeEvent& event : readback.events)
            result.events.push_back(ToWorldEvent(event));

        result.summaries.reserve(readback.hashes.size());
        for (const ProbeTickHash& hash : readback.hashes)
            result.summaries.push_back(ToWorldSummary(hash));

        result.droppedEventCount = readback.droppedEventCount;
        result.unitGpuTicks = readback.unitGpuTicks;
        result.firstUnit = readback.firstUnit;
        result.gpuBeginTimestamp = readback.gpuBeginTimestamp;
        result.gpuEndTimestamp = readback.gpuEndTimestamp;
        result.debugAssertCount = readback.debugAssertCount;
        return result;
    }

    WorldViewVolume ProbeViewVolume() {
        return {.originMm = {},
                .cellSizeMm = PROBE_CELL_SIZE_MM,
                .cellsPerSide = PROBE_GRID_SIZE,
                .targetCount = PROBE_EXTRACTION_COUNT};
    }

    std::span<const ProbeTableSwap> ToProbeTableSwaps(std::span<const WorldTableSwap> swaps,
                                                      std::vector<ProbeTableSwap>& storage) {
        storage.clear();
        for (const WorldTableSwap& swap : swaps)
            storage.push_back({.tick = swap.tick, .table = swap.table});
        return storage;
    }

    ProbeCommand ToProbeCommand(const Command& command) {
        if (const std::optional<WorldPointMm> point = DecodeWorldPoke(command)) {
            const std::array<uint32_t, 3> cell = ProbeCellOf(*point);
            return MakePokeCommand(command.targetTick, command.sequence, cell[0], cell[1], cell[2]);
        }

        if (const std::optional<WorldPlaceDecoded> place = DecodeWorldPlace(command))
            return ToProbePlaceCommand(command, *place);

        return command;
    }

    std::span<const ProbeCommand> ToProbeCommands(std::span<const Command> commands,
                                                  std::vector<ProbeCommand>& storage) {
        storage.clear();
        for (const Command& command : commands)
            storage.push_back(ToProbeCommand(command));
        return storage;
    }

    ID3D12CommandList* ProbeWorld::RecordFrame(uint32_t slot, const WorldFrameInput& input) {
        const ProbeSim* adoptFrom = nullptr;
        if (input.adoptFrom != nullptr) {
            const auto* source = dynamic_cast<const ProbeWorld*>(input.adoptFrom);
            if (source == nullptr) {
                Log(Channel::Sim, Level::Error, "写しの早送り: 写す元が仮の世界でない(同じ作りの世界からだけ写せる)");
                return nullptr;
            }
            adoptFrom = &source->m_sim;
        }

        ProbeFrameInput probeInput{
            .firstTick = input.firstTick,
            .firstUnit = input.firstUnit,
            .unitCount = input.unitCount,
            .extract = input.extract,
            .extractionTarget = input.extractionTarget,
            .commands = ToProbeCommands(input.commands, m_commandStorage),
            .readPhysics = input.readBodies,
            .saveTo = input.saveTo,
            .restoreFrom = input.restoreFrom,
            .adoptFrom = adoptFrom,
            .tableSwaps = ToProbeTableSwaps(input.tableSwaps, m_swapStorage),
        };

        // 抽出の後: 仮の世界のフック(世界のセルを読む)→ 口のフック(見る体積だけ)の順
        if (m_probeExtractHook || input.afterExtract) {
            probeInput.afterExtract = [this, &input](ID3D12GraphicsCommandList10* list,
                                                     const ProbeExtractContext& context) {
                if (m_probeExtractHook)
                    m_probeExtractHook(list, context);

                if (input.afterExtract) {
                    input.afterExtract(list, {.tick = context.tick,
                                              .slot = context.slot,
                                              .view = context.extraction,
                                              .debugRing = context.debugRing,
                                              .keepAlive = context.keepAlive});
                }
            };
        }

        return m_sim.RecordFrame(slot, probeInput);
    }

    WorldFrameReadback ProbeWorld::ReadFrame(uint32_t slot) {
        m_lastReadback = m_sim.ReadFrame(slot);
        return ToWorldReadback(m_lastReadback);
    }

}  // namespace bicameral::sim
