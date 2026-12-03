// play_metric_measure.cpp — 遊びの指標を測る(play_metric_measure.h。T-0432・ADR-0206)。
#include "sim/play_metric_measure.h"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "common/probe_sim.hlsli"
#include "core/aliases.h"
#include "core/log.h"

namespace bicameral::sim {

    namespace {

        std::vector<ProbeCommand> MakePokeCommands(const PlayMetric& metric) {
            std::vector<ProbeCommand> commands;
            uint32_t sequence = 0;
            for (const PlayMetricPoke& poke : metric.pokes)
                commands.push_back(MakePokeCommand(poke.tick, sequence++, poke.x, poke.y, poke.z));

            return commands;
        }

        // 範囲(セルの箱)の中だけで量を測る(世界全体の道具と同じ量。T-0559)
        uint64_t MeasureInRegion(const PlayMetric& metric, std::span<const reaction::RxCell> cells,
                                 std::span<const reaction::HcThermalCache> thermal) {
            const PlayMetricRegion& region = metric.region;
            uint64_t quantity = 0;
            for (uint32_t z = region.minCell[2]; z < region.minCell[2] + region.sizeCells[2]; ++z) {
                for (uint32_t y = region.minCell[1]; y < region.minCell[1] + region.sizeCells[1]; ++y) {
                    for (uint32_t x = region.minCell[0]; x < region.minCell[0] + region.sizeCells[0]; ++x) {
                        const uint32_t index = ProbeCellIndex(x, y, z);
                        if (index >= cells.size() || index >= thermal.size())
                            continue;

                        const uint32_t temperature = thermal[index].temperature;
                        switch (metric.quantity) {
                            case PlayMetricQuantity::MaxTemperature:
                                quantity = std::max<uint64_t>(quantity, temperature);
                                break;
                            case PlayMetricQuantity::CellsAtOrAbove:
                                quantity += temperature >= metric.temperatureMillikelvin ? 1 : 0;
                                break;
                            case PlayMetricQuantity::SpeciesAmount:
                                quantity += ProbeSpeciesAmount(cells.subspan(index, 1), metric.species);
                                break;
                        }
                    }
                }
            }

            return quantity;
        }

        PlayMetricValue FailedValue(const PlayMetric& metric, std::string message) {
            return {.key = metric.key, .label = metric.label, .message = std::move(message)};
        }

    }  // namespace

    // --- 量と判定 ---

    uint64_t MeasurePlayMetricQuantity(const PlayMetric& metric, std::span<const reaction::RxCell> cells,
                                       std::span<const reaction::HcThermalCache> thermal) {
        if (!metric.region.wholeWorld)
            return MeasureInRegion(metric, cells, thermal);

        switch (metric.quantity) {
            case PlayMetricQuantity::MaxTemperature: return ProbeMaxTemperature(thermal);
            case PlayMetricQuantity::CellsAtOrAbove: return ProbeCellsAtOrAbove(thermal, metric.temperatureMillikelvin);
            case PlayMetricQuantity::SpeciesAmount: return ProbeSpeciesAmount(cells, metric.species);
        }

        return 0;
    }

    bool PlayMetricObserver::Observe(uint64_t tick, std::span<const reaction::RxCell> cells,
                                     std::span<const reaction::HcThermalCache> thermal) {
        return ObserveQuantity(tick, MeasurePlayMetricQuantity(m_metric, cells, thermal));
    }

    bool PlayMetricObserver::ObserveQuantity(uint64_t tick, uint64_t quantity) {
        m_samples.emplace_back(tick, quantity);

        // つつきを全部当てた後だけ判定する(火をつける前の「火が無い」で止まらない。play_metric.h)
        return tick > m_metric.JudgeAfterTick() && m_metric.Stops(quantity);
    }

    PlayMetricValue PlayMetricObserver::Value(bool reached, uint64_t ticks) const {
        PlayMetricValue value{.key = m_metric.key,
                              .label = m_metric.label,
                              .measured = true,
                              .reached = reached,
                              .ticks = ticks,
                              .samples = m_samples};
        const auto found = rng::find(m_samples, ticks, &std::pair<uint64_t, uint64_t>::first);
        if (found == m_samples.end())
            return FailedValue(m_metric, std::format("止めた刻み {} の量を読み戻していない", ticks));

        value.quantity = found->second;

        return value;
    }

    WorldQuery MakePlayMetricWorldQuery(const PlayMetric& metric) {
        WorldQuery query{.species = metric.species, .temperatureMilliKelvin = metric.temperatureMillikelvin};
        switch (metric.quantity) {
            case PlayMetricQuantity::MaxTemperature: query.kind = WorldQueryKind::MaxTemperature; break;
            case PlayMetricQuantity::CellsAtOrAbove: query.kind = WorldQueryKind::VolumeAtOrAbove; break;
            case PlayMetricQuantity::SpeciesAmount: query.kind = WorldQueryKind::SpeciesAmount; break;
        }

        if (!metric.region.wholeWorld) {
            const auto mm = [](uint32_t cell) {
                return int64_t{cell} * PROBE_CELL_SIZE_MM;
            };
            const std::array<uint32_t, 3>& low = metric.region.minCell;
            const std::array<uint32_t, 3>& size = metric.region.sizeCells;
            query.box = {.wholeWorld = false,
                         .minMm = {.x = mm(low[0]), .y = mm(low[1]), .z = mm(low[2])},
                         .maxMm = {.x = mm(low[0] + size[0]), .y = mm(low[1] + size[1]), .z = mm(low[2] + size[2])}};
        }

        return query;
    }

    uint64_t PlayMetricQuantityFromAnswer(const PlayMetric& metric, uint64_t answer) {
        constexpr uint64_t CELL_VOLUME_MM3 = uint64_t{PROBE_CELL_SIZE_MM} * PROBE_CELL_SIZE_MM * PROBE_CELL_SIZE_MM;
        return metric.quantity == PlayMetricQuantity::CellsAtOrAbove ? answer / CELL_VOLUME_MM3 : answer;
    }

    WorldCopyQuery MakePlayMetricQuery(const PlayMetric& metric, std::shared_ptr<PlayMetricObserver> observer) {
        return {.maxTicks = metric.maxTicks,
                .sampleIntervalTicks = metric.sampleIntervalTicks,
                .commands = MakePokeCommands(metric),
                .questions = {MakePlayMetricWorldQuery(metric)},
                .until = [observer = std::move(observer), metric](const WorldCopySample& sample) {
                    if (sample.answers.empty())
                        return false;

                    return observer->ObserveQuantity(sample.tick,
                                                     PlayMetricQuantityFromAnswer(metric, sample.answers[0]));
                }};
    }

    // --- 仮の世界の 64³ のセルの小さな道具 ---

    uint64_t ProbeSpeciesAmount(std::span<const reaction::RxCell> cells, uint32_t species) {
        uint64_t total = 0;
        for (const reaction::RxCell& cell : cells) {
            const uint32_t count = std::min<uint32_t>(cell.speciesCount, reaction::RX_MAX_CELL_SPECIES);
            for (uint32_t index = 0; index < count; ++index) {
                if (cell.species[index] == species)
                    total += cell.amounts[index];
            }
        }

        return total;
    }

    uint32_t ProbeMaxTemperature(std::span<const reaction::HcThermalCache> thermal) {
        uint32_t highest = 0;
        for (const reaction::HcThermalCache& cache : thermal)
            highest = std::max(highest, cache.temperature);

        return highest;
    }

    uint32_t ProbeCellsAtOrAbove(std::span<const reaction::HcThermalCache> thermal, uint32_t temperatureMillikelvin) {
        return static_cast<uint32_t>(rng::count_if(thermal, [&](const reaction::HcThermalCache& cache) {
            return cache.temperature >= temperatureMillikelvin;
        }));
    }

    // --- CPU リファレンス ---

    PlayMetricValue MeasurePlayMetricReference(const BakedReactionTable& table, const PlayMetric& metric,
                                               std::vector<uint64_t>* cellHashes,
                                               const PlayMetricReferenceWatch& watch) {
        const std::vector<ProbeCommand> commands = MakePokeCommands(metric);
        ProbeReference reference(table);
        PlayMetricObserver observer(metric);
        size_t nextCommand = 0;

        for (uint64_t tick = 0;; ++tick) {
            if (tick % metric.sampleIntervalTicks == 0 &&
                observer.Observe(tick, reference.State(tick), reference.Caches(tick))) {
                return observer.Value(true, tick);
            }

            if (tick == metric.maxTicks)
                return observer.Value(false, tick);

            const size_t first = nextCommand;
            while (nextCommand < commands.size() && commands[nextCommand].targetTick == tick)
                ++nextCommand;

            std::vector<uint64_t> marksBefore;
            if (watch)
                marksBefore.assign(reference.ChangedMarks().begin(), reference.ChangedMarks().end());

            reference.Advance(tick, std::span(commands).subspan(first, nextCommand - first));
            if (watch)
                watch(tick, marksBefore, reference);

            if (cellHashes != nullptr)
                cellHashes->push_back(reference.StateHash(tick + 1));
        }
    }

    // --- GPU ---

    std::expected<PlayMetricMeasurer, std::string> PlayMetricMeasurer::Create(ID3D12Device5* device,
                                                                              D3D12_COMMAND_LIST_TYPE listType,
                                                                              const BakedReactionTable& table,
                                                                              const ProbeSimOptions& options) {
        const ProbeSimOptions shape{.physicsScene = options.physicsScene,
                                    .physicsOptions = options.physicsOptions,
                                    .physicsParameters = options.physicsParameters,
                                    .gas = options.gas,
                                    .liquid = options.liquid};
        auto source = ProbeSim::Create(device, listType, table, shape);  // 初めの世界は表の世界の組み立て
        if (!source)
            return std::unexpected(std::format("指標の元の世界を作れない: {}", source.error()));

        // 写しの初めの世界は写す元の状態で上書きするので空でよい(表の世界の組み立てを作り直さない)
        const std::vector<reaction::RxCell> blank = MakeBlankProbeWorld();
        ProbeSimOptions copyShape = shape;
        copyShape.initialWorld = blank;
        auto copy = ProbeSim::Create(device, listType, source->Table(), copyShape);
        if (!copy)
            return std::unexpected(std::format("指標の写しの世界を作れない: {}", copy.error()));

        PlayMetricMeasurer measurer;
        measurer.m_source = std::make_unique<ProbeWorld>(std::move(*source));
        const uint64_t copyBytes = copy->DefaultHeapBytes();
        measurer.m_copy = std::make_unique<WorldCopy>(
            WorldCopy::Create(std::make_unique<ProbeWorld>(std::move(*copy)), copyBytes));
        measurer.m_metrics = table.playMetrics;

        return measurer;
    }

    std::vector<ID3D12CommandList*> PlayMetricMeasurer::RecordNext(uint64_t maxTicks) {
        if (m_pending || Finished() || maxTicks == 0)
            return {};

        std::vector<ID3D12CommandList*> lists;
        if (m_stage == Stage::Initialize) {
            ID3D12CommandList* source = m_source->RecordFrame(0, {.firstTick = 0, .unitCount = 0});
            lists = m_copy->RecordInitialization();
            if (source == nullptr || lists.empty()) {
                Log(Channel::Sim, Level::Error, "遊びの指標: 元の世界か写しの初期化を記録できない");
                return {};
            }

            lists.insert(lists.begin(), source);
        } else if (m_stage == Stage::Start) {
            const PlayMetric& metric = m_metrics[m_values.size()];
            m_observer = std::make_shared<PlayMetricObserver>(metric);
            lists = m_copy->RecordStart(*m_source, 0, MakePlayMetricQuery(metric, m_observer));
            if (lists.empty()) {
                m_values.push_back(FailedValue(metric, "写しを取れない(理由はログ)"));
                m_results.push_back(m_copy->Result());
                return {};
            }

            m_stage = Stage::Run;
        } else
            lists = m_copy->RecordNext(maxTicks);

        m_pending = !lists.empty();

        return lists;
    }

    void PlayMetricMeasurer::Complete() {
        if (!m_pending)
            return;

        m_pending = false;
        if (m_stage == Stage::Initialize) {
            static_cast<void>(m_source->ReadFrame(0));
            m_copy->Complete();
            m_stage = Stage::Start;
            return;
        }

        m_copy->Complete();
        if (m_copy->Finished())
            FinishMetric();
    }

    void PlayMetricMeasurer::FinishMetric() {
        const WorldCopyResult& result = m_copy->Result();
        const PlayMetric& metric = m_metrics[m_values.size()];
        m_values.push_back(result.failed ? FailedValue(metric, "早送りに失敗した(理由はログ)")
                                         : m_observer->Value(result.reached, result.endTick - result.startTick));
        m_results.push_back(result);
        m_observer.reset();
        m_stage = Stage::Start;
    }

}  // namespace bicameral::sim
