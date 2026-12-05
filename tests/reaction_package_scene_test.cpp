// reaction_package_scene_test.cpp — ランタイムが読む反応表(データのフォルダのパッケージ。T-0157)で、今の場面がビット単位で
// 前と同じ結果になるかを、新しい世界の CPU の参照(StepGpuWorldReference。tests/new_world_reference.h)で確かめる
// (T-1588・R-13a-4 で仮の世界の ProbeReference から載せ替えた。表の読み方の試験なので世界の作りに依らない)。
//
// 見るもの: exe の横の data/packages(ビルドがリポジトリの data/packages を写したもの)を、ランタイムと同じ入り口
//           (script::LoadReactionTable)で読んだ表と、テストが使う試験の表(MakeCombustionTestTable。リポジトリの
//           data/packages を読む。T-0169)で、
//   - 新しい世界の箱(窓の --new-world と同じ 32³・表の世界の組み立ての空気の中の木箱。frame_loop の --auto-ignite と同じ壁に
//     火をつける)を進め、刻みごとの状態の要約(区画ごとのハッシュ = GpuWorld の刻みの要約と同じ関数)・エネルギーの合計が同じ
//   - 最後の状態の区画のハッシュが全部同じ(前の版の「全部のセルのバイト・熱のキャッシュ・抽出」の代わり。新しい世界の熱の
//     キャッシュと見る体積は状態から作るので、状態が同じなら同じ)
//   - 反応が起きている(火をつけた壁が熱分解して炭と水蒸気ができた。燃える場面を比べている)
// 失敗すると失敗した条件を表示して 1 を返す(ctest が落ちる)。CPU だけ(GPU を使わない)。
// `--distribution [刻み] [間引き]` は比べずに、同じ場面の成分の数と進む規則の数の分布を表示する(T-0163 の研究)。これは仮の世界の
// 刻みの中身(ブロックの印・待ちの種)を読むので仮の世界のまま(ctest では流さない。仮の世界を消す R-13b-2 で消すか移す)。
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/aliases.h"
#include "new_world_reference.h"
#include "reaction_test_table.h"
#include "script/reaction_table_loader.h"
#include "sim/probe_sim.h"

using namespace bicameral;
using namespace bicameral::sim;  // probe_sim.hlsli の定数(PROBE_*)

namespace {

    constexpr uint64_t TOTAL_TICKS = 60;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    // frame_loop の --auto-ignite と同じ木箱の壁(世界のセル (28, 32, 32) = AUTO_IGNITE_POINT)に火をつけ、少し後にもう一度つつく
    // (燃え広がる場面)。世界の長さのコマンド(新しい世界の箱のセルへは刻みの参照が直す)
    std::vector<Command> MakeCommands() {
        return {MakeWorldPokeCommand(0, 0, WorldCellCenter(28, 32, 32)),
                MakeWorldPokeCommand(0, 1, WorldCellCenter(28, 33, 32)),
                MakeWorldPokeCommand(7, 2, WorldCellCenter(28, 32, 32)),
                MakeWorldPokeCommand(19, 3, WorldCellCenter(28, 31, 32))};
    }

    // 同じ場面の仮の世界のセルのコマンド(--distribution だけが使う)
    std::vector<ProbeCommand> MakeProbeCommands() {
        return {MakePokeCommand(0, 0, 28, 32, PROBE_VIEW_Z), MakePokeCommand(0, 1, 28, 33, PROBE_VIEW_Z),
                MakePokeCommand(7, 2, 28, 32, PROBE_VIEW_Z), MakePokeCommand(19, 3, 28, 31, PROBE_VIEW_Z)};
    }

    bool SameSummary(const std::expected<GpuWorldNestSummary, std::string>& left,
                     const std::expected<GpuWorldNestSummary, std::string>& right) {
        return left.has_value() && right.has_value() && left->regionNames == right->regionNames &&
               left->regionHashes == right->regionHashes && left->stateHash == right->stateHash &&
               left->energy == right->energy && left->liquidAmount == right->liquidAmount &&
               left->pushedAmount == right->pushedAmount && left->bodyEnergy == right->bodyEnergy &&
               left->realBlocks == right->realBlocks;
    }

    // --- 同じ場面を 2 つの表で進めて比べる ---

    void TestSameScene(const BakedReactionTable& package, const BakedReactionTable& testTable) {
        const std::vector<Command> commands = MakeCommands();
        NewWorldReference fromPackage(package);
        NewWorldReference fromTestTable(testTable);

        const auto initial = fromPackage.Summary();
        EXPECT(initial.has_value());
        if (!initial) {
            std::printf("  要約を作れない: %s\n", initial.error().c_str());
            return;
        }

        size_t firstDifferentTick = SIZE_MAX;
        for (uint64_t tick = 0; tick <= TOTAL_TICKS; ++tick) {
            if (tick > 0) {
                fromPackage.Advance(tick - 1, commands);
                fromTestTable.Advance(tick - 1, commands);
            }

            if (!SameSummary(fromPackage.Summary(), fromTestTable.Summary()) && firstDifferentTick == SIZE_MAX)
                firstDifferentTick = tick;
        }

        if (firstDifferentTick != SIZE_MAX)
            std::printf("  刻み %zu で初めて食い違った\n", firstDifferentTick);

        EXPECT(firstDifferentTick == SIZE_MAX);

        // --- 燃える場面を比べている(何も起きない世界どうしで一致しても意味がない)---
        const auto last = fromPackage.Summary();
        EXPECT(last.has_value() && last->stateHash != initial->stateHash);
        const uint64_t carbon = fromPackage.SpeciesAmount(package.SpeciesId("carbon"));
        const uint64_t waterVapor = fromPackage.SpeciesAmount(package.SpeciesId("water_vapor"));
        EXPECT(carbon > 0);
        EXPECT(waterVapor > 0);

        std::printf(
            "刻み %llu まで: 状態のハッシュ %016llx(ランタイムの表とテストの試験の表で毎刻み同じ)・炭 %llu µmol・"
            "水蒸気 %llu µmol\n",
            static_cast<unsigned long long>(TOTAL_TICKS), static_cast<unsigned long long>(last ? last->stateHash : 0),
            static_cast<unsigned long long>(carbon), static_cast<unsigned long long>(waterVapor));
    }

    // --- 成分の数と候補の数の分布(T-0163 の研究。`--distribution [刻み] [間引き]` の時だけ。ctest では流さない)---
    // 同じ燃える場面を進め、間引いた刻みごとに全部のセルの成分の数と、反応の規則を持つセルの「進む規則の数」(RxWaitCandidates::offered)
    // を数える。進む規則の数は刻みの初めのセル(伝導の前)と、ブロックの tc で評価した近似(伝導の分だけ温度がずれる)

    struct Distribution {
        std::array<uint64_t, reaction::RX_MAX_CELL_SPECIES + 1> species{};          // 全部のセル
        std::array<uint64_t, reaction::RX_MAX_CELL_SPECIES + 1> reactingSpecies{};  // 進む規則があるセル
        std::vector<uint64_t> offered;  // 進む規則があるセルの、進む規則の数(添字 = 数)
        uint64_t ruleCells = 0;         // 反応の規則を持つセル
        uint64_t sampledTicks = 0;
    };

    void SampleTick(const BakedReactionTable& table, const ProbeReference& reference, uint64_t tick,
                    Distribution& result) {
        const ReactionTableView view = table.View();
        const std::span<const reaction::RxCell> cells = reference.State(tick);
        const std::span<const uint64_t> marks = reference.ChangedMarks();
        const uint64_t mark = ProbeChangeMark(tick);
        result.sampledTicks += 1;
        for (uint32_t index = 0; index < PROBE_CELL_COUNT; ++index) {
            const reaction::RxCell& cell = cells[index];
            result.species[cell.speciesCount] += 1;
            if (!ProbeHasRules(view, cell))
                continue;

            // --- 進む規則の数(RxStepCellWait と同じ種と温度の表の引き方)---
            result.ruleCells += 1;
            const uint64_t changedMark = marks[ProbeBlockOfCell(
                index % PROBE_GRID_SIZE, (index / PROBE_GRID_SIZE) % PROBE_GRID_SIZE, index / PROBE_SLICE_CELL_COUNT)];
            const reaction::RxThermal thermal = reaction::RxComputeThermal(view, cell);
            const uint32_t kelvin = static_cast<uint32_t>(thermal.temperature) /
                                    static_cast<uint32_t>(fx::MILLIKELVIN_PER_KELVIN);
            const uint32_t tableKelvin = std::min(kelvin, reaction::RX_RATE_TABLE_KELVINS - 1);
            const reaction::RxWaitCandidates collected = reaction::RxCollectCandidatesWait(
                view, cell, tableKelvin, reaction::RxWaitSeed(ProbeWorldSeed(), changedMark, index), mark - changedMark,
                reaction::RxSelectSeed(ProbeWorldSeed(), mark, index));
            if (collected.offered == 0)
                continue;

            result.reactingSpecies[cell.speciesCount] += 1;
            if (result.offered.size() <= collected.offered)
                result.offered.resize(collected.offered + 1, 0);

            result.offered[collected.offered] += 1;
        }
    }

    void PrintHistogram(const char* title, std::span<const uint64_t> histogram) {
        uint64_t total = 0;
        for (const uint64_t count : histogram)
            total += count;

        std::printf("%s(合計 %llu)\n", title, static_cast<unsigned long long>(total));
        for (size_t value = 0; value < histogram.size(); ++value) {
            if (histogram[value] == 0)
                continue;

            std::printf("  %2zu: %12llu (%.4f%%)\n", value, static_cast<unsigned long long>(histogram[value]),
                        total == 0 ? 0.0 : 100.0 * static_cast<double>(histogram[value]) / static_cast<double>(total));
        }
    }

    int MeasureDistribution(const BakedReactionTable& table, uint64_t ticks, uint64_t every) {
        const std::vector<ProbeCommand> commands = MakeProbeCommands();
        ProbeReference reference(table);
        Distribution result;
        for (uint64_t tick = 0; tick < ticks; ++tick) {
            if (tick % every == 0)
                SampleTick(table, reference, tick, result);

            reference.Advance(tick, commands);
        }

        std::printf(
            "成分と候補の分布: 燃える木箱 %llu 刻み(%llu 刻みごとに %llu 回)・セル %u・表の物質 %zu・規則 %zu\n",
            static_cast<unsigned long long>(ticks), static_cast<unsigned long long>(every),
            static_cast<unsigned long long>(result.sampledTicks), PROBE_CELL_COUNT, table.speciesNames.size(),
            table.rules.size());
        PrintHistogram("全部のセルの成分の数", result.species);
        PrintHistogram("進む規則があるセルの成分の数", result.reactingSpecies);
        PrintHistogram("進む規則があるセルの、進む規則の数", result.offered);
        std::printf("反応の規則を持つセル(延べ)%llu\n", static_cast<unsigned long long>(result.ruleCells));

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<size_t>(argc));
    // ランタイム(frame_loop)と同じ入り口・同じ既定のフォルダ
    const auto loaded = script::LoadReactionTable({});
    const auto testTable = BakeReactionTable(MakeCombustionTestTable());
    if (!loaded || !testTable) {
        std::printf("FAILED: 表を作れない: %s / %s\n", loaded ? "" : loaded.error().c_str(),
                    testTable ? "" : testTable.error().c_str());

        return 1;
    }

    std::printf("パッケージのフォルダ: %s\n",
                reinterpret_cast<const char*>(loaded->packageRoot.generic_u8string().c_str()));
    EXPECT(loaded->rejected.empty());
    if (args.size() >= 2 && std::string_view(args[1]) == "--distribution") {
        const uint64_t ticks = args.size() >= 3 ? std::strtoull(args[2], nullptr, 10) : 600;
        const uint64_t every = args.size() >= 4 ? std::strtoull(args[3], nullptr, 10) : 10;

        return MeasureDistribution(loaded->table, ticks, every == 0 ? 1 : every);
    }

    TestSameScene(loaded->table, *testTable);

    if (failureCount != 0) {
        std::printf("%d 件失敗\n", failureCount);

        return 1;
    }

    std::printf("すべて通過\n");

    return 0;
}
