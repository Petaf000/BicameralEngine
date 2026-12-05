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

        // つつきは世界の長さのコマンド(世界の作りが自分のセルへ直す。T-1537)
        std::vector<Command> MakePokeCommands(const PlayMetric& metric) {
            std::vector<Command> commands;
            uint32_t sequence = 0;
            for (const PlayMetricPoke& poke : metric.pokes)
                commands.push_back(MakeWorldPokeCommand(poke.tick, sequence++, poke.at));

            return commands;
        }

        PlayMetricValue FailedValue(const PlayMetric& metric, std::string message) {
            return {.key = metric.key, .label = metric.label, .message = std::move(message)};
        }

    }  // namespace

    // --- 量と判定 ---

    uint64_t MeasurePlayMetricQuantity(const PlayMetric& metric, std::span<const reaction::RxCell> cells,
                                       std::span<const reaction::HcThermalCache> thermal) {
        const std::array<WorldQuery, 1> query = {MakePlayMetricWorldQuery(metric)};
        return AnswerProbeQueries(query, cells, thermal)[0];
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
        WorldQuery query{
            .box = metric.region, .species = metric.species, .temperatureMilliKelvin = metric.temperatureMillikelvin};
        switch (metric.quantity) {
            case PlayMetricQuantity::MaxTemperature: query.kind = WorldQueryKind::MaxTemperature; break;
            case PlayMetricQuantity::VolumeAtOrAbove: query.kind = WorldQueryKind::VolumeAtOrAbove; break;
            case PlayMetricQuantity::SpeciesAmount: query.kind = WorldQueryKind::SpeciesAmount; break;
        }

        return query;
    }

    WorldCopyQuery MakePlayMetricQuery(const PlayMetric& metric, std::shared_ptr<PlayMetricObserver> observer) {
        return {.maxTicks = metric.maxTicks,
                .sampleIntervalTicks = metric.sampleIntervalTicks,
                .commands = MakePokeCommands(metric),
                .questions = {MakePlayMetricWorldQuery(metric)},
                .until = [observer = std::move(observer)](const WorldCopySample& sample) {
                    if (sample.answers.empty())
                        return false;

                    return observer->ObserveQuantity(sample.tick, sample.answers[0]);
                }};
    }

    // --- CPU リファレンス ---

    PlayMetricValue MeasurePlayMetricReference(const BakedReactionTable& table, const PlayMetric& metric,
                                               std::vector<uint64_t>* cellHashes) {
        // 仮の世界の古い型へ(窓の世界と同じ直し方。sim/probe_world の ToProbeCommand)
        std::vector<ProbeCommand> commands;
        static_cast<void>(ToProbeCommands(MakePokeCommands(metric), commands));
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

            reference.Advance(tick, std::span(commands).subspan(first, nextCommand - first));
            if (cellHashes != nullptr)
                cellHashes->push_back(reference.StateHash(tick + 1));
        }
    }

    // --- 新しい世界の CPU リファレンス(T-1538)---

    PlayMetricValue MeasurePlayMetricNewWorldReference(const BakedReactionTable& table, const PlayMetric& metric,
                                                       GpuWorldOptions options, std::vector<uint64_t>* stateHashes,
                                                       const NewWorldReferenceWatch& watch) {
        options.start = GpuWorldStart::Layout;  // CreateNewWorld と同じ(場面は表の世界の組み立て)
        MultiresNest nest = MakeGpuWorldNest(table, options);
        const std::vector<Command> commands = MakePokeCommands(metric);  // 世界の長さのまま(刻みの参照が箱のセルへ直す)
        const std::array<WorldQuery, 1> query = {MakePlayMetricWorldQuery(metric)};
        PlayMetricObserver observer(metric);
        size_t nextCommand = 0;

        for (uint64_t tick = 0;; ++tick) {
            if (tick % metric.sampleIntervalTicks == 0 &&
                observer.ObserveQuantity(tick, AnswerGpuWorldQueries(nest, table, options, query)[0])) {
                return observer.Value(true, tick);
            }

            if (tick == metric.maxTicks)
                return observer.Value(false, tick);

            const size_t first = nextCommand;
            while (nextCommand < commands.size() && commands[nextCommand].targetTick == tick)
                ++nextCommand;

            const std::span<const Command> now = std::span(commands).subspan(first, nextCommand - first);
            if (watch) {
                // 見張り: コマンドの後・刻む前の木を写してから刻む(StepGpuWorldReference と同じ 2 つの半分)
                ApplyGpuWorldReferenceCommands(nest, table, now, options);
                const MultiresNest before = nest;
                StepGpuWorldReferenceNest(nest, table, tick, options);
                watch(tick, before, nest);
            } else {
                StepGpuWorldReference(nest, table, tick, now, options);
            }

            if (stateHashes == nullptr)
                continue;

            const auto summary = SummarizeGpuWorldNest(nest, table);
            stateHashes->push_back(summary ? summary->stateHash : 0);
        }
    }

    // --- 許容誤差(D-709。T-1538)---

    std::optional<std::string> CheckPlayMetricTolerance(const PlayMetric& metric, const PlayMetricValue& reference,
                                                        const PlayMetricValue& measured,
                                                        const PlayMetricTolerance& tolerance) {
        if (reference.measured != measured.measured || reference.reached != measured.reached) {
            return std::format("測れた・着いたが違う(CPU {}・{} / GPU {}・{})", reference.measured, reference.reached,
                               measured.measured, measured.reached);
        }

        // --- 量: 種類ごとの絶対の値か、大きい方の値の割合の大きい方まで ---
        uint64_t absolute = tolerance.speciesMicromoles;
        if (metric.quantity == PlayMetricQuantity::MaxTemperature)
            absolute = tolerance.temperatureMilliKelvin;
        else if (metric.quantity == PlayMetricQuantity::VolumeAtOrAbove)
            absolute = tolerance.volumeCubicMillimeters;

        const uint64_t divisor = std::max<uint64_t>(1, tolerance.relativeDivisor);
        const auto within = [&](uint64_t a, uint64_t b) {
            const uint64_t difference = a > b ? a - b : b - a;
            return difference <= std::max(absolute, std::max(a, b) / divisor);
        };

        // --- 止めた刻み・止めた刻みの量 ---
        const uint64_t tickDifference = reference.ticks > measured.ticks ? reference.ticks - measured.ticks
                                                                         : measured.ticks - reference.ticks;
        const uint64_t tickLimit = metric.sampleIntervalTicks * tolerance.tickSamples;
        if (tickDifference > tickLimit)
            return std::format("止めた刻みが違う(CPU {} / GPU {}・許容 {})", reference.ticks, measured.ticks,
                               tickLimit);

        if (!within(reference.quantity, measured.quantity))
            return std::format("止めた刻みの量が違う(CPU {} / GPU {})", reference.quantity, measured.quantity);

        // --- 量の道のり: 同じ刻みの読み戻しどうし ---
        const size_t common = std::min(reference.samples.size(), measured.samples.size());
        for (size_t index = 0; index < common; ++index) {
            const auto& [cpuTick, cpuQuantity] = reference.samples[index];
            const auto& [gpuTick, gpuQuantity] = measured.samples[index];
            if (cpuTick != gpuTick)
                return std::format("読み戻し {} の刻みが違う(CPU {} / GPU {})", index, cpuTick, gpuTick);

            if (!within(cpuQuantity, gpuQuantity))
                return std::format("刻み {} の量が違う(CPU {} / GPU {})", cpuTick, cpuQuantity, gpuQuantity);
        }

        return std::nullopt;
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

        const uint64_t sourceBytes = source->DefaultHeapBytes();
        const uint64_t copyBytes = copy->DefaultHeapBytes();
        return Make(std::make_unique<ProbeWorld>(std::move(*source)), sourceBytes,
                    std::make_unique<ProbeWorld>(std::move(*copy)), copyBytes, table);
    }

    std::expected<PlayMetricMeasurer, std::string> PlayMetricMeasurer::CreateNewWorld(ID3D12Device5* device,
                                                                                      const BakedReactionTable& table,
                                                                                      GpuWorldOptions options) {
        options.start = GpuWorldStart::Layout;  // 場面は表の世界の組み立て(写しも同じ形で作り、写す元で上書きされる)
        auto source = GpuWorld::Create(device, table, options);
        if (!source)
            return std::unexpected(std::format("指標の元の世界を作れない: {}", source.error()));

        auto copy = GpuWorld::Create(device, table, options);
        if (!copy)
            return std::unexpected(std::format("指標の写しの世界を作れない: {}", copy.error()));

        return Make(std::move(*source), 0, std::move(*copy), 0, table);  // 新しい世界の VRAM は口が数えない(0)
    }

    PlayMetricMeasurer PlayMetricMeasurer::Make(std::unique_ptr<World> source, uint64_t sourceBytes,
                                                std::unique_ptr<World> copy, uint64_t copyBytes,
                                                const BakedReactionTable& table) {
        PlayMetricMeasurer measurer;
        measurer.m_source = std::move(source);
        measurer.m_sourceBytes = sourceBytes;
        measurer.m_copy = std::make_unique<WorldCopy>(WorldCopy::Create(std::move(copy), copyBytes));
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
