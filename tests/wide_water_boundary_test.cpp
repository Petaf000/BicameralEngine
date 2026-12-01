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
// W-2(T-1416・案 A = 流束を揃える): 根を 1 m にして上流の refinedMeters を 0.5 m に細かくし(境目 = セルが 2 倍になる所)、
// 水位計は「その位置の葉のセル」を読む。基準 = 一様な 0.5 m の格子(A は細かい側なので、A の差は境目から返ったものだけ)。
// 跳ね返りは 2 つの分母で出す: 入った波(一様な 0.5 m の A)と、一様な 1 m の格子で同じ波が A に残る高さ(T-1375 の一旦の決定の読み方)。
//
// 使い方: 引数なし = 短い確かめ(ctest。量のずれ 0・Σ 保存量 − 帳簿が変わらない・波が届く・境目は静かな水で釣り合う)/
//   --full = 基準の表(release で数分)/ --boundary = W-2 の表(release で十数分)/
//   --case <根のレベル> <波長 m> <摩擦の段> [溢れのばね] = 1 つだけ / --cross <波長 m> <0|1 中心の間の距離> = W-2 の 1 行 /
//   --series = 水位計の時系列も出す(15 刻みごと)。
//   --mode <レベル> <λ m> <深さ m> [溢れのばね] [振れ幅 m] [移流 0|1] = 閉じた水路の定在波の周期・減り方を線形の水の波の理論と比べる(T-1417)/
//   --depth <m> = 静かな水の深さ(既定 2 m = 0.5 m と 1 m のどちらでも水面がセルの境に乗る。T-1417)。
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
    double restDepthDefault = 2;  // --depth <m> で替える(静かな水面がセルの境に乗るか。T-1417)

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
        int32_t rootLevel = 0;                      // 根のレベル(0 = 0.5 m・−1 = 1 m)
        double lengthMeters = 96;                   // 水路の長さ(下流の端は閉じた壁)
        double heightMeters = 4;                    // 世界の高さ(ブロック 1 つ以上)
        double restDepthMeters = restDepthDefault;  // 静かな水の深さ
        double boundaryMeters = 64;                 // 境目の位置(W-1 は印だけ)
        double gaugeOffsetMeters = 8;               // 水位計 A = 境目 − これ・B = 境目 + これ
        double wavelengthMeters = 8;                // 波長 λ(山の幅)
        double humpMeters = 0.2;                    // 山の高さ a(入る波は a/2)
        uint32_t frictionShift = 14;  // 液体の摩擦の段(既定の 7 は波を約 2 秒で 1/e にするので、境目の測りは弱くする)
        double refinedMeters = 0;     // > 0 = 根の上流のこの長さ(根のブロックの倍数)を 1 段細かくする(境目。W-2)
        bool centerDistance = true;   // 境目の面の距離 = 中心の間(false = 細かいセルの 1 辺。MultiresLiquidOptions)
        uint32_t overfillStiffness = 16;  // 溢れのばね(MultiresLiquidOptions の既定。T-1417 の測り)
        double modeAmplitudeMeters =
            0;                  // > 0 = 山の代わりに水路全体に定在波 η = これ × cos(2π x ÷ λ)(固有の振動の測り。T-1417)
        bool advection = true;  // 面の運動量の移流(MultiresLiquidOptions。T-1417 の測り)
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
        int32_t finestLevel = 0;  // 根か、境目があれば根 + 1
    };

    // 沿う位置(m)の葉のレベル(上流の細かくした所か根)
    int32_t LevelAt(const Channel& channel, double alongMeters) {
        if (channel.layout.refinedMeters > 0 && alongMeters < channel.layout.refinedMeters)
            return channel.layout.rootLevel + 1;

        return channel.layout.rootLevel;
    }

    double EdgeMetersOf(int32_t level) {
        return (double)LiquidCellEdgeMillimeters(level) / 1000;
    }

    // レベル level のセルの数(根のセルの数 × 2^(level − 根))
    uint32_t CellsAt(const Channel& channel, int32_t level, uint32_t axis) {
        return channel.cells[axis] << (uint32_t)(level - channel.layout.rootLevel);
    }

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
        if (layout.modeAmplitudeMeters > 0)
            return layout.restDepthMeters +
                   (layout.modeAmplitudeMeters * std::cos(2 * std::numbers::pi * along / layout.wavelengthMeters));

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

    // 上流の根のブロックを 8 つの子(1 段細かい)で覆い(要求 → ProcessRequests)、子のセルを細かいレベルの初めの形で書き直す(W-2)
    void RefineUpstream(const BakedReactionTable& table, Channel& channel) {
        const int32_t fine = channel.layout.rootLevel + 1;
        const auto refinedCells = (uint32_t)std::lround(channel.layout.refinedMeters / channel.edgeMeters);
        // 1 回の処理で親 1 つに子 1 つなので、八分の一ごとに処理する
        size_t requested = 0;
        for (uint32_t octant = 0; octant < 8; ++octant) {
            std::vector<multires::MrRequest> requests;
            for (uint32_t upBlock = 0; upBlock < channel.cells[1]; upBlock += 8) {
                for (uint32_t alongBlock = 0; alongBlock < refinedCells; alongBlock += 8) {
                    const std::array<int64_t, 3> origin = Place(alongBlock, upBlock, 0);
                    requests.push_back(multires::MrMakeRequest(multires::MR_REQUEST_REFINE, fine,
                                                               (2 * origin[0]) + (8 * (octant & 1)) + 1,
                                                               (2 * origin[1]) + (8 * ((octant >> 1) & 1)) + 1,
                                                               (2 * origin[2]) + (8 * ((octant >> 2) & 1)) + 1));
                }
            }

            requested += requests.size();
            SubmitRequests(channel.nest, requests);
            ProcessRequests(channel.nest);
        }

        const double edge = EdgeMetersOf(fine);
        size_t made = 0;
        for (uint32_t slot = 0; slot < channel.nest.capacity.worldBlocks; ++slot) {
            const multires::MrBlock& block = channel.nest.blocks[slot];
            if (block.kind != multires::MR_BLOCK_REAL || block.level != fine)
                continue;

            ++made;
            if (!ExpandNestPage(channel.nest, slot)) {
                std::printf("細かいブロックの頁が足りない\n");
                std::exit(1);
            }

            for (uint32_t index = 0; index < multires::MR_BLOCK_CELLS; ++index) {
                const std::array<int64_t, 3> place = {block.originX + multires::MrCellX(index),
                                                      block.originY + multires::MrCellY(index),
                                                      block.originZ + multires::MrCellZ(index)};
                const double along = ((double)place[multires::WeAxisUpLast(0)] + 0.5) * edge;
                const double up = (double)place[multires::WE_UP_AXIS];
                const double fill = std::clamp((InitialDepthMeters(channel.layout, along) / edge) - up, 0.0, 1.0);
                StoreNestCell(channel.nest, slot, index,
                              MakeChannelCell(table, channel.water, (uint64_t)(fill * (double)channel.fullWater)));
            }
        }

        if (made != requested) {
            std::printf("細かくできない: 子 %zu / 要求 %zu\n", made, requested);
            std::exit(1);
        }
    }

    std::unique_ptr<Channel> MakeChannel(const BakedReactionTable& table, const ChannelLayout& layout) {
        auto channel = std::make_unique<Channel>();
        channel->layout = layout;
        channel->water = table.SpeciesId("liquid_water");
        channel->edgeMeters = (double)LiquidCellEdgeMillimeters(layout.rootLevel) / 1000;
        const auto cellsOf = [&](double meters) {
            return ((uint32_t)std::lround(meters / channel->edgeMeters) + 7) & ~7u;
        };
        channel->cells = {cellsOf(layout.lengthMeters), cellsOf(layout.heightMeters), 8};

        const std::vector<multires::CvSpeciesPhase> phases = MakeSpeciesPhases(table);
        const multires::CvSpeciesPhase waterPhase = phases[channel->water];
        channel->fullWater = multires::CV_CELL_VOLUME_LEVEL_UNITS / waterPhase.molarVolume;
        channel->fullMilligrams = (double)channel->fullWater * waterPhase.molarMass /
                                  1e6;  // µmol × mg/mol ÷ 1e6(LiquidMassMilligrams と同じ)

        const uint32_t rootBlocks = (channel->cells[0] / 8) * (channel->cells[1] / 8);
        const auto refinedAlongBlocks = (uint32_t)std::lround(layout.refinedMeters / (8 * channel->edgeMeters));
        const uint32_t blocks = rootBlocks + (8 * refinedAlongBlocks * (channel->cells[1] / 8));
        channel->finestLevel = layout.refinedMeters > 0 ? layout.rootLevel + 1 : layout.rootLevel;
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
        auto liquid = MultiresLiquid::Create(channel->nest, table,
                                             {.frictionShift = layout.frictionShift,
                                              .overfillStiffness = layout.overfillStiffness,
                                              .advection = layout.advection,
                                              .crossFaceCenterDistance = layout.centerDistance});
        if (!liquid) {
            std::printf("液体を作れない: %s\n", liquid.error().c_str());
            std::exit(1);
        }

        channel->liquid = *liquid;
        PlaceChannelBlocks(table, *channel);
        if (layout.refinedMeters > 0)
            RefineUpstream(table, *channel);

        return channel;
    }

    // --- 水位計(W-2 は「その位置の葉のセル」を読むように替える)---

    struct GaugeReading {
        double etaMeters = 0;   // 静かな面からの水位(横の 8 列の平均)
        double flowSquare = 0;  // 縦に足した流量 q(m²/s。柱の − 側と + 側の面の平均)
    };

    // 世界の座標のブロックの中の番号
    uint32_t CellIndexOf(const std::array<int64_t, 3>& place) {
        return multires::MrCellIndex((uint32_t)(place[0] & 7), (uint32_t)(place[1] & 7), (uint32_t)(place[2] & 7));
    }

    // レベル level の柱 (along, up, across) のセル(葉のブロックを引く)
    reaction::RxCell LoadChannelCell(const Channel& channel, int32_t level, int64_t along, int64_t up, int64_t across) {
        const std::array<int64_t, 3> place = Place(along, up, across);
        const uint32_t slot = LookupBlock(channel.nest, level, place[0] & ~7ll, place[1] & ~7ll, place[2] & ~7ll);

        return LoadNestCell(channel.nest, slot, CellIndexOf(place));
    }

    // 柱の + 沿う側の面の運動量(縦に足す。面の運動量の欄 = 質量の単位。liquid_flow.hlsli の単位)
    int64_t FaceMomentumColumn(const Channel& channel, int32_t level, int64_t along, int64_t across) {
        if (along < 0 || along >= (int64_t)CellsAt(channel, level, 0))
            return 0;

        int64_t sum = 0;
        for (int64_t up = 0; up < (int64_t)CellsAt(channel, level, 1); ++up) {
            const std::array<int64_t, 3> place = Place(along, up, across);
            const uint32_t slot = LookupBlock(channel.nest, level, place[0] & ~7ll, place[1] & ~7ll, place[2] & ~7ll);
            sum += LoadNestField(channel.nest, channel.liquid.Fields().momentum, slot, CellIndexOf(place),
                                 multires::WeAxisUpLast(0));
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
        const int32_t level = LevelAt(channel, alongMeters);
        const double edge = EdgeMetersOf(level);
        const auto along = (int64_t)(alongMeters / edge);
        const uint32_t across = CellsAt(channel, level, 2);
        double waterCells = 0;
        int64_t momentum = 0;
        for (uint32_t row = 0; row < across; ++row) {
            for (int64_t up = 0; up < (int64_t)CellsAt(channel, level, 1); ++up)
                waterCells += (double)WaterAmount(channel, LoadChannelCell(channel, level, along, up, row)) /
                              (double)channel.fullWater;

            momentum += FaceMomentumColumn(channel, level, along, row) +
                        FaceMomentumColumn(channel, level, along - 1, row);
        }

        const double faceScale = gravity * TICK_SECONDS * edge / (2 * channel.fullMilligrams);

        return {.etaMeters = (waterCells * edge / across) - channel.layout.restDepthMeters,
                .flowSquare = (double)momentum * faceScale / (2.0 * across)};
    }

    bool IsLeaf(const multires::MrBlock& block) {
        return block.kind == multires::MR_BLOCK_REAL &&
               std::ranges::all_of(block.children, [](uint32_t child) { return child == multires::MR_NO_BLOCK; });
    }

    // 水の総量(一番細かいレベルの単位 = 粗いセルの数 × 8^差)
    uint64_t TotalWater(const Channel& channel) {
        uint64_t total = 0;
        for (uint32_t slot = 0; slot < channel.nest.capacity.worldBlocks; ++slot) {
            const multires::MrBlock& block = channel.nest.blocks[slot];
            if (!IsLeaf(block))
                continue;

            const auto shift = (uint32_t)(3 * (channel.finestLevel - block.level));
            for (uint32_t index = 0; index < multires::MR_BLOCK_CELLS; ++index)
                total += WaterAmount(channel, LoadNestCell(channel.nest, slot, index)) << shift;
        }

        return total;
    }

    uint64_t LeafCells(const Channel& channel) {
        uint64_t cells = 0;
        for (uint32_t slot = 0; slot < channel.nest.capacity.worldBlocks; ++slot)
            cells += IsLeaf(channel.nest.blocks[slot]) ? multires::MR_BLOCK_CELLS : 0;

        return cells;
    }

    // --- 1 本の測り ---

    struct BenchResult {
        double incident = 0;     // max η_右(A)(m)
        double reflected = 0;    // max |η_左(A)|(m)
        double transmitted = 0;  // max η_右(B)(m)
        int64_t waterDrift = 0;  // Σ 水 − 初め(µmol。途中の最大の絶対値)
        bool conserved = true;   // Σ 保存量 − 帳簿が初めと終わりで同じ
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
        result.cells = LeafCells(*channel);

        const uint64_t startWater = TotalWater(*channel);
        const ConservedTotals startTotals = ComputeConservedTotals(channel->nest, table, channel->finestLevel);
        int64_t stepNanoseconds = 0;
        for (uint64_t tick = 0; tick < result.ticks; ++tick) {
            std::vector<uint32_t> changedSlots;
            const auto start = std::chrono::steady_clock::now();
            (void)channel->liquid.Step(channel->nest, table, tick, changedSlots);
            stepNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                                    start)
                                   .count();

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

        result.conserved = ComputeConservedTotals(channel->nest, table, channel->finestLevel) == startTotals;
        result.nanosecondsPerCell = (double)stepNanoseconds /
                                    (double)(result.cells * std::max<uint64_t>(result.ticks, 1));

        return result;
    }

    void PrintRow(const ChannelLayout& layout, const BenchResult& result) {
        const double edge = (double)LiquidCellEdgeMillimeters(layout.rootLevel) / 1000;
        const double incident = std::max(result.incident, 1e-12);
        std::printf(
            "  | %.1f m | %4.0f m (%3.0f セル) | %2u | %6.1f mm (%3.0f %%) | %6.2f %% | %6.1f %% | %lld | %s | %.0f ns "
            "| %llu × %llu |%s\n",
            edge, layout.wavelengthMeters, layout.wavelengthMeters / edge, layout.frictionShift, result.incident * 1000,
            100 * result.incident / (layout.humpMeters / 2), 100 * result.reflected / incident,
            100 * result.transmitted / incident, (long long)result.waterDrift, result.conserved ? "同じ" : "違う",
            result.nanosecondsPerCell, (unsigned long long)result.cells, (unsigned long long)result.ticks,
            result.windowClean ? "" : " 窓が汚れる");
    }

    void PrintHeader() {
        std::printf(
            "  | セル | 波長 λ | 摩擦の段 | 入った波(A・a/2 との比)| η_左の床(|η_左 A| ÷ 入)| 通った波(η_右 B ÷ 入)| "
            "量のずれ µmol | Σ 保存量 − 帳簿 | ns/セル | セル × 刻み |\n");
        std::printf("  |---|---|---|---|---|---|---|---|---|---|\n");
    }

    // --- 短い確かめ(ctest)---
    void TestSmoke(const BakedReactionTable& table) {
        std::printf("短い確かめ(0.5 m・水路 24 m・境目 12 m ± 4 m・λ 4 m)\n");
        const ChannelLayout layout = {
            .lengthMeters = 24, .boundaryMeters = 12, .gaugeOffsetMeters = 4, .wavelengthMeters = 4};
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

    // --- W-2: 境目ありの短い確かめ(ctest)---
    void TestBoundarySmoke(const BakedReactionTable& table) {
        std::printf(
            "境目の短い確かめ(根 1 m・水路 16 m・上流 8 m を 0.5 m に・水位計 4 m / 12 m・λ 4 m。基準 = 一様な 0.5 "
            "m)\n");
        const ChannelLayout reference = {
            .lengthMeters = 16, .boundaryMeters = 8, .gaugeOffsetMeters = 4, .wavelengthMeters = 4};
        ChannelLayout cross = reference;
        cross.rootLevel = -1;
        cross.refinedMeters = 8;
        const BenchResult base = RunBench(table, reference, false);
        const BenchResult result = RunBench(table, cross, false);
        const double reflection = ReflectionByDifference(base, result);

        // 静かな水(山なし)は境目で釣り合う: A の水位はずっとビット単位で 0
        ChannelLayout flat = cross;
        flat.humpMeters = 0;
        double quiet = 0;
        for (const double eta : RunBench(table, flat, false).etaA)
            quiet = std::max(quiet, std::abs(eta));

        std::printf(
            "  跳ね返り(差の方法)%.1f %%・静かな水の A の揺れ %.3f mm・量のずれ %lld µmol・Σ 保存量 − 帳簿 %s\n",
            100 * reflection, 1000 * quiet, (long long)result.waterDrift, result.conserved ? "同じ" : "違う");
        EXPECT(result.waterDrift == 0);
        EXPECT(result.conserved);
        EXPECT(quiet == 0);
        EXPECT(reflection < 1);
        EXPECT(result.windowClean);
    }

    // --- W-2 の表(境目あり・案 A。T-1416)---
    void PrintBoundaryHeader() {
        std::printf(
            "  | 距離 | λ(粗いセル)| 入った波(一様 0.5 m の A)| 一様 1 m で A に残る高さ | 跳ね返り(差)| ÷ 入った波 | "
            "÷ 一様 1 m で残る高さ |"
            " 通った波 B ÷ 入(境目あり / 一様 1 m)| 量のずれ µmol | Σ 保存量 − 帳簿 | ns/セル |\n");
        std::printf("  |---|---|---|---|---|---|---|---|---|---|---|\n");
    }

    void PrintBoundaryRow(const ChannelLayout& layout, const BenchResult& fine, const BenchResult& coarse,
                          const BenchResult& cross) {
        const double reflection = ReflectionByDifference(fine, cross) * fine.incident;
        std::printf(
            "  | %s | %.0f m(%.0f)| %.1f mm | %.1f mm | %.2f mm | %.1f %% | %.1f %% | %.0f %% / %.0f %% | %lld | %s | "
            "%.0f ns |%s\n",
            layout.centerDistance ? "中心の間" : "細かい 1 辺", layout.wavelengthMeters, layout.wavelengthMeters,
            fine.incident * 1000, coarse.incident * 1000, reflection * 1000,
            100 * reflection / std::max(fine.incident, 1e-12), 100 * reflection / std::max(coarse.incident, 1e-12),
            100 * cross.transmitted / std::max(fine.incident, 1e-12),
            100 * coarse.transmitted / std::max(coarse.incident, 1e-12), (long long)cross.waterDrift,
            cross.conserved ? "同じ" : "違う", cross.nanosecondsPerCell, cross.windowClean ? "" : " 窓が汚れる");
    }

    void RunBoundary(const BakedReactionTable& table, bool series) {
        std::printf(
            "W-2 の表(根 1 m・上流 64 m を 0.5 m に・水路 96 m・深さ 2 m・水位計 56 m / 72 m・山の高さ 0.2 m・摩擦の段 "
            "14)\n");
        PrintBoundaryHeader();
        for (const double wavelength : {4.0, 8.0, 16.0, 32.0}) {
            const BenchResult fine = RunBench(table, {.rootLevel = 0, .wavelengthMeters = wavelength}, false);
            const BenchResult coarse = RunBench(table, {.rootLevel = -1, .wavelengthMeters = wavelength}, false);
            for (const bool centerDistance : {true, false}) {
                const ChannelLayout layout = {.rootLevel = -1,
                                              .wavelengthMeters = wavelength,
                                              .refinedMeters = 64,
                                              .centerDistance = centerDistance};
                PrintBoundaryRow(layout, fine, coarse, RunBench(table, layout, series));
            }
        }
    }

    // --- 固有の振動(T-1417: レベルで水の性質が違う根を探す)---
    // 閉じた水路(長さ L・両端が壁)に定在波 η = a × cos(2π x ÷ λ)(λ = 2L ÷ n)を置いて離し、その形への射影(セルの中心の離散余弦。
    // 他の形と直交する)a(t) の周期と減り方を読む。理論(線形の水の波): ω² = g k tanh(k h)。
    // 粗いセルと細かいセルで同じ λ の周期・減り方が違えば、境目の両側は「別の性質の水」(跳ね返りの根)。
    struct ModeResult {
        double period = 0;          // 測った周期(上向きの 0 を切る間隔の平均。s)
        double theory = 0;          // 線形の水の波の周期(s)
        double shallow = 0;         // 浅い水(λ ÷ √(g h))の周期(s)
        double decayPerPeriod = 0;  // 1 周期で振れ幅が残る割合(山の高さの比の幾何平均)
        double firstPeak = 0;       // 初めの半周期の |a| の最大 ÷ a0
        double others = 0;          // 終わりの 1 周期の、射影の外の水面の揺れ(rms)÷ a0
        double jitter = 0;          // a(t) の刻みごとのぎざぎざ(2 階差の rms)÷ a0
        uint64_t crossings = 0;
        double spectralPeriod = 0;  // a(t) のスペクトルの一番の山の周期(s)
        double nearTheory = 0;      // スペクトルのうち理論の周波数 ±10 % にある割合
    };

    ModeResult RunMode(const BakedReactionTable& table, const ChannelLayout& layout, bool series) {
        auto channel = MakeChannel(table, layout);
        const double gravity = (double)table.environment.gravityMicrometersPerSecond2 / 1e6;
        const double depth = layout.restDepthMeters;
        const double k = 2 * std::numbers::pi / layout.wavelengthMeters;
        ModeResult result;
        result.theory = 2 * std::numbers::pi / std::sqrt(gravity * k * std::tanh(k * depth));
        result.shallow = layout.wavelengthMeters / std::sqrt(gravity * depth);
        const double edge = channel->edgeMeters;
        const auto columns = (int64_t)channel->cells[0];
        const uint32_t rows = channel->cells[1];
        const double amplitude = layout.modeAmplitudeMeters;
        const auto ticks = (uint64_t)(8 * result.theory / TICK_SECONDS);

        std::vector<double> basis((size_t)columns);
        double norm = 0;
        for (int64_t c = 0; c < columns; ++c) {
            basis[(size_t)c] = std::cos(k * ((double)c + 0.5) * edge);
            norm += basis[(size_t)c] * basis[(size_t)c];
        }

        std::vector<double> eta((size_t)columns);
        const auto project = [&]() {
            double sum = 0;
            for (int64_t c = 0; c < columns; ++c) {
                double water = 0;
                for (uint32_t up = 0; up < rows; ++up)
                    water += (double)WaterAmount(*channel, LoadChannelCell(*channel, layout.rootLevel, c, up, 0));

                eta[(size_t)c] = (water / (double)channel->fullWater * edge) - depth;
                sum += eta[(size_t)c] * basis[(size_t)c];
            }

            return sum / norm;
        };

        std::vector<double> modal;
        modal.push_back(project());
        double othersSum = 0;
        uint64_t othersCount = 0;
        const auto lastPeriodTicks = (uint64_t)(result.theory / TICK_SECONDS);
        for (uint64_t tick = 0; tick < ticks; ++tick) {
            std::vector<uint32_t> changedSlots;
            (void)channel->liquid.Step(channel->nest, table, tick, changedSlots);
            const double a = project();
            modal.push_back(a);
            if (tick + lastPeriodTicks >= ticks) {
                for (int64_t c = 0; c < columns; ++c) {
                    const double residual = eta[(size_t)c] - (a * basis[(size_t)c]);
                    othersSum += residual * residual;
                    ++othersCount;
                }
            }

            if (series && tick % 5 == 0)
                std::printf("    t %6.3f s  a %+8.3f mm  η0 %+8.3f mm\n", (double)(tick + 1) * TICK_SECONDS, a * 1000,
                            eta[0] * 1000);
        }

        // 上向きの 0 を切る時刻(線形の内挿)
        std::vector<double> ups;
        for (size_t i = 1; i < modal.size(); ++i) {
            if (modal[i - 1] < 0 && modal[i] >= 0)
                ups.push_back(((double)i - 1 + (modal[i - 1] / (modal[i - 1] - modal[i]))) * TICK_SECONDS);
        }

        result.crossings = ups.size();
        if (ups.size() >= 2)
            result.period = (ups.back() - ups.front()) / (double)(ups.size() - 1);

        // 上向きの 0 を切る間ごとの |a| の最大(1 周期ごとの振れ幅)
        std::vector<double> peaks;
        for (size_t j = 1; j < ups.size(); ++j) {
            double peak = 0;
            for (auto i = (size_t)(ups[j - 1] / TICK_SECONDS); i <= (size_t)(ups[j] / TICK_SECONDS) && i < modal.size();
                 ++i)
                peak = std::max(peak, std::abs(modal[i]));

            peaks.push_back(peak);
        }

        if (peaks.size() >= 2)
            result.decayPerPeriod = std::pow(peaks.back() / peaks.front(), 1.0 / (double)(peaks.size() - 1));

        double first = 0;
        for (size_t i = 0; i < modal.size() && (double)i * TICK_SECONDS < result.theory / 2; ++i)
            first = std::max(first, std::abs(modal[i]));

        result.firstPeak = first / amplitude;
        result.others = std::sqrt(othersSum / (double)std::max<uint64_t>(othersCount, 1)) / amplitude;
        double jitter = 0;
        for (size_t i = 2; i < modal.size(); ++i) {
            const double second = modal[i] - (2 * modal[i - 1]) + modal[i - 2];
            jitter += second * second;
        }

        result.jitter = std::sqrt(jitter / (double)std::max<size_t>(modal.size() - 2, 1)) / amplitude;

        // スペクトル(平均を引いた a(t) の DFT の大きさ²。0.02〜6 Hz)
        double mean = 0;
        for (const double value : modal)
            mean += value;

        mean /= (double)modal.size();
        const double theoryHertz = 1 / result.theory;
        double total = 0;
        double nearPower = 0;
        double best = 0;
        for (double hertz = 0.02; hertz < 6; hertz += 0.002) {
            double re = 0;
            double im = 0;
            for (size_t i = 0; i < modal.size(); ++i) {
                const double phase = 2 * std::numbers::pi * hertz * (double)i * TICK_SECONDS;
                re += (modal[i] - mean) * std::cos(phase);
                im += (modal[i] - mean) * std::sin(phase);
            }

            const double power = (re * re) + (im * im);
            total += power;
            if (std::abs(hertz - theoryHertz) < 0.1 * theoryHertz)
                nearPower += power;

            if (power > best) {
                best = power;
                result.spectralPeriod = 1 / hertz;
            }
        }

        result.nearTheory = nearPower / std::max(total, 1e-30);

        return result;
    }

    void PrintModeHeader() {
        std::printf(
            "  | セル | 深さ(縦のセル)| λ(セル)| ばね | 移流 | 周期 測り / 理論 / 浅い水 (s) | 測り ÷ 理論 | 1 "
            "周期で残る | "
            "初めの半周期 | 射影の外 | ぎざぎざ | スペクトルの山の周期 ÷ 理論 | 理論 ±10 %% の割合 |\n");
        std::printf("  |---|---|---|---|---|---|---|---|---|---|---|---|---|\n");
    }

    void PrintModeRow(const ChannelLayout& layout, const ModeResult& result) {
        const double edge = (double)LiquidCellEdgeMillimeters(layout.rootLevel) / 1000;
        std::printf(
            "  | %.2f m | %.2f m(%.1f)| %.0f m(%.0f)| %u | %s | %.3f / %.3f / %.3f | %.3f | %.3f | %.2f | %.3f | %.4f "
            "| %.3f | %.2f |%s\n",
            edge, layout.restDepthMeters, layout.restDepthMeters / edge, layout.wavelengthMeters,
            layout.wavelengthMeters / edge, layout.overfillStiffness, layout.advection ? "あり" : "なし", result.period,
            result.theory, result.shallow, result.period / result.theory, result.decayPerPeriod, result.firstPeak,
            result.others, result.jitter, result.spectralPeriod / result.theory, result.nearTheory,
            result.crossings < 3 ? " 0 を切る数が足りない" : "");
    }

    // 1 行: 水路の長さ = λ(n = 2。根のブロックの倍数に丸める)・高さ = 深さ + 2 m
    ChannelLayout ModeLayout(int32_t level, double wavelength, double depth, uint32_t stiffness, double amplitude) {
        const double edge = (double)LiquidCellEdgeMillimeters(level) / 1000;
        const double block = 8 * edge;
        const double length = std::max(block, std::ceil(wavelength / block) * block);
        return {.rootLevel = level,
                .lengthMeters = length,
                .heightMeters = depth + 2,
                .restDepthMeters = depth,
                .boundaryMeters = length,
                .wavelengthMeters = wavelength,
                .frictionShift = 14,
                .overfillStiffness = stiffness,
                .modeAmplitudeMeters = amplitude};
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
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // 途中で落ちても出した行は残す
    const BakedReactionTable table = MakeTable();
    bool series = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--series") == 0)
            series = true;

        if (std::strcmp(argv[i], "--depth") == 0 && i + 1 < argc)
            restDepthDefault = std::atof(argv[i + 1]);
    }

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--full") == 0) {
            RunFull(table, series);
            return 0;
        }

        if (std::strcmp(argv[i], "--boundary") == 0) {
            RunBoundary(table, series);
            return 0;
        }

        if (std::strcmp(argv[i], "--cross") == 0 && i + 2 < argc) {
            const double wavelength = std::atof(argv[i + 1]);
            const ChannelLayout layout = {.rootLevel = -1,
                                          .wavelengthMeters = wavelength,
                                          .refinedMeters = 64,
                                          .centerDistance = std::atoi(argv[i + 2]) != 0};
            PrintBoundaryHeader();
            PrintBoundaryRow(layout, RunBench(table, {.rootLevel = 0, .wavelengthMeters = wavelength}, false),
                             RunBench(table, {.rootLevel = -1, .wavelengthMeters = wavelength}, false),
                             RunBench(table, layout, series));
            return 0;
        }

        // --mode <レベル> <λ m> <深さ m> [ばね] [振れ幅 m] [移流 0|1] = 固有の振動 1 行(T-1417)
        if (std::strcmp(argv[i], "--mode") == 0 && i + 3 < argc) {
            const auto optional = [&](int offset, double fallback) {
                return i + offset < argc && argv[i + offset][0] != '-' ? std::atof(argv[i + offset]) : fallback;
            };
            ChannelLayout layout = ModeLayout(std::atoi(argv[i + 1]), std::atof(argv[i + 2]), std::atof(argv[i + 3]),
                                              (uint32_t)optional(4, 16), optional(5, 0.05));
            layout.advection = optional(6, 1) != 0;
            PrintModeHeader();
            PrintModeRow(layout, RunMode(table, layout, series));
            return 0;
        }

        if (std::strcmp(argv[i], "--case") == 0 && i + 3 < argc) {
            ChannelLayout layout = {.rootLevel = std::atoi(argv[i + 1]),
                                    .wavelengthMeters = std::atof(argv[i + 2]),
                                    .frictionShift = (uint32_t)std::atoi(argv[i + 3])};
            if (i + 4 < argc && argv[i + 4][0] != '-')
                layout.overfillStiffness = (uint32_t)std::atoi(argv[i + 4]);  // 5 つ目 = 溢れのばね(T-1417)

            PrintHeader();
            PrintRow(layout, RunBench(table, layout, series));
            return 0;
        }
    }

    TestSmoke(table);
    TestBoundarySmoke(table);
    if (failureCount != 0) {
        std::printf("失敗 %d 件\n", failureCount);
        return 1;
    }

    std::printf("すべて通過\n");
    return 0;
}
