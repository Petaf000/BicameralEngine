// wide_water_boundary_test.cpp — 輪の境目の測り場(広い水の試作 W-1・T-1398。設計 docs/design/25-reset/wide-water.md §7.1・§8)。
//
// 細長い水路(縦の断面。幅はブロック 1 つ = 8 セル)の上流の壁に、水の盛り上がり(上げた余弦・波長 λ・高さ a)を置いて離すと、
// 下流へ高さ a/2 の波が 1 つ進む(壁は鏡なので、壁を中心にした山が左右に分かれた右の半分)。境目(W-1 では一様な格子の中の「仮の境目」の位置)の
// 手前と奥に水位計 A・B を置き、各刻みに柱の水位 η と縦に足した流量 q を読んで、右へ進む波と左へ進む波に分ける
// (浅水の特性: η_右 = (η + q/c)/2・η_左 = (η − q/c)/2・c = √(g h))。
//   η_左の床 = max |η_左(A)| ÷ max η_右(A)(入った波の高さ)/ 通った波 = max η_右(B) ÷ max η_右(A)/ 量のずれ = Σ 水 − 初め(µmol。厳密に 0)。
// 特性で分ける方法は、数値の分散で遅れた短い波(c より遅い)を「左へ進む波」と読み違える(一様な格子でも数 % 出る。これが床)。
// そこで跳ね返りの本命は「差の方法」: 同じ山を一様な格子(基準)と境目ありの格子で流し、A の水位の差 max |η_A − η_A 基準| ÷ 入った波。
// A は境目の手前なので、境目から返ってくるもの以外は基準と同じ(一様どうしならビット単位で 0。短い確かめで確かめる)。
// W-2 は ChannelLayout に境目の作り方を足し、水位計の読み(SampleGauge)を「その位置の葉のセル」に替えて、ReflectionByDifference に
// 基準(この表の行)と境目ありの結果を渡すだけで同じ表が出る。
//
// 使い方: 引数なし = 短い確かめ(ctest。量のずれ 0・Σ 保存量 − 帳簿が変わらない・波が届く)/ --full = 基準の表(release で数分)/
//   --case <根のレベル> <波長 m> <摩擦の段> = 1 つだけ / --series = 水位計の時系列も出す(15 刻みごと)。
// 液体は多重解像度の 1 段の CPU(sim/multires_liquid。芯は common/liquid_flow.hlsli)。測る側だけ浮動小数点を使う(試験なので float_check の外)。
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

#include "reaction_test_table.h"
#include "sim/cell_view.h"
#include "sim/multires_fields.h"
#include "sim/multires_liquid.h"
#include "sim/multires_nest.h"
#include "sim/multires_state.h"
#include "standard_world_physics.h"

using namespace bicameral;
using namespace bicameral::sim;

namespace {

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("  失敗(%d 行): %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    constexpr uint64_t NITROGEN = 4000000;  // µmol(multires_liquid_test と同じ空気)
    constexpr uint64_t OXYGEN = 1000000;
    constexpr int32_t TEMPERATURE = 300000;
    constexpr double TICK_SECONDS = 1.0 / 60.0;

    BakedReactionTable MakeTable() {
        ReactionTableDefinition definition = MakeCombustionTestTable();
        definition.environment = StandardWorldPhysics();
        definition.species.push_back({.name = "liquid_water",
                                      .composition = {{.element = "H", .count = 2}, {.element = "O", .count = 1}},
                                      .formationEnthalpy = -285830,
                                      .heatCapacity = 75300,
                                      .thermalConductivity = 600,
                                      .phase = SpeciesPhase::Liquid,
                                      .density = 1000});

        auto baked = BakeReactionTable(definition);
        if (!baked) {
            std::printf("表を作れない: %s\n", baked.error().c_str());
            std::exit(1);
        }

        return std::move(*baked);
    }

    // --- 水路の形(W-2 はここに境目の作り方を足す)---

    struct ChannelLayout {
        int32_t rootLevel = 0;            // 根のレベル(0 = 0.5 m・−1 = 1 m)
        double lengthMeters = 96;         // 水路の長さ(下流の端は閉じた壁)
        double heightMeters = 4;          // 世界の高さ(ブロック 1 つ以上)
        double restDepthMeters = 2;       // 静かな水の深さ
        double boundaryMeters = 64;       // 境目の位置(W-1 は印だけ)
        double gaugeOffsetMeters = 8;     // 水位計 A = 境目 − これ・B = 境目 + これ
        double wavelengthMeters = 8;      // 波長 λ(山の幅)
        double humpMeters = 0.2;          // 山の高さ a(入る波は a/2)
        uint32_t frictionShift = 14;      // 液体の摩擦の段(既定の 7 は波を約 2 秒で 1/e にするので、境目の測りは弱くする)
    };

    struct Channel {
        ChannelLayout layout;
        double edgeMeters = 0;
        std::array<uint32_t, 3> cells{};  // 根のレベルのセル(沿う・上・横)
        uint64_t fullWater = 0;           // 1 セルを満たす水(µmol。どのレベルも同じ数)
        double fullMilligrams = 0;        // 同じ水の質量(mg。面の運動量の単位)
        MultiresNest nest;
        MultiresLiquid liquid;
        uint32_t water = 0;
    };

    // 沿う・上・横 → 多重解像度の世界の座標(上は WE_UP_AXIS)
    std::array<int64_t, 3> Place(int64_t along, int64_t up, int64_t across) {
        std::array<int64_t, 3> place = {};
        place[multires::WeAxisUpLast(0)] = along;
        place[multires::WeAxisUpLast(1)] = across;
        place[multires::WE_UP_AXIS] = up;

        return place;
    }

    // 沿う位置 along(セルの中心 m)の水の深さ(上げた余弦の山を壁に置いた初めの形)
    double InitialDepthMeters(const ChannelLayout& layout, double along) {
        const double half = layout.wavelengthMeters / 2;
        if (along >= half)
            return layout.restDepthMeters;

        return layout.restDepthMeters + (layout.humpMeters * 0.5 * (1 + std::cos(std::numbers::pi * along / half)));
    }

    reaction::RxCell MakeChannelCell(const BakedReactionTable& table, uint32_t water, uint64_t waterAmount) {
        std::vector<SpeciesAmount> amounts = {{.species = table.SpeciesId("nitrogen"), .amount = NITROGEN},
                                              {.species = table.SpeciesId("oxygen"), .amount = OXYGEN}};
        if (waterAmount != 0)
            amounts.push_back({.species = water, .amount = waterAmount});

        std::ranges::sort(amounts, {}, &SpeciesAmount::species);

        return MakeReactionCell(table, amounts, TEMPERATURE);
    }

    // 根のブロックを並べる(柱ごとに初めの深さまで下から満たす。いちばん上の水のセルは端数)
    void PlaceChannelBlocks(const BakedReactionTable& table, Channel& channel) {
        const ChannelLayout& layout = channel.layout;
        for (uint32_t upBlock = 0; upBlock < channel.cells[1]; upBlock += 8) {
            for (uint32_t alongBlock = 0; alongBlock < channel.cells[0]; alongBlock += 8) {
                const std::array<int64_t, 3> origin = Place(alongBlock, upBlock, 0);
                std::vector<reaction::RxCell> cells(multires::MR_BLOCK_CELLS);
                for (uint32_t index = 0; index < cells.size(); ++index) {
                    const std::array<int64_t, 3> place = {origin[0] + multires::MrCellX(index),
                                                          origin[1] + multires::MrCellY(index),
                                                          origin[2] + multires::MrCellZ(index)};
                    const double along = ((double)place[multires::WeAxisUpLast(0)] + 0.5) * channel.edgeMeters;
                    const double up = (double)place[multires::WE_UP_AXIS];
                    const double depthCells = InitialDepthMeters(layout, along) / channel.edgeMeters;
                    const double fill = std::clamp(depthCells - up, 0.0, 1.0);
                    cells[index] = MakeChannelCell(table, channel.water, (uint64_t)(fill * (double)channel.fullWater));
                }

                PlaceRootBlock(channel.nest, origin[0], origin[1], origin[2], cells);
            }
        }
    }

    std::unique_ptr<Channel> MakeChannel(const BakedReactionTable& table, const ChannelLayout& layout) {
        auto channel = std::make_unique<Channel>();
        channel->layout = layout;
        channel->water = table.SpeciesId("liquid_water");
        channel->edgeMeters = (double)LiquidCellEdgeMillimeters(layout.rootLevel) / 1000;
        const auto cellsOf = [&](double meters) { return ((uint32_t)std::lround(meters / channel->edgeMeters) + 7) & ~7u; };
        channel->cells = {cellsOf(layout.lengthMeters), cellsOf(layout.heightMeters), 8};

        const std::vector<multires::CvSpeciesPhase> phases = MakeSpeciesPhases(table);
        const multires::CvSpeciesPhase waterPhase = phases[channel->water];
        channel->fullWater = multires::CV_CELL_VOLUME_LEVEL_UNITS / waterPhase.molarVolume;
        channel->fullMilligrams = (double)channel->fullWater * waterPhase.molarMass / 1e6;  // µmol × mg/mol ÷ 1e6(LiquidMassMilligrams と同じ)

        const uint32_t blocks = (channel->cells[0] / 8) * (channel->cells[1] / 8);
        uint32_t indexEntries = 1;
        while (indexEntries < 2 * blocks)
            indexEntries *= 2;

        channel->nest = MakeMultiresNest({.worldBlocks = blocks,
                                          .observerBlocks = 0,
                                          .fractions = 1,
                                          .pages = blocks,
                                          .indexEntries = indexEntries,
                                          .ledgerColumns = 1 + (uint32_t)table.species.size(),
                                          .rootLevel = layout.rootLevel});
        auto liquid = MultiresLiquid::Create(channel->nest, table, {.frictionShift = layout.frictionShift});
        if (!liquid) {
            std::printf("液体を作れない: %s\n", liquid.error().c_str());
            std::exit(1);
        }

        channel->liquid = *liquid;
        PlaceChannelBlocks(table, *channel);

        return channel;
    }

    // --- 水位計(W-2 は「その位置の葉のセル」を読むように替える)---

    struct GaugeReading {
        double etaMeters = 0;      // 静かな面からの水位(横の 8 列の平均)
        double flowSquare = 0;     // 縦に足した流量 q(m²/s。柱の − 側と + 側の面の平均)
    };

    // 世界の座標のブロックの中の番号
    uint32_t CellIndexOf(const std::array<int64_t, 3>& place) {
        return multires::MrCellIndex((uint32_t)(place[0] & 7), (uint32_t)(place[1] & 7), (uint32_t)(place[2] & 7));
    }

    // 柱 (along, up, across) のセル
    reaction::RxCell LoadChannelCell(const Channel& channel, int64_t along, int64_t up, int64_t across) {
        const std::array<int64_t, 3> place = Place(along, up, across);
        const uint32_t slot = LookupBlock(channel.nest, channel.layout.rootLevel, place[0] & ~7ll, place[1] & ~7ll,
                                          place[2] & ~7ll);

        return LoadNestCell(channel.nest, slot, CellIndexOf(place));
    }

    // 柱の + 沿う側の面の運動量(縦に足す。面の運動量の欄 = 質量の単位。liquid_flow.hlsli の単位)
    int64_t FaceMomentumColumn(const Channel& channel, int64_t along, int64_t across) {
        if (along < 0 || along >= (int64_t)channel.cells[0])
            return 0;

        int64_t sum = 0;
        for (int64_t up = 0; up < (int64_t)channel.cells[1]; ++up) {
            const std::array<int64_t, 3> place = Place(along, up, across);
            const uint32_t slot = LookupBlock(channel.nest, channel.layout.rootLevel, place[0] & ~7ll, place[1] & ~7ll,
                                              place[2] & ~7ll);
            sum += LoadNestField(channel.nest, channel.liquid.Fields().momentum, slot,
                                 CellIndexOf(place), multires::WeAxisUpLast(0));
        }

        return sum;
    }

    uint64_t WaterAmount(const Channel& channel, const reaction::RxCell& cell) {
        for (uint32_t i = 0; i < cell.speciesCount; ++i) {
            if (cell.species[i] == channel.water)
                return cell.amounts[i];
        }

        return 0;
    }

    // 速さ v = 値 × g × dt ÷ (両側の質量の和)・面の厚さ ≒ 両側の満ち具合の平均 × 1 辺 なので、
    // q = Σ v × 厚さ = Σ 値 × g × dt × 1 辺 ÷ (2 × 満ちたセルの質量)(質量は消える)
    GaugeReading SampleGauge(const Channel& channel, double gravity, double alongMeters) {
        const int64_t along = (int64_t)(alongMeters / channel.edgeMeters);
        const uint32_t across = channel.cells[2];
        double waterCells = 0;
        int64_t momentum = 0;
        for (uint32_t row = 0; row < across; ++row) {
            for (int64_t up = 0; up < (int64_t)channel.cells[1]; ++up)
                waterCells += (double)WaterAmount(channel, LoadChannelCell(channel, along, up, row)) /
                              (double)channel.fullWater;

            momentum += FaceMomentumColumn(channel, along, row) + FaceMomentumColumn(channel, along - 1, row);
        }

        const double faceScale = gravity * TICK_SECONDS * channel.edgeMeters / (2 * channel.fullMilligrams);

        return {.etaMeters = (waterCells * channel.edgeMeters / across) - channel.layout.restDepthMeters,
                .flowSquare = (double)momentum * faceScale / (2.0 * across)};
    }

    uint64_t TotalWater(const Channel& channel) {
        uint64_t total = 0;
        for (int64_t up = 0; up < (int64_t)channel.cells[1]; ++up) {
            for (int64_t across = 0; across < (int64_t)channel.cells[2]; ++across) {
                for (int64_t along = 0; along < (int64_t)channel.cells[0]; ++along)
                    total += WaterAmount(channel, LoadChannelCell(channel, along, up, across));
            }
        }

        return total;
    }

    // --- 1 本の測り ---

    struct BenchResult {
        double incident = 0;       // max η_右(A)(m)
        double reflected = 0;      // max |η_左(A)|(m)
        double transmitted = 0;    // max η_右(B)(m)
        int64_t waterDrift = 0;    // Σ 水 − 初め(µmol。途中の最大の絶対値)
        bool conserved = true;     // Σ 保存量 − 帳簿が初めと終わりで同じ
        double nanosecondsPerCell = 0;
        uint64_t ticks = 0;
        uint64_t cells = 0;
        bool windowClean = true;   // 下流の壁で返った波が窓の前に水位計へ着かない
        std::vector<double> etaA;  // 刻みごとの A の水位(m。差の方法の元)
    };

    // 差の方法の跳ね返り: max |η_A − η_A 基準| ÷ 基準の入った波(同じ山・同じ刻みの数であること)
    double ReflectionByDifference(const BenchResult& reference, const BenchResult& candidate) {
        double difference = 0;
        const size_t count = std::min(reference.etaA.size(), candidate.etaA.size());
        for (size_t i = 0; i < count; ++i)
            difference = std::max(difference, std::abs(candidate.etaA[i] - reference.etaA[i]));

        return difference / std::max(reference.incident, 1e-12);
    }

    BenchResult RunBench(const BakedReactionTable& table, const ChannelLayout& layout, bool series) {
        auto channel = MakeChannel(table, layout);
        const double gravity = (double)table.environment.gravityMicrometersPerSecond2 / 1e6;
        const double speed = std::sqrt(gravity * layout.restDepthMeters);
        const double gaugeA = layout.boundaryMeters - layout.gaugeOffsetMeters;
        const double gaugeB = layout.boundaryMeters + layout.gaugeOffsetMeters;
        const double halfWave = layout.wavelengthMeters / 2;
        const double length = (double)channel->cells[0] * channel->edgeMeters;

        // 窓: 境目で返った波の尾が A を過ぎるまで(+10 %)。下流の壁で返った波の頭が A・B に着くより前であること
        const double windowSeconds = 1.1 * (layout.boundaryMeters + layout.gaugeOffsetMeters + halfWave) / speed;
        const double farWallAtA = ((2 * length) - gaugeA - halfWave) / speed;
        const double farWallAtB = ((2 * length) - gaugeB - halfWave) / speed;

        BenchResult result;
        result.windowClean = windowSeconds < farWallAtA && windowSeconds < farWallAtB;
        result.ticks = (uint64_t)(windowSeconds / TICK_SECONDS);
        result.cells = (uint64_t)channel->cells[0] * channel->cells[1] * channel->cells[2];

        const uint64_t startWater = TotalWater(*channel);
        const ConservedTotals startTotals = ComputeConservedTotals(channel->nest, table, layout.rootLevel);
        int64_t stepNanoseconds = 0;
        for (uint64_t tick = 0; tick < result.ticks; ++tick) {
            std::vector<uint32_t> changedSlots;
            const auto start = std::chrono::steady_clock::now();
            (void)channel->liquid.Step(channel->nest, table, tick, changedSlots);
            stepNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();

            const GaugeReading a = SampleGauge(*channel, gravity, gaugeA);
            const GaugeReading b = SampleGauge(*channel, gravity, gaugeB);
            const double rightA = (a.etaMeters + (a.flowSquare / speed)) / 2;
            const double leftA = (a.etaMeters - (a.flowSquare / speed)) / 2;
            const double rightB = (b.etaMeters + (b.flowSquare / speed)) / 2;
            result.incident = std::max(result.incident, rightA);
            result.reflected = std::max(result.reflected, std::abs(leftA));
            result.transmitted = std::max(result.transmitted, rightB);
            result.etaA.push_back(a.etaMeters);
            if (series && tick % 15 == 0)
                std::printf("    t %6.2f s  A: η %+7.2f 右 %+7.2f 左 %+7.2f mm  B: η %+7.2f 右 %+7.2f mm\n",
                            (double)tick * TICK_SECONDS, a.etaMeters * 1000, rightA * 1000, leftA * 1000,
                            b.etaMeters * 1000, rightB * 1000);

            if (tick % 60 == 59 || tick + 1 == result.ticks) {
                const int64_t drift = (int64_t)(TotalWater(*channel) - startWater);
                result.waterDrift = std::max(result.waterDrift, drift < 0 ? -drift : drift);
            }
        }

        result.conserved = ComputeConservedTotals(channel->nest, table, layout.rootLevel) == startTotals;
        result.nanosecondsPerCell = (double)stepNanoseconds / (double)(result.cells * std::max<uint64_t>(result.ticks, 1));

        return result;
    }

    void PrintRow(const ChannelLayout& layout, const BenchResult& result) {
        const double edge = (double)LiquidCellEdgeMillimeters(layout.rootLevel) / 1000;
        const double incident = std::max(result.incident, 1e-12);
        std::printf("  | %.1f m | %4.0f m (%3.0f セル) | %2u | %6.1f mm (%3.0f %%) | %6.2f %% | %6.1f %% | %lld | %s | %.0f ns | %llu × %llu |%s\n",
                    edge, layout.wavelengthMeters, layout.wavelengthMeters / edge, layout.frictionShift,
                    result.incident * 1000, 100 * result.incident / (layout.humpMeters / 2),
                    100 * result.reflected / incident, 100 * result.transmitted / incident,
                    (long long)result.waterDrift, result.conserved ? "同じ" : "違う", result.nanosecondsPerCell,
                    (unsigned long long)result.cells, (unsigned long long)result.ticks,
                    result.windowClean ? "" : " 窓が汚れる");
    }

    void PrintHeader() {
        std::printf("  | セル | 波長 λ | 摩擦の段 | 入った波(A・a/2 との比)| η_左の床(|η_左 A| ÷ 入)| 通った波(η_右 B ÷ 入)| 量のずれ µmol | Σ 保存量 − 帳簿 | ns/セル | セル × 刻み |\n");
        std::printf("  |---|---|---|---|---|---|---|---|---|---|\n");
    }

    // --- 短い確かめ(ctest)---
    void TestSmoke(const BakedReactionTable& table) {
        std::printf("短い確かめ(0.5 m・水路 24 m・境目 12 m ± 4 m・λ 4 m)\n");
        const ChannelLayout layout = {.lengthMeters = 24, .boundaryMeters = 12, .gaugeOffsetMeters = 4, .wavelengthMeters = 4};
        PrintHeader();
        const BenchResult result = RunBench(table, layout, false);
        PrintRow(layout, result);
        // 差の方法の床: 一様どうしはビット単位で同じ(決定的。W-2 はここに境目ありの結果を渡す)
        const double difference = ReflectionByDifference(result, RunBench(table, layout, false));
        std::printf("  差の方法の床(一様 − 一様): %.3f %%\n", 100 * difference);
        EXPECT(difference == 0);
        EXPECT(result.waterDrift == 0);
        EXPECT(result.conserved);
        EXPECT(result.windowClean);
        EXPECT(result.incident > 0.25 * layout.humpMeters / 2);
    }

    // --- 基準の表(一様な格子。W-2 の境目と比べる元)---
    void RunFull(const BakedReactionTable& table, bool series) {
        std::printf("基準の表(一様な格子・水路 96 m・深さ 2 m・境目の印 64 m・水位計 56 m / 72 m・山の高さ 0.2 m)\n");
        PrintHeader();
        for (const int32_t level : {0, -1}) {
            for (const double wavelength : {4.0, 8.0, 16.0, 32.0}) {
                const ChannelLayout layout = {.rootLevel = level, .wavelengthMeters = wavelength};
                PrintRow(layout, RunBench(table, layout, series));
            }
        }

        const ChannelLayout friction = {.wavelengthMeters = 8, .frictionShift = 7};
        PrintRow(friction, RunBench(table, friction, series));
    }

}  // namespace

int main(int argc, char** argv) {
    const BakedReactionTable table = MakeTable();
    bool series = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--series") == 0)
            series = true;
    }

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--full") == 0) {
            RunFull(table, series);
            return 0;
        }

        if (std::strcmp(argv[i], "--case") == 0 && i + 3 < argc) {
            const ChannelLayout layout = {.rootLevel = std::atoi(argv[i + 1]),
                                          .wavelengthMeters = std::atof(argv[i + 2]),
                                          .frictionShift = (uint32_t)std::atoi(argv[i + 3])};
            PrintHeader();
            PrintRow(layout, RunBench(table, layout, series));
            return 0;
        }
    }

    TestSmoke(table);
    if (failureCount != 0) {
        std::printf("失敗 %d 件\n", failureCount);
        return 1;
    }

    std::printf("すべて通過\n");
    return 0;
}
