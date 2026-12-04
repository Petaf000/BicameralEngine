// play_metric_test.cpp — 遊びの指標の形(分類 play_metrics・ベイク・判定・前の版との差・値のファイル。T-0432・ADR-0206)を CPU だけで確かめる。
// 見るもの: サンプルの世界のパッケージ(data/packages/combustion_test)の指標「密室の火が消えるまで」が読めてベイクされる /
//           分類が無い世界は空 / 形の誤り(知らない欄・量と欄の組み合わせ・at_most と at_least の両方・列でないつつき)を
//           鍵と書いたパッケージの名前付きで落とす / ベイクの誤り(知らない物質・上限が間隔の倍数でない・格子の外・上限より後のつつき)/
//           判定はつつきを全部当てた後の刻みだけ / 範囲(min_mm・size_mm。T-0559・T-1537)の読み・ベイク・その中だけの量 / 前の版との差(同じ・変わった・初めて・消えた)/ 値のファイルの往復と壊れたファイル。
// GPU と CPU リファレンスで測った値が同じことは tests/gpu_play_metric_test。失敗すると条件と行を表示して 1 を返す。
#include <array>
#include <cstdio>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "reaction_test_table.h"
#include "script/luau_sandbox.h"
#include "script/play_metrics_package.h"
#include "sim/play_metric.h"
#include "sim/play_metric_measure.h"
#include "sim/reaction_table.h"
#include "sim/world_layout.h"

namespace {

    using namespace bicameral;
    using namespace bicameral::script;
    using namespace bicameral::sim;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    bool Contains(std::string_view text, std::string_view part) {
        if (text.find(part) != std::string_view::npos)
            return true;

        std::printf("  '%.*s' に '%.*s' が無い\n", static_cast<int>(text.size()), text.data(),
                    static_cast<int>(part.size()), part.data());

        return false;
    }

    std::expected<std::vector<PlayMetricDefinition>, std::string> ReadInit(std::string init) {
        PackageSource package{.name = "world", .files = {}};
        package.files.emplace("package.luau", "return { format = 1 }");
        package.files.emplace("init.luau", std::move(init));

        auto sandbox = LuauSandbox::Create(SandboxLimits{});
        if (!sandbox)
            return std::unexpected(sandbox.error());

        (*sandbox)->Seal();
        const std::vector<PackageSource> packages{std::move(package)};
        const auto loaded = LoadPackages(**sandbox, packages, PackageLoadOptions{});
        if (!loaded)
            return std::unexpected(loaded.error());

        if (!loaded->rejected.empty())
            return std::unexpected(loaded->rejected.front().reason);

        return ReadPlayMetrics(*loaded);
    }

    // 1 つの指標の欄だけを書いた init
    std::string MetricInit(std::string_view fields) {
        return std::format("return {{ play_metrics = {{ m = {{ {} }} }} }}", fields);
    }

    void ExpectReadError(std::string_view fields, std::string_view part) {
        const auto read = ReadInit(MetricInit(fields));
        EXPECT(!read.has_value());
        if (!read)
            EXPECT(Contains(read.error(), part));
    }

    // --- サンプルの世界 ---

    void TestSamplePackage() {
        const auto table = BakeReactionTable(MakeCombustionTestTable());
        EXPECT(table.has_value());
        if (!table)
            return;

        EXPECT(table->playMetrics.size() == 1);
        if (table->playMetrics.empty())
            return;

        const PlayMetric& fire = table->playMetrics.front();
        EXPECT(fire.key == "sealed_fire_out");
        EXPECT(fire.label == "密室の火が消えるまで");
        EXPECT(fire.quantity == PlayMetricQuantity::VolumeAtOrAbove);
        EXPECT(fire.temperatureMillikelvin == 1000000);
        EXPECT(fire.stop == PlayMetricStop::AtMost && fire.threshold == 0);
        EXPECT(fire.maxTicks % fire.sampleIntervalTicks == 0);
        const std::vector<PlayMetricPoke> pokes = {{.tick = 0, .at = {.x = 14250, .y = 16250, .z = 16250}}};
        EXPECT(fire.pokes == pokes);
    }

    // --- 読む ---

    void TestRead() {
        const auto none = ReadInit("return {}");
        EXPECT(none && none->empty());

        const auto read = ReadInit(
            MetricInit("label = 'O2', max_ticks = 120, sample_interval_ticks = 10, quantity = 'species_amount', "
                       "species = 'oxygen', at_least = 5, pokes = { { tick = 3, at_mm = { 1, 2, 3 } }, { tick = 0, "
                       "at_mm = { 4, 5, -6 } } }"));
        EXPECT(read && read->size() == 1);
        if (read && read->size() == 1) {
            const PlayMetricDefinition& metric = read->front();
            EXPECT(metric.key == "m" && metric.label == "O2" && metric.species == "oxygen");
            EXPECT(metric.stop == PlayMetricStop::AtLeast && metric.threshold == 5);
            EXPECT(metric.pokes.size() == 2 && metric.pokes[0].tick == 3 && metric.pokes[1].at.z == -6);
        }

        const std::string base = "max_ticks = 120, sample_interval_ticks = 10, ";
        ExpectReadError(base + "quantity = 'max_temperature', colour = 1", "colour");
        ExpectReadError(base + "quantity = 'heat'", "知らない量 heat");
        ExpectReadError(base + "quantity = 'max_temperature', temperature_mk = 1", "volume_at_or_above のときだけ");
        ExpectReadError(base + "quantity = 'volume_at_or_above'", "temperature_mk");
        ExpectReadError(base + "quantity = 'species_amount'", "species");
        ExpectReadError(base + "quantity = 'max_temperature', at_most = 1, at_least = 2", "どちらか 1 つ");
        ExpectReadError(base + "quantity = 'max_temperature', at_most = 1.5", "at_most");
        ExpectReadError(base + "quantity = 'max_temperature', pokes = { a = { tick = 0, at_mm = { 1, 2, 3 } } }", "列");
        ExpectReadError(base + "quantity = 'max_temperature', pokes = { { tick = 0, at_mm = { 1, 2 } } }", "at_mm");
        ExpectReadError("sample_interval_ticks = 10, quantity = 'max_temperature'", "max_ticks");

        const auto named = ReadInit(
            MetricInit("max_ticks = 0, sample_interval_ticks = 1, quantity = 'max_temperature'"));
        EXPECT(!named && Contains(named.error(), "パッケージ world: play_metrics.m"));
    }

    // --- ベイク ---

    void ExpectBakeError(const BakedReactionTable& table, PlayMetricDefinition metric, std::string_view part) {
        const auto baked = BakePlayMetrics({std::move(metric)}, table);
        EXPECT(!baked.has_value());
        if (!baked)
            EXPECT(Contains(baked.error(), part));
    }

    void TestBake() {
        const auto table = BakeReactionTable(MakeCombustionTestTable());
        if (!table)
            return;

        const PlayMetricDefinition base{.key = "m", .maxTicks = 120, .sampleIntervalTicks = 10};
        PlayMetricDefinition species = base;
        species.quantity = PlayMetricQuantity::SpeciesAmount;
        species.species = "oxygen";
        const auto baked = BakePlayMetrics({species}, *table);
        EXPECT(baked && baked->front().species == table->SpeciesId("oxygen") && baked->front().label == "m");

        species.species = "phlogiston";
        ExpectBakeError(*table, species, "知らない物質 phlogiston");

        PlayMetricDefinition uneven = base;
        uneven.maxTicks = 125;
        ExpectBakeError(*table, uneven, "倍数");

        PlayMetricDefinition late = base;
        late.pokes = {{.tick = 120, .at = {.x = 1, .y = 1, .z = 1}}};
        ExpectBakeError(*table, late, "上限");

        // 鍵の順に並ぶ・つつきは刻みの順
        PlayMetricDefinition second = base;
        second.key = "a";
        second.pokes = {{.tick = 7, .at = {.x = 1, .y = 1, .z = 1}}, {.tick = 2, .at = {.x = 2, .y = 2, .z = 2}}};
        const auto ordered = BakePlayMetrics({base, second}, *table);
        EXPECT(ordered && ordered->size() == 2 && ordered->front().key == "a" && ordered->front().pokes[0].tick == 2 &&
               ordered->front().JudgeAfterTick() == 7);
    }

    // --- 範囲(世界の mm の箱の中だけの量。T-0559・T-1537)---

    void TestRegion() {
        const std::string base = "max_ticks = 120, sample_interval_ticks = 10, quantity = 'max_temperature', ";
        const auto read = ReadInit(MetricInit(base + "min_mm = { 1, 2, -3 }, size_mm = { 4, 5, 6 }"));
        EXPECT(read && read->size() == 1);
        if (read && read->size() == 1) {
            const PlayMetricRegion expected{
                .wholeWorld = false, .minMm = {.x = 1, .y = 2, .z = -3}, .maxMm = {.x = 5, .y = 7, .z = 3}};
            EXPECT(read->front().region == expected);
        }

        const auto whole = ReadInit(MetricInit(base + "at_most = 1"));
        EXPECT(whole && whole->size() == 1 && whole->front().region.wholeWorld);
        ExpectReadError(base + "min_mm = { 1, 2, 3 }", "両方");
        ExpectReadError(base + "min_mm = { 1, 2, 3 }, size_mm = { 0, 1, 1 }", "size_mm");

        // ベイク: 空の範囲は誤り
        const auto table = BakeReactionTable(MakeCombustionTestTable());
        if (!table)
            return;

        PlayMetricDefinition empty{.key = "m", .maxTicks = 120, .sampleIntervalTicks = 10};
        empty.region = {.wholeWorld = false, .minMm = {.x = 10}, .maxMm = {.x = 10, .y = 1, .z = 1}};
        ExpectBakeError(*table, empty, "空");

        // 量: 範囲の中のセルだけを数える(範囲の外の熱い・物質のあるセルは入らない)。新しい世界の問い合わせ
        // (MakePlayMetricWorldQuery → AnswerGpuWorldQueries = GpuWorld と CPU の参照が使う関数。T-1588 で仮の世界のセルの並びから載せ替えた)。
        // 箱は世界の原点から根 2 × 1 × 1(16 × 8 × 8 セル)・初めのセルは世界の組み立ての 2 セルだけ(ほかは空)
        ReactionTableDefinition definition = MakeCombustionTestTable();
        const auto region = [](const char* name, uint32_t x, uint64_t micromoles, int32_t milliKelvin) {
            return WorldCellRegionDefinition{.name = name,
                                             .wholeWorld = false,
                                             .minCell = {x, 3, 4},
                                             .sizeCells = {1, 1, 1},
                                             .contents = {{.species = "nitrogen", .micromoles = micromoles}},
                                             .temperatureMilliKelvin = milliKelvin};
        };
        definition.worldLayout = {};
        definition.worldLayout.cellRegions = {region("inside", 2, 11, 900000), region("beyond", 10, 1000, 2000000)};
        const auto placed = BakeReactionTable(definition);
        EXPECT(placed.has_value());
        if (!placed)
            return;

        const GpuWorldOptions options{.shape = {.rootsX = 2, .rootsY = 1, .rootsZ = 1, .refineBlocks = 0},
                                      .start = GpuWorldStart::Layout};
        const MultiresNest nest = MakeGpuWorldNest(*placed, options);
        const auto measure = [&](const PlayMetric& metric) {
            const std::array<WorldQuery, 1> query = {MakePlayMetricWorldQuery(metric)};
            return AnswerGpuWorldQueries(nest, *placed, options, query)[0];
        };
        // 温度はセルのエネルギーから(RxComputeThermal)。組み立てのセルを同じ関数で読んだ値と同じ
        const auto temperatureOf = [&](uint32_t x) {
            const reaction::RxCell cell = LayoutCellAt(placed->worldLayout, x, 3, 4).cell;
            return static_cast<uint64_t>(reaction::RxComputeThermal(placed->View(), cell).temperature);
        };
        const uint64_t insideMilliKelvin = temperatureOf(2);
        EXPECT(insideMilliKelvin > 800000 && insideMilliKelvin < temperatureOf(10));

        PlayMetric metric{.key = "m", .label = "m", .maxTicks = 10, .sampleIntervalTicks = 10};
        metric.region = {.wholeWorld = false, .minMm = {}, .maxMm = {.x = 4000, .y = 4000, .z = 4000}};  // セル 0〜7
        metric.quantity = PlayMetricQuantity::MaxTemperature;
        EXPECT(measure(metric) == insideMilliKelvin);
        metric.quantity = PlayMetricQuantity::VolumeAtOrAbove;
        metric.temperatureMillikelvin = 800000;
        EXPECT(measure(metric) == uint64_t{125000000});  // セル 1 個 = 0.5 m 角
        metric.quantity = PlayMetricQuantity::SpeciesAmount;
        metric.species = placed->SpeciesId("nitrogen");
        EXPECT(measure(metric) == 11);

        // 範囲なし = 世界全体
        metric.region = {};
        EXPECT(measure(metric) == 1011);
    }

    // --- 判定(つつきを全部当てた後だけ)---

    void TestObserver() {
        const PlayMetric metric{.key = "fire",
                                .label = "fire",
                                .maxTicks = 40,
                                .sampleIntervalTicks = 10,
                                .pokes = {{.tick = 10, .at = {}}},
                                .quantity = PlayMetricQuantity::VolumeAtOrAbove,
                                .temperatureMillikelvin = 600000,
                                .stop = PlayMetricStop::AtMost,
                                .threshold = 0};
        constexpr uint64_t CELL_MM3 = 125000000;
        PlayMetricObserver observer(metric);
        EXPECT(!observer.ObserveQuantity(0, 0));   // 火をつける前(0)は判定しない
        EXPECT(!observer.ObserveQuantity(10, 0));  // つつきの刻みもまだ
        EXPECT(!observer.ObserveQuantity(20, CELL_MM3));
        EXPECT(observer.ObserveQuantity(30, 0));

        const PlayMetricValue value = observer.Value(true, 30);
        EXPECT(value.measured && value.reached && value.ticks == 30 && value.quantity == 0 &&
               value.samples.size() == 4);
        const std::pair<uint64_t, uint64_t> third = {20, CELL_MM3};
        EXPECT(value.samples[2] == third);
        EXPECT(!observer.Value(false, 35).measured);  // 読み戻していない刻み
    }

    // --- CPU リファレンスとの許容誤差(T-1538・D-709)---

    void TestTolerance() {
        constexpr uint64_t CELL_MM3 = 125000000;
        const PlayMetric volume{.key = "fire",
                                .label = "fire",
                                .maxTicks = 60,
                                .sampleIntervalTicks = 10,
                                .quantity = PlayMetricQuantity::VolumeAtOrAbove,
                                .temperatureMillikelvin = 600000,
                                .stop = PlayMetricStop::AtMost,
                                .threshold = 0};
        const PlayMetricValue cpu{.key = "fire",
                                  .label = "fire",
                                  .measured = true,
                                  .reached = true,
                                  .ticks = 40,
                                  .quantity = 0,
                                  .samples = {{0, 0}, {10, 0}, {20, 20 * CELL_MM3}, {30, CELL_MM3}, {40, 0}}};
        EXPECT(!CheckPlayMetricTolerance(volume, cpu, cpu));

        // --- 量: セル 1 個(絶対)か 1 %(割合)の大きい方まで ---
        PlayMetricValue gpu = cpu;
        gpu.samples[3].second = 2 * CELL_MM3;  // セル 1 個の差
        EXPECT(!CheckPlayMetricTolerance(volume, cpu, gpu));
        gpu.samples[3].second = 3 * CELL_MM3;  // セル 2 個の差(値の 1 % より大きい)
        const auto sampleOutside = CheckPlayMetricTolerance(volume, cpu, gpu);
        EXPECT(sampleOutside && Contains(*sampleOutside, "刻み 30"));

        // --- 止めた刻み: 読み戻し 1 回分(10 刻み)まで。道のりは同じ刻みどうし(長い方の残りは比べない)---
        gpu = cpu;
        gpu.ticks = 50;
        gpu.samples.emplace_back(50, 0);
        EXPECT(!CheckPlayMetricTolerance(volume, cpu, gpu));
        gpu.ticks = 60;
        gpu.samples.emplace_back(60, 0);
        EXPECT(CheckPlayMetricTolerance(volume, cpu, gpu).has_value());

        // --- 着いたが違えば外・読み戻しの刻みがずれたら外 ---
        gpu = cpu;
        gpu.reached = false;
        EXPECT(CheckPlayMetricTolerance(volume, cpu, gpu).has_value());
        gpu = cpu;
        gpu.samples[1].first = 11;
        EXPECT(CheckPlayMetricTolerance(volume, cpu, gpu).has_value());

        // --- 最高温度は 1 K か 1 % ---
        PlayMetric peak = volume;
        peak.quantity = PlayMetricQuantity::MaxTemperature;
        const PlayMetricValue hot{.key = "fire", .label = "fire", .measured = true, .ticks = 60, .quantity = 300000};
        PlayMetricValue warmer = hot;
        warmer.quantity = 303000;  // 1 % = 3000 mK
        EXPECT(!CheckPlayMetricTolerance(peak, hot, warmer));
        warmer.quantity = 304000;  // 4000 mK > 大きい方の 1 %(3040 mK)
        EXPECT(CheckPlayMetricTolerance(peak, hot, warmer).has_value());
    }

    // --- 前の版との差・値のファイル ---

    PlayMetricValue Value(std::string key, bool reached, uint64_t ticks, uint64_t quantity) {
        return {.key = key, .label = key, .measured = true, .reached = reached, .ticks = ticks, .quantity = quantity};
    }

    void TestCompare() {
        const std::vector<PlayMetricValue> previous = {Value("same", true, 600, 0), Value("faster", true, 900, 0),
                                                       Value("gone", false, 60, 3)};
        const std::vector<PlayMetricValue> current = {Value("same", true, 600, 0), Value("faster", true, 540, 0),
                                                      Value("new", true, 60, 0)};
        const std::vector<PlayMetricDiff> diffs = ComparePlayMetrics(current, previous);
        EXPECT(diffs.size() == 4);
        if (diffs.size() != 4)
            return;

        EXPECT(diffs[0].key == "same" && !diffs[0].changed && diffs[0].deltaTicks == 0);
        EXPECT(diffs[1].key == "faster" && diffs[1].changed && diffs[1].deltaTicks == -360);
        EXPECT(diffs[2].key == "new" && diffs[2].changed && !diffs[2].previous);
        EXPECT(diffs[3].key == "gone" && diffs[3].changed && !diffs[3].current);

        const std::string report = FormatPlayMetricReport(diffs, 60);
        EXPECT(Contains(report, "4 個") && Contains(report, "前の版と同じ") && Contains(report, "刻み -360") &&
               Contains(report, "前の版なし") && Contains(report, "今の表に無い"));
        EXPECT(FormatTicksAsSeconds(750, 60) == "12.50 秒" && FormatTicksAsSeconds(61, 60) == "1.01 秒");

        // 往復(道のりと表示の名前は残さない。名前は鍵)
        std::vector<PlayMetricValue> withSpace = current;
        withSpace.push_back(Value("key with space", false, 36000, 12));
        const auto parsed = ParsePlayMetricValues(SerializePlayMetricValues(withSpace));
        EXPECT(parsed && *parsed == withSpace);
        const auto crlf = ParsePlayMetricValues("bicameral-play-metrics 1\r\n1 1 600 0 same\r\n");
        EXPECT(crlf && crlf->size() == 1 && crlf->front() == Value("same", true, 600, 0));

        EXPECT(!ParsePlayMetricValues(""));
        EXPECT(!ParsePlayMetricValues("other 1\n"));
        const auto broken = ParsePlayMetricValues("bicameral-play-metrics 1\n1 1 six 0 same\n");
        EXPECT(!broken && Contains(broken.error(), "2 行目"));
    }

}  // namespace

int main() {
    TestSamplePackage();
    TestRead();
    TestBake();
    TestRegion();
    TestObserver();
    TestTolerance();
    TestCompare();
    if (failureCount != 0) {
        std::printf("play_metric_test: %d 件失敗\n", failureCount);
        return 1;
    }

    std::printf("play_metric_test: 通過\n");
    return 0;
}
