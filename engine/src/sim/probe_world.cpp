// probe_world.cpp — 仮の世界の包み(R-1・T-1405。probe_world.h)

#include "sim/probe_world.h"

#include <algorithm>
#include <array>
#include <optional>

#include "core/log.h"
#include "gpu/resources.h"
#include "sim/gpu_world.h"
#include "sim/world_query.h"

namespace bicameral::sim {
    // 口の値と仮の世界の値をそのまま渡す所(保存点の「使わない」・押した物の「無し」)
    static_assert(NO_SAVE_POINT == WORLD_NO_SAVE_POINT);
    static_assert(PROBE_PUSH_NOTHING == WORLD_PUSHED_NOTHING);

    namespace {

        // 置く形の長さ → セルの丸めを新しい世界(GpuWorld::ToGpuWorldBoxCommand)と同じにする(T-1564 で gpu_world.cpp から移した)
        static_assert(GpuWorld::CELL_SIZE_MM == PROBE_CELL_SIZE_MM);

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
            const CellEditPlaceShape shape{.x = cell[0],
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

            return MakeCellPlaceCommand(command.targetTick, command.sequence, shape, contents);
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
        // 前のティックの境界の抽出(T-1593)は作れない(ExtractsPreviousTick が偽 = 呼ぶ側は最後のティックだけを抽出する)
        if (input.extractPrevious) {
            Log(Channel::Sim, Level::Error, "仮の世界は前のティックの境界を抽出できない(ExtractsPreviousTick が偽)");
            return nullptr;
        }

        if (!input.queries.empty() && m_querySlot != WORLD_NO_SAVE_POINT && m_querySlot != slot) {
            Log(Channel::Sim, Level::Error, "仮の世界の問い合わせ: 前の問い合わせ(枠 {})をまだ読んでいない",
                m_querySlot);
            return nullptr;
        }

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
            .writeSolidMark = input.writeSolidMark,
            .commands = ToProbeCommands(input.commands, m_commandStorage),
            .readPhysics = input.readBodies,
            .saveTo = input.saveTo,
            .restoreFrom = input.restoreFrom,
            .adoptFrom = adoptFrom,
            .tableSwaps = ToProbeTableSwaps(input.tableSwaps, m_swapStorage),
        };

        // 問い合わせ(T-1529): 単位の後ろの境界のセルは抽出のフックの中で写す(問い合わせのフレームは見る体積も書く)
        const bool querying = !input.queries.empty();
        probeInput.extract = probeInput.extract || querying;

        // 抽出の後: 問い合わせの写し → 口のフック(見る体積だけ)の順
        if (input.afterExtract || querying) {
            probeInput.afterExtract = [this, &input, querying](ID3D12GraphicsCommandList10* list,
                                                               const ProbeExtractContext& context) {
                if (querying)
                    RecordQueryCopy(list, context.tick);

                if (input.afterExtract) {
                    input.afterExtract(list, {.tick = context.tick,
                                              .slot = context.slot,
                                              .view = context.extraction,
                                              .debugRing = context.debugRing,
                                              .keepAlive = context.keepAlive});
                }
            };
        }

        ID3D12CommandList* list = m_sim.RecordFrame(slot, probeInput);
        if (list != nullptr && querying) {
            m_queries.assign(input.queries.begin(), input.queries.end());
            m_querySlot = slot;
        }

        return list;
    }

    WorldFrameReadback ProbeWorld::ReadFrame(uint32_t slot) {
        m_lastReadback = m_sim.ReadFrame(slot);
        WorldFrameReadback result = ToWorldReadback(m_lastReadback);
        if (slot == m_querySlot) {
            result.queryAnswers = AnswerQueries();
            m_querySlot = WORLD_NO_SAVE_POINT;
        }

        return result;
    }

    // --- 問い合わせ(T-1529)---

    // フックの時、セルと熱のキャッシュは UAV。S(tick) の世代を写して UAV に戻す
    void ProbeWorld::RecordQueryCopy(ID3D12GraphicsCommandList10* list, uint64_t tick) {
        constexpr uint64_t CELL_BYTES = uint64_t{PROBE_CELL_COUNT} * sizeof(reaction::RxCell);
        constexpr uint64_t THERMAL_BYTES = uint64_t{PROBE_CELL_COUNT} * sizeof(reaction::HcThermalCache);
        if (!m_queryCells || !m_queryThermal) {
            ComPtr<ID3D12Device5> device;
            if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
                return;

            m_queryCells = gpu::CreateBuffer(device.Get(), CELL_BYTES, gpu::BufferKind::Readback);
            m_queryThermal = gpu::CreateBuffer(device.Get(), THERMAL_BYTES, gpu::BufferKind::Readback);
            if (!m_queryCells || !m_queryThermal)
                return;
        }

        ID3D12Resource* cells = m_sim.Cells();
        ID3D12Resource* thermal = m_sim.Thermal();
        const uint64_t generation = tick & 1;
        const auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> barriers = {gpu::Transition(cells, before, after),
                                                                    gpu::Transition(thermal, before, after)};
            list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        };
        transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(m_queryCells.Get(), 0, cells, generation * CELL_BYTES, CELL_BYTES);
        list->CopyBufferRegion(m_queryThermal.Get(), 0, thermal, generation * THERMAL_BYTES, THERMAL_BYTES);
        transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // 64³ のセル(0.5 m・原点 0)を世界の mm で足す。温度は熱のキャッシュ(セルの温度の正本)
    std::vector<uint64_t> ProbeWorld::AnswerQueries() {
        std::vector<reaction::RxCell> cells(PROBE_CELL_COUNT);
        std::vector<reaction::HcThermalCache> thermal(PROBE_CELL_COUNT);
        const bool read = m_queryCells && m_queryThermal &&
                          gpu::ReadBuffer(m_queryCells.Get(), std::as_writable_bytes(std::span(cells))) &&
                          gpu::ReadBuffer(m_queryThermal.Get(), std::as_writable_bytes(std::span(thermal)));
        if (!read) {
            Log(Channel::Sim, Level::Error, "仮の世界の問い合わせ: セルを読み戻せない");
            return std::vector<uint64_t>(m_queries.size(), 0);
        }

        return AnswerProbeQueries(m_queries, cells, thermal);
    }

    std::vector<uint64_t> AnswerProbeQueries(std::span<const WorldQuery> queries,
                                             std::span<const reaction::RxCell> cells,
                                             std::span<const reaction::HcThermalCache> thermal) {
        WorldQueryAccumulator answers(queries);
        if (cells.size() < PROBE_CELL_COUNT || thermal.size() < PROBE_CELL_COUNT)
            return answers.Answers();

        const auto center = [](uint32_t cell) {
            return (int64_t{cell} * PROBE_CELL_SIZE_MM) + (PROBE_CELL_SIZE_MM / 2);
        };
        for (uint32_t z = 0; z < PROBE_GRID_SIZE; ++z) {
            for (uint32_t y = 0; y < PROBE_GRID_SIZE; ++y) {
                for (uint32_t x = 0; x < PROBE_GRID_SIZE; ++x) {
                    const uint32_t index = ProbeCellIndex(x, y, z);
                    answers.Add({.x = center(x), .y = center(y), .z = center(z)}, PROBE_CELL_SIZE_MM,
                                thermal[index].temperature, cells[index]);
                }
            }
        }

        return answers.Answers();
    }

}  // namespace bicameral::sim
