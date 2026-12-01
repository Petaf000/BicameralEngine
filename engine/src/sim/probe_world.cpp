// probe_world.cpp — 仮の世界の包み(R-1・T-1405。probe_world.h)

#include "sim/probe_world.h"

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
            .commands = input.commands,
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
