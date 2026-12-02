// cell_rows_test.cpp — 反応の表の新しい行の形(shaders/bench/cell_rows.hlsli)と網羅の検査(tests/cell_rows_table.h)の CPU の試験(T-1449 = C-4)。
// 1. 行の形: 相変化(行き来の隙間)・2 つの速さの書き方・帳簿へ消える・相手の量・面の速さ・隣の条件(霧)・取り合いの縮め
// 2. 溢れ(§1.4 の 2): 9 種目が出来る時に一番少ない気体を箱へ・箱が埋まっていれば待つ・4³ の格子で箱を決まった面の順で隣へ押し出して
//    物質ごとの和(セル + 箱)がビット単位で同じ
// 3. 網羅の検査: 試験の表は誤り 0・壊した表で各検査が当たる
// 4. 今のパッケージ(data/packages/combustion_test)を新しい行の形に写して検査を流し、引っかかる数を表 1 枚で出す(合否に入れない。値は直さない)
// 試験の表の物質と値は形を確かめるための仮(ゲームの中身ではない。D-006)。
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "cell_rows_table.h"
#include "reaction_test_table.h"

namespace {

    using namespace bicameral;
    using namespace bicameral::cell_rows_test;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    // --- 試験の表(形を確かめるための仮の値)---
    constexpr uint32_t KELVIN = 16;          // 1/16 K
    constexpr uint32_t MELT = 4370;          // 273.15 K
    constexpr uint32_t BOIL = 5970;          // 373.15 K
    constexpr uint32_t ROOM = 4688;          // 293 K
    constexpr uint32_t SPEED_HALF = 0x3800;  // f16 0.5 m/s
    constexpr uint32_t SPEED_ONE = 0x3C00;   // f16 1 m/s

    // 見え方は書いてあり、それ自体が見える(気体も少し吸う)
    SpeciesDefinition Species(std::string name, Phase phase, bool pushed = false) {
        const sim::SpeciesLook look{.flags = sim::LOOK_FLAG_WRITTEN | sim::LOOK_FLAG_SELF_VISIBLE};
        return {.name = std::move(name), .phase = phase, .pushed = pushed, .look = look, .conductivityQ16 = 4000};
    }

    // それ自体では見えなくし、何で見えるかを by にする
    void Hide(SpeciesDefinition& species, sim::SeenBy by) {
        species.look.flags &= ~sim::LOOK_FLAG_SELF_VISIBLE;
        species.look.seenBy = static_cast<uint32_t>(by);
    }

    TermDefinition Term(std::string species, uint32_t coefficient = CR_COEF_ONE, bool ledger = false) {
        return {.species = std::move(species), .coefficient = coefficient, .ledger = ledger};
    }

    TableDefinition MakeTestTable() {
        TableDefinition table;
        table.species = {
            Species("ash", Phase::Granular),     Species("fuel_gas", Phase::Gas), Species("ice", Phase::Solid),
            Species("mist", Phase::Gas),         Species("murk", Phase::Liquid),  Species("o2_deficit", Phase::Gas),
            Species("push_x", Phase::Gas, true), Species("rock", Phase::Solid),   Species("sand", Phase::Granular),
            Species("smoke", Phase::Gas),        Species("steam", Phase::Gas),    Species("water", Phase::Liquid),
            Species("wood", Phase::Solid)};
        for (uint32_t index = 1; index <= 8; ++index)
            table.species.push_back(Species(std::format("gas_{}", index), Phase::Gas));

        auto& rows = table.rows;
        // 溶ける / 固まる(T2 < T1 の隙間 1 K で明滅しない)。熱は逆符号
        rows.push_back({.name = "melt",
                        .inputs = {Term("ice")},
                        .outputs = {Term("water")},
                        .lowTemperature = MELT,
                        .fullTemperature = MELT + 5 * KELVIN,
                        .rateA = 2048,
                        .heat = -400});
        rows.push_back({.name = "freeze",
                        .inputs = {Term("water")},
                        .outputs = {Term("ice")},
                        .highTemperature = MELT - KELVIN,
                        .rateA = 2048,
                        .heat = 400});
        // 沸く / 湯気が消える〔帳簿〕
        rows.push_back({.name = "boil",
                        .inputs = {Term("water")},
                        .outputs = {Term("steam", 512)},
                        .lowTemperature = BOIL,
                        .rateA = 1024,
                        .heat = -800});
        rows.push_back({.name = "steam_fade",
                        .inputs = {Term("steam")},
                        .outputs = {Term("steam", CR_COEF_ONE, true)},
                        .highTemperature = BOIL - 10 * KELVIN,
                        .rateA = 512});
        // 霧(D-722): 水 → 霧(上の隣が 5 K 以上冷たい時)/ 霧 → 消える〔帳簿〕(温まると)
        rows.push_back({.name = "fog",
                        .inputs = {Term("water")},
                        .outputs = {Term("mist")},
                        .lowTemperature = MELT,
                        .highTemperature = MELT + 30 * KELVIN,
                        .neighborFace = 1,
                        .neighborWhat = CR_NEIGHBOR_WARMER_AT_MOST,
                        .neighborValue = -5 * static_cast<int32_t>(KELVIN),
                        .rateB = 600});
        rows.push_back({.name = "mist_clear",
                        .inputs = {Term("mist")},
                        .outputs = {Term("mist", CR_COEF_ONE, true)},
                        .lowTemperature = MELT + 31 * KELVIN,
                        .rateA = 1024});
        // 浸食 / 積もる(速さの条件。v2 < v1)
        rows.push_back({.name = "erode",
                        .inputs = {Term("sand"), Term("water")},
                        .outputs = {Term("murk", 512)},
                        .speedFlags = CR_ROW_SPEED_AT_LEAST,
                        .speedBits = SPEED_ONE,
                        .rateB = 1200});
        rows.push_back({.name = "settle",
                        .inputs = {Term("murk")},
                        .outputs = {Term("sand", 128), Term("water", 128)},
                        .speedFlags = CR_ROW_SPEED_AT_MOST,
                        .speedBits = SPEED_HALF,
                        .rateA = 1024});
        // 燃える: 燃える物 + 酸素の不足の上限 → 灰 + 煙 + 酸素の不足(熱 +)
        rows.push_back({.name = "burn",
                        .inputs = {Term("wood")},
                        .outputs = {Term("ash", 64), Term("smoke"), Term("o2_deficit")},
                        .lowTemperature = 600 * KELVIN,
                        .partner = "o2_deficit",
                        .partnerMax = 54000,
                        .rateB = 3000,
                        .heat = 6000});
        // 押す物質(検査 ① の相 4 つ・温度を満たす)
        rows.push_back(
            {.name = "push_rock", .inputs = {Term("push_x"), Term("rock")}, .outputs = {Term("sand")}, .rateB = 60});
        rows.push_back(
            {.name = "push_sand", .inputs = {Term("push_x"), Term("sand")}, .outputs = {Term("murk")}, .rateB = 60});
        rows.push_back({.name = "push_water",
                        .inputs = {Term("push_x"), Term("water")},
                        .outputs = {Term("steam")},
                        .rateB = 60,
                        .heat = 100});
        rows.push_back({.name = "push_smoke",
                        .inputs = {Term("push_x"), Term("smoke")},
                        .outputs = {Term("fuel_gas")},
                        .rateB = 60});
        // 溢れの試験: 気体 8 → 固い物(どの格子のセルにも無い物 = 9 種目)
        rows.push_back({.name = "gas8_to_rock", .inputs = {Term("gas_8")}, .outputs = {Term("rock")}, .rateB = 6000});

        table.cellSets = {{"forest", {"wood", "ash", "smoke", "o2_deficit"}}, {"lake", {"water", "ice", "sand"}}};
        return table;
    }

    BakedTable BakeOrStop(const TableDefinition& table) {
        auto baked = Bake(table);
        if (!baked) {
            for (const Finding& finding : baked.error())
                std::printf("  bake: %s\n", finding.text.c_str());
            std::printf("FAILED: 試験の表がベイクできない\n");
            std::exit(1);
        }

        return std::move(*baked);
    }

    // --- セル ---
    CrCell MakeCell(const BakedTable& table, std::vector<std::pair<std::string, uint32_t>> contents,
                    uint32_t temperature) {
        CrCell cell{};
        uint32_t slot = 0;
        for (const auto& [name, amount] : contents) {
            cell.ids[slot] = table.Id(name);
            cell.amounts[slot] = amount;
            ++slot;
        }

        cell.temperature = temperature;
        return CrNormalize(cell);
    }

    CrNeighbors SameNeighbors(uint32_t temperature) {
        CrNeighbors neighbors{};
        for (uint32_t face = 0; face < 6; ++face)
            neighbors.temperatures[face] = temperature;
        return neighbors;
    }

    CrBox EmptyBox() {
        return {.species = 0, .amount = 0, .face = CR_NO_FACE};
    }

    CrResult Step(const BakedTable& table, const CrCell& cell, const CrNeighbors& neighbors, uint32_t noise = 12345) {
        return CrStepCell(table.View(), cell, neighbors, EmptyBox(), noise);
    }

    uint32_t AmountOf(const BakedTable& table, const CrCell& cell, const char* name) {
        return CrAmountOf(cell, table.Id(name));
    }

    // --- 1. 行の形 ---
    void TestPhaseChange(const BakedTable& table) {
        // 溶ける: a = 1/2 /秒・傾きが満ちた温度 → 1 刻み 60000 × 1/2 ÷ 60 = 500。熱 −400 × 500 ÷ 60000 → −3
        const CrResult melt = Step(table, MakeCell(table, {{"ice", 60000}}, MELT + 5 * KELVIN), SameNeighbors(MELT));
        EXPECT(AmountOf(table, melt.cell, "ice") == 59500);
        EXPECT(AmountOf(table, melt.cell, "water") == 500);
        EXPECT(melt.cell.temperature == MELT + 5 * KELVIN - 3);

        // 傾きの半ば(2.5 K 上)なら半分
        const CrResult half = Step(table, MakeCell(table, {{"ice", 60000}}, MELT + 40), SameNeighbors(MELT));
        EXPECT(AmountOf(table, half.cell, "water") == 250);

        // 溶ける(≥ 273.15 K)と固まる(≤ 272.15 K)の隙間では何も起きない(明滅しない)
        const CrCell gap = MakeCell(table, {{"ice", 30000}, {"water", 30000}}, MELT - 8);
        const CrResult still = Step(table, gap, SameNeighbors(MELT - 8));
        EXPECT(still.rowsApplied == 0);
        EXPECT(AmountOf(table, still.cell, "ice") == 30000 && AmountOf(table, still.cell, "water") == 30000);
    }

    void TestRatesAndLedger(const BakedTable& table) {
        // b の書き方: 霧 600 /秒 → 10 / 刻み。上の隣が 5 K 冷たい時だけ(隣の条件。D-722)
        const uint32_t warm = MELT + 10 * KELVIN;
        const CrCell lake = MakeCell(table, {{"water", 60000}}, warm);
        CrNeighbors coldAbove = SameNeighbors(warm);
        coldAbove.temperatures[1] = warm - 5 * KELVIN;
        const CrResult fog = Step(table, lake, coldAbove);
        EXPECT(AmountOf(table, fog.cell, "mist") == 10);
        EXPECT(AmountOf(table, fog.cell, "water") == 59990);

        CrNeighbors slightlyCold = SameNeighbors(warm);
        slightlyCold.temperatures[1] = warm - 4 * KELVIN;
        EXPECT(Step(table, lake, slightlyCold).rowsApplied == 0);
        EXPECT(Step(table, lake, SameNeighbors(warm)).rowsApplied == 0);

        // a の書き方 + 帳簿: 湯気 6000 × 1/8 /秒 ÷ 60 = 12.5 → 12 か 13(乱数の丸め)。消えた量 = 帳簿へ出た量
        uint32_t total = 0;
        for (uint32_t noise = 0; noise < 64; ++noise) {
            const CrResult fade = Step(table, MakeCell(table, {{"steam", 6000}}, ROOM), SameNeighbors(ROOM),
                                       noise * 7919u);
            const uint32_t gone = 6000 - AmountOf(table, fade.cell, "steam");
            EXPECT(gone == 12 || gone == 13);
            EXPECT(fade.ledgerSpecies[0] == table.Id("steam") && fade.ledgerAmounts[0] == gone);
            total += gone;
        }
        EXPECT(total > 64 * 12 && total < 64 * 13);  // 平均で 12.5 に近い
    }

    void TestConditions(const BakedTable& table) {
        // 燃える: 酸素の不足 ≤ 54000 の時だけ。b 3000 /秒 → 50 / 刻み。灰 64/256 → 12・煙 50・不足 +50・熱 6000 × 50 ÷ 60000 = 5
        const uint32_t hot = 700 * KELVIN;
        const CrResult burn = Step(table, MakeCell(table, {{"wood", 30000}, {"o2_deficit", 50000}}, hot),
                                   SameNeighbors(hot));
        EXPECT(AmountOf(table, burn.cell, "wood") == 29950);
        EXPECT(AmountOf(table, burn.cell, "ash") == 12);
        EXPECT(AmountOf(table, burn.cell, "smoke") == 50);
        EXPECT(AmountOf(table, burn.cell, "o2_deficit") == 50050);
        EXPECT(burn.cell.temperature == hot + 5);

        const CrResult smothered = Step(table, MakeCell(table, {{"wood", 30000}, {"o2_deficit", 55000}}, hot),
                                        SameNeighbors(hot));
        EXPECT(smothered.rowsApplied == 0);

        // 浸食: 液体の面の速さ ≥ 1 m/s の時だけ。b 1200 /秒 → 砂 −20・水 −20・濁り +40
        CrCell bed = MakeCell(table, {{"sand", 30000}, {"water", 30000}}, ROOM);
        bed.liquidSpeedBits = SPEED_ONE;
        const CrResult erode = Step(table, bed, SameNeighbors(ROOM));
        EXPECT(AmountOf(table, erode.cell, "sand") == 29980 && AmountOf(table, erode.cell, "water") == 29980);
        EXPECT(AmountOf(table, erode.cell, "murk") == 40);
        bed.liquidSpeedBits = 0x3A00;  // 0.75 m/s: 浸食も積もるも起きない(v2 < 速さ < v1)
        EXPECT(Step(table, bed, SameNeighbors(ROOM)).rowsApplied == 0);
    }

    // 取り合い: 同じ入る物を 2 行が望み、和が足りなければ同じ比で縮める(行の名前の順に依らない)
    void TestContention() {
        const auto make = [](const char* first, const char* second) {
            TableDefinition table;
            table.species = {Species("x", Phase::Gas), Species("y", Phase::Gas), Species("z", Phase::Gas)};
            table.rows = {{.name = first, .inputs = {Term("x")}, .outputs = {Term("y")}, .rateB = 60000},
                          {.name = second, .inputs = {Term("x")}, .outputs = {Term("z")}, .rateB = 60000}};
            return BakeOrStop(table);
        };

        for (const auto& names : {std::pair{"a", "b"}, std::pair{"b", "a"}}) {
            const BakedTable table = make(names.first, names.second);
            const CrResult result = Step(table, MakeCell(table, {{"x", 500}}, ROOM), SameNeighbors(ROOM));
            EXPECT(AmountOf(table, result.cell, "x") == 0);
            EXPECT(AmountOf(table, result.cell, "y") == 250 && AmountOf(table, result.cell, "z") == 250);
        }
    }

    // --- 2. 溢れ ---
    void TestEviction(const BakedTable& table) {
        // 枠 8 つが気体で満ち、気体 8 → 固い物(9 種目)。一番少ない気体(3000 が 2 つ → ID の大きい gas_6)が箱へ
        const CrCell full = MakeCell(table,
                                     {{"gas_1", 9000},
                                      {"gas_2", 8000},
                                      {"gas_3", 7000},
                                      {"gas_4", 3000},
                                      {"gas_5", 5000},
                                      {"gas_6", 3000},
                                      {"gas_7", 6000},
                                      {"gas_8", 10000}},
                                     ROOM);
        const CrResult result = Step(table, full, SameNeighbors(ROOM));
        EXPECT(result.evicted == 1);
        EXPECT(result.box.species == table.Id("gas_6") && result.box.amount == 3000);
        EXPECT(AmountOf(table, result.cell, "gas_6") == 0);
        EXPECT(AmountOf(table, result.cell, "rock") == 100 && AmountOf(table, result.cell, "gas_8") == 9900);

        // 箱が埋まっていれば行は待つ(何も変わらない)
        const CrBox busy{.species = table.Id("gas_1"), .amount = 1, .face = CR_NO_FACE};
        const CrResult waited = CrStepCell(table.View(), full, SameNeighbors(ROOM), busy, 1);
        EXPECT(waited.rowsWaited == 1 && waited.rowsApplied == 0);
        EXPECT(AmountOf(table, waited.cell, "gas_8") == 10000);
    }

    // 4³ の格子: 反応で 9 種目 → 箱 → 決まった面の順で隣へ。物質ごとの和(セル + 箱)はビット単位で同じ
    struct Grid {
        static constexpr int SIZE = 4;
        std::vector<CrCell> cells;
        std::vector<CrBox> boxes;
        uint32_t evictions = 0;
        uint32_t pushes = 0;
        uint32_t waits = 0;
    };

    int CellIndex(int x, int y, int z) {
        return (z * Grid::SIZE + y) * Grid::SIZE + x;
    }

    int NeighborIndex(int index, uint32_t face) {
        const int offsets[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0}, {0, -1, 0}, {0, 0, -1}};
        const int x = index % Grid::SIZE + offsets[face][0];
        const int y = (index / Grid::SIZE) % Grid::SIZE + offsets[face][1];
        const int z = index / (Grid::SIZE * Grid::SIZE) + offsets[face][2];
        const bool inside = x >= 0 && y >= 0 && z >= 0 && x < Grid::SIZE && y < Grid::SIZE && z < Grid::SIZE;
        return inside ? CellIndex(x, y, z) : -1;
    }

    Grid MakeGrid(const BakedTable& table) {
        Grid grid;
        for (int index = 0; index < Grid::SIZE * Grid::SIZE * Grid::SIZE; ++index) {
            const uint32_t hash = CrMix(static_cast<uint32_t>(index) * 2654435761u);
            const uint32_t missing = (index % 3 == 0) ? 1 + hash % 7 : 0;  // 3 つに 1 つは空きの枠が 1 つ
            std::vector<std::pair<std::string, uint32_t>> contents{{"gas_8", 1500 + hash % 1000}};
            for (uint32_t gas = 1; gas <= 7; ++gas) {
                if (gas != missing)
                    contents.push_back({std::format("gas_{}", gas), 1000 + CrMix(hash + gas) % 4000});
            }
            grid.cells.push_back(MakeCell(table, contents, ROOM));
            grid.boxes.push_back(EmptyBox());
        }

        return grid;
    }

    CrSixCells SixCells(const Grid& grid, int index) {
        CrSixCells six{};
        for (uint32_t face = 0; face < 6; ++face) {
            const int neighbor = NeighborIndex(index, face);
            if (neighbor >= 0) {
                six.cells[face] = grid.cells[neighbor];
                six.presentMask |= 1u << face;
            }
        }

        return six;
    }

    CrSixBoxes SixBoxes(const Grid& grid, int index) {
        CrSixBoxes six{};
        for (uint32_t face = 0; face < 6; ++face) {
            const int neighbor = NeighborIndex(index, face);
            six.boxes[face] = neighbor >= 0 ? grid.boxes[neighbor] : EmptyBox();
        }

        return six;
    }

    void TickGrid(const BakedTable& table, Grid& grid, uint32_t tick) {
        const int count = static_cast<int>(grid.cells.size());

        // ④ 反応(刻みの初めの値から)
        const Grid start = grid;
        for (int index = 0; index < count; ++index) {
            CrNeighbors neighbors = SameNeighbors(ROOM);
            for (uint32_t face = 0; face < 6; ++face) {
                const int neighbor = NeighborIndex(index, face);
                neighbors.fills[face] = neighbor >= 0 ? CrFill(table.View(), start.cells[neighbor]) : 0;
            }
            const CrResult result = CrStepCell(table.View(), start.cells[index], neighbors, start.boxes[index],
                                               CrMix(static_cast<uint32_t>(index) ^ (tick * 0x632BE5ABu)));
            grid.cells[index] = result.cell;
            grid.boxes[index] = result.box;
            grid.evictions += result.evicted;
            grid.waits += result.rowsWaited;
        }

        // ② 送る側が面を選ぶ → ③ 受ける側の印 → ④ 足す・空ける(どれも前の段の値から)
        for (int index = 0; index < count; ++index)
            grid.boxes[index].face = CrBoxChooseFace(table.View(), grid.boxes[index], SixCells(grid, index));

        std::vector<uint32_t> accepted(count);
        for (int index = 0; index < count; ++index)
            accepted[index] = CrBoxAccept(grid.cells[index], SixBoxes(grid, index));

        const Grid sent = grid;
        for (int index = 0; index < count; ++index) {
            grid.cells[index] = CrBoxReceive(sent.cells[index], SixBoxes(sent, index), accepted[index]);
            const CrBox box = sent.boxes[index];
            if (box.species == 0 || box.face == CR_NO_FACE)
                continue;

            const int target = NeighborIndex(index, box.face);
            if (target >= 0 && ((accepted[target] >> CrOppositeFace(box.face)) & 1u) != 0) {
                grid.boxes[index] = EmptyBox();
                ++grid.pushes;
            }
        }
    }

    std::map<uint32_t, uint64_t> Totals(const Grid& grid) {
        std::map<uint32_t, uint64_t> totals;
        for (const CrCell& cell : grid.cells) {
            for (uint32_t slot = 0; slot < CR_SLOTS; ++slot)
                totals[cell.ids[slot]] += cell.amounts[slot];
        }
        for (const CrBox& box : grid.boxes)
            totals[box.species] += box.amount;
        totals.erase(0);
        return totals;
    }

    void TestOverflowGrid(const BakedTable& table) {
        Grid grid = MakeGrid(table);
        const std::map<uint32_t, uint64_t> before = Totals(grid);
        for (uint32_t tick = 0; tick < 40; ++tick)
            TickGrid(table, grid, tick);

        std::map<uint32_t, uint64_t> after = Totals(grid);
        const uint32_t gas8 = table.Id("gas_8");
        const uint32_t rock = table.Id("rock");
        bool gasesSame = true;
        for (uint32_t gas = 1; gas <= 7; ++gas) {
            const uint32_t id = table.Id(std::format("gas_{}", gas));
            gasesSame = gasesSame && before.at(id) == after[id];
        }
        EXPECT(gasesSame);
        EXPECT(before.at(gas8) == after[gas8] + after[rock]);
        EXPECT(grid.evictions > 0 && grid.pushes > 0);

        bool sorted = true;
        for (const CrCell& cell : grid.cells) {
            for (uint32_t slot = 0; slot + 1 < CR_SLOTS; ++slot)
                sorted = sorted &&
                         (cell.ids[slot + 1] == 0 || (cell.ids[slot] != 0 && cell.ids[slot] < cell.ids[slot + 1]));
        }
        EXPECT(sorted);

        uint32_t left = 0;
        for (const CrBox& box : grid.boxes)
            left += box.species != 0 ? 1 : 0;
        std::printf(
            "溢れの格子(4³・40 刻み): 箱へ移した %u・隣へ押し出した %u・待った行 %u・残った箱 %u・"
            "気体 7 種の和と 気体 8 + 固い物 の和はビット単位で同じ\n",
            grid.evictions, grid.pushes, grid.waits, left);

        Grid again = MakeGrid(table);
        for (uint32_t tick = 0; tick < 40; ++tick)
            TickGrid(table, again, tick);
        bool same = true;
        for (size_t index = 0; index < grid.cells.size(); ++index)
            same = same && std::memcmp(&grid.cells[index], &again.cells[index], sizeof(CrCell)) == 0;
        EXPECT(same);  // 同じ入力で同じ結果
    }

    // --- 3. 網羅の検査 ---
    uint32_t CountFindings(const std::vector<Finding>& findings, uint32_t check, Severity severity) {
        return static_cast<uint32_t>(rng::count_if(
            findings, [&](const Finding& finding) { return finding.check == check && finding.severity == severity; }));
    }

    std::vector<Finding> FindingsOf(const TableDefinition& table) {
        auto baked = Bake(table);
        return baked ? baked->findings : baked.error();
    }

    void TestCoverageChecks() {
        const std::vector<Finding> clean = FindingsOf(MakeTestTable());
        EXPECT(rng::none_of(clean, [](const Finding& finding) { return finding.severity == Severity::Error; }));
        EXPECT(CountFindings(clean, 1, Severity::Warning) == 1);  // 物の口がまだ無い
        EXPECT(CountFindings(clean, 3, Severity::Warning) == 0 && CountFindings(clean, 4, Severity::Warning) == 0);

        TableDefinition noLook = MakeTestTable();
        noLook.species[9].look = {};                    // smoke: 見え方を書いていない
        Hide(noLook.species[10], sim::SeenBy::Itself);  // steam: 見えないのに何で見えるかが無い
        EXPECT(CountFindings(FindingsOf(noLook), 2, Severity::Error) == 2);

        // 何で見えるかの決まりが効く(T-1451): 炎 = 入る物か相手になる行がある・行 = それ自体が見える物を出す行がある・陽炎 = いつも
        TableDefinition seen = MakeTestTable();
        Hide(seen.species[5], sim::SeenBy::Flame);     // o2_deficit: 燃える行の相手
        Hide(seen.species[9], sim::SeenBy::Reaction);  // smoke: 押されて fuel_gas(見える)になる
        Hide(seen.species[6], sim::SeenBy::HeatHaze);  // push_x: 決まりは効くが、押す物質がそれ自体では見えない
        const std::vector<Finding> seenFindings = FindingsOf(seen);
        EXPECT(CountFindings(seenFindings, 2, Severity::Error) == 0);
        EXPECT(CountFindings(seenFindings, 2, Severity::Warning) == 1);

        TableDefinition unseen = MakeTestTable();
        Hide(unseen.species[1], sim::SeenBy::Flame);      // fuel_gas: 入る物になる行が無い(燃えない)
        Hide(unseen.species[10], sim::SeenBy::Reaction);  // steam: 行は帳簿へ消えるだけ
        EXPECT(CountFindings(FindingsOf(unseen), 2, Severity::Error) == 2);

        TableDefinition noLiquid = MakeTestTable();
        std::erase_if(noLiquid.rows, [](const RowDefinition& row) { return row.name == "push_water"; });
        const std::vector<Finding> missing = FindingsOf(noLiquid);
        EXPECT(CountFindings(missing, 1, Severity::Error) == 2);  // × 液体・× 温度
        EXPECT(rng::any_of(missing, [](const Finding& finding) { return finding.text.contains("液体"); }));

        TableDefinition grows = MakeTestTable();
        grows.rows.push_back({.name = "grow", .inputs = {Term("steam")}, .outputs = {Term("rock", 512)}, .rateB = 10});
        EXPECT(CountFindings(FindingsOf(grows), 3, Severity::Warning) == 1);  // 空きが要る(満ちたセルでは待つ)

        TableDefinition flicker = MakeTestTable();
        flicker.rows[1].highTemperature = MELT;  // 固まる ≤ 273.15 K・溶ける ≥ 273.15 K
        EXPECT(CountFindings(FindingsOf(flicker), 3, Severity::Warning) == 1);
        EXPECT(CountFindings(FindingsOf(flicker), 3, Severity::Error) == 0);

        TableDefinition crowded = MakeTestTable();
        crowded.cellSets.push_back(
            {"crowded", {"gas_1", "gas_2", "gas_3", "gas_4", "gas_5", "gas_6", "gas_7", "gas_8"}});
        EXPECT(CountFindings(FindingsOf(crowded), 4, Severity::Warning) >= 1);  // gas_8 → rock で 9 種目

        TableDefinition unknown = MakeTestTable();
        unknown.rows[0].outputs.push_back(Term("nothing"));
        EXPECT(CountFindings(FindingsOf(unknown), 0, Severity::Error) == 1);
    }

    // --- 4. 今のパッケージを新しい行の形に写して検査を流す ---
    // 写し方(試作。値の意味は近似で、作り手の値ではない):
    //   物質: 相はそのまま(ばらける固体は粒)。基準の大気の成分(酸素を除く)は持たない(空気は残り)。酸素は「酸素の不足」に替える。
    //         見え方と押す物質の印はパッケージの look・pushed(T-1451)を描画と同じ形にベイクして(sim::BakeSpeciesLook)写す
    //   行: 反応物 → 入る物(酸素は消して、出る物「酸素の不足」と相手の条件 ≤ 0.9 に)。両辺に居る物(触媒)は、入る物が 2 を超える時だけ相手の条件へ。
    //       係数は体積の割合(凝縮相 = モル体積 ÷ セル 0.125 m³・気体 = 300 K・1 気圧で 0.0246 m³/mol)で、入る物 1 を 256 に揃える
    //       (65535 を超えれば行ごと縮める)。温度: Arrhenius は k ≥ 0.01 /秒 から k ≥ 1 /秒 で満ちる(濃さの次数は 1 と置く)・
    //       釣り合いの規則は T_eq で前向きと逆向きの 2 行。速さ a = 全部/秒・熱は写さない
    //   置かれうる組: 材料のひな形と世界の初めの領域の中身
    constexpr double CELL_VOLUME_M3 = 0.125;
    constexpr double GAS_MOLAR_VOLUME_M3 = 0.0246;

    struct PackageView {
        const sim::ReactionTableDefinition* definition = nullptr;
        std::set<std::string> baseAir;
        std::map<std::string, const sim::SpeciesDefinition*> species;
    };

    std::string NewName(const std::string& name) {
        return name == "oxygen" ? "oxygen_deficit" : name;
    }

    double AmountPerMole(const PackageView& view, const std::string& name) {
        if (name == "oxygen")
            return GAS_MOLAR_VOLUME_M3 / CELL_VOLUME_M3 * CR_FULL;

        const sim::SpeciesDefinition& species = *view.species.at(name);
        if (species.phase == sim::SpeciesPhase::Gas)
            return GAS_MOLAR_VOLUME_M3 / CELL_VOLUME_M3 * CR_FULL;
        if (species.density == 0)
            return 0;

        double massMg = 0;
        for (const sim::ElementCount& count : species.composition) {
            for (const sim::ElementDefinition& element : view.definition->elements) {
                if (element.name == count.element)
                    massMg += static_cast<double>(element.atomicMass) * count.count;
            }
        }

        return massMg * 1.0e-6 / species.density / CELL_VOLUME_M3 * CR_FULL;
    }

    double Arrhenius(const sim::ArrheniusRate& rate, double kelvin) {
        const double factor = static_cast<double>(rate.preExponentialMantissa) *
                              std::pow(10.0, rate.preExponentialExponent10);
        return factor * std::exp(-static_cast<double>(rate.activationEnergy) / (8.314462618 * kelvin));
    }

    uint32_t KelvinWhere(const sim::ArrheniusRate& rate, double perSecond) {
        for (uint32_t kelvin = 1; kelvin < 4096; ++kelvin) {
            if (Arrhenius(rate, kelvin) >= perSecond)
                return kelvin;
        }
        return 4095;
    }

    RowDefinition ConvertRule(const PackageView& view, const sim::RuleDefinition& rule, bool reverse) {
        const std::vector<sim::RuleTerm>& reactants = reverse ? rule.products : rule.reactants;
        const std::vector<sim::RuleTerm>& products = reverse ? rule.reactants : rule.products;
        RowDefinition row{.name = reverse ? rule.name + std::string(sim::REVERSE_RULE_SUFFIX) : rule.name};
        std::set<std::string> catalysts;
        for (const sim::RuleTerm& term : reactants) {
            if (rng::any_of(products, [&](const sim::RuleTerm& p) { return p.species == term.species; }))
                catalysts.insert(term.species);
        }

        // 係数(体積の割合)
        std::vector<std::pair<TermDefinition, double>> inputs;
        std::vector<std::pair<TermDefinition, double>> outputs;
        const auto plain = rng::count_if(reactants, [](const sim::RuleTerm& term) { return term.species != "oxygen"; });
        for (const sim::RuleTerm& term : reactants) {
            const double volume = term.coefficient * AmountPerMole(view, term.species);
            if (term.species == "oxygen") {
                outputs.push_back({Term("oxygen_deficit"), volume});
                row.partner = "oxygen_deficit";
                row.partnerMax = CR_FULL * 9 / 10;
            } else if (!catalysts.contains(term.species) || plain <= 2) {
                inputs.push_back({Term(term.species), volume});
            } else if (row.partner.empty()) {
                row.partner = NewName(term.species);
                row.partnerMin = 1;
            } else {
                inputs.push_back(
                    {Term(term.species), volume});  // 相手の条件が埋まっている = 入る物が 3 つ(形の誤りになる)
            }
        }
        for (const sim::RuleTerm& term : products) {
            const bool keptAsInput = rng::any_of(
                inputs, [&](const auto& input) { return input.first.species == term.species; });
            if (catalysts.contains(term.species) && !keptAsInput)
                continue;
            if (!view.baseAir.contains(term.species))
                outputs.push_back({Term(NewName(term.species)), term.coefficient * AmountPerMole(view, term.species)});
        }

        // 入る物 1 を 256 に。一番小さい係数が 1 に届かなければ大きくし(気体 → 液体は体積が 1/1000 級)、65535 を超えれば縮める
        const double first = inputs.empty() ? 0 : inputs.front().second;
        double scale = first > 0 ? CR_COEF_ONE / first : 0;
        for (const auto& [term, volume] : inputs)
            scale = std::max(scale, volume > 0 ? 1.0 / volume : scale);
        for (const auto& [term, volume] : outputs)
            scale = std::max(scale, volume > 0 ? 1.0 / volume : scale);
        for (const auto& [term, volume] : inputs)
            scale = std::min(scale, volume > 0 ? 65535.0 / volume : scale);
        for (const auto& [term, volume] : outputs)
            scale = std::min(scale, volume > 0 ? 65535.0 / volume : scale);
        for (auto& [term, volume] : inputs) {
            term.coefficient = static_cast<uint32_t>(std::lround(volume * scale));
            row.inputs.push_back(term);
        }
        for (auto& [term, volume] : outputs) {
            term.coefficient = static_cast<uint32_t>(std::lround(volume * scale));
            row.outputs.push_back(term);
        }

        // 温度と速さ
        row.rateA = CR_RATE_A_ONE;
        if (rule.balance) {
            const uint32_t equilibrium = static_cast<uint32_t>(rule.balance->temperatureMilliKelvin * 16 / 1000);
            const bool forwardWarms = rule.balance->enthalpy > 0;  // 吸熱の向きは温めると進む
            const bool warmSide = reverse ? !forwardWarms : forwardWarms;
            (warmSide ? row.lowTemperature : row.highTemperature) = equilibrium;
        } else {
            row.lowTemperature = KelvinWhere(rule.rate, 0.01) * 16;
            row.fullTemperature = std::min<uint32_t>(KelvinWhere(rule.rate, 1.0) * 16, 65535);
            if (row.fullTemperature <= row.lowTemperature)
                row.fullTemperature = 0;
        }

        return row;
    }

    TableDefinition ConvertPackage(const sim::ReactionTableDefinition& definition) {
        PackageView view{.definition = &definition};
        for (const sim::AtmospherePointDefinition& point : definition.atmosphere.points) {
            for (const sim::AtmosphereFractionDefinition& fraction : point.fractions) {
                if (fraction.species != "oxygen" &&
                    fraction.partsPerMillion >= 1000)  // 窒素・アルゴン(二酸化炭素は成分)
                    view.baseAir.insert(fraction.species);
            }
        }
        for (const sim::SpeciesDefinition& species : definition.species)
            view.species[species.name] = &species;

        TableDefinition table;
        for (const sim::SpeciesDefinition& species : definition.species) {
            if (view.baseAir.contains(species.name))
                continue;

            Phase phase = Phase::Gas;
            if (species.phase == sim::SpeciesPhase::Liquid)
                phase = Phase::Liquid;
            if (species.phase == sim::SpeciesPhase::Solid)
                phase = species.transport.solidMotion == sim::SolidMotion::Loose ? Phase::Granular : Phase::Solid;
            table.species.push_back({.name = NewName(species.name),
                                     .phase = phase,
                                     .pushed = species.pushed,
                                     .look = sim::BakeSpeciesLook(species)});
        }

        for (const sim::RuleDefinition& rule : definition.rules) {
            table.rows.push_back(ConvertRule(view, rule, false));
            if (rule.balance)
                table.rows.push_back(ConvertRule(view, rule, true));
        }

        for (const sim::CouplingDefinition& coupling : definition.couplings) {
            const auto name = [](const sim::CouplingQuantityDefinition& quantity) {
                return quantity.kind == sim::CouplingQuantityKind::Heat ? std::string("heat")
                                                                        : NewName(quantity.species);
            };
            if (coupling.form == sim::CouplingForm::Drag)
                table.drags.push_back({name(coupling.driver), name(coupling.driven)});
        }

        const auto addSet = [&](const std::string& name, const auto& contents) {
            CellSetDefinition set{.name = name};
            for (const auto& amount : contents) {
                if (!view.baseAir.contains(amount.species) && amount.species != "oxygen")
                    set.species.push_back(NewName(amount.species));
            }
            table.cellSets.push_back(std::move(set));
        };
        for (const sim::MaterialDefinition& material : definition.templates.materials)
            addSet("ひな形 " + material.key, material.contents);
        for (const sim::WorldCellRegionDefinition& region : definition.worldLayout.cellRegions)
            addSet("領域 " + region.name, region.contents);

        return table;
    }

    // 数は表 1 枚で出す(値は直さない)。検査 ①・② が本物の表で効くこと(空振り・全部誤りでない。T-1451)だけ合否に入れる
    void ReportPackage() {
        const TableDefinition table = ConvertPackage(sim::MakeCombustionTestTable());
        const std::vector<Finding> findings = FindingsOf(table);
        std::printf("\n今のパッケージ combustion_test(物質 %zu・行 %zu・置かれうる組 %zu)\n", table.species.size(),
                    table.rows.size(), table.cellSets.size());
        for (const std::string& line : ReportTable(findings))
            std::printf("%s\n", line.c_str());
        for (const Finding& finding : findings)
            std::printf("  [%s %u] %s\n", finding.severity == Severity::Error ? "誤り" : "注意", finding.check,
                        finding.text.c_str());

        // ① 押す物質の印が届いて調べている(印の無い表の注意が出ない)・② 全部の物質に見え方があり、決まりが効く
        EXPECT(rng::count_if(table.species, [](const SpeciesDefinition& species) { return species.pushed; }) == 1);
        EXPECT(
            rng::none_of(findings, [](const Finding& finding) { return finding.text.contains("印のある物質が無い"); }));
        EXPECT(rng::any_of(
            findings, [](const Finding& finding) { return finding.check == 1 && finding.text.contains("mana_test"); }));
        EXPECT(CountFindings(findings, 2, Severity::Error) == 0 && CountFindings(findings, 2, Severity::Warning) == 0);
    }

}  // namespace

int main() {
    const BakedTable table = BakeOrStop(MakeTestTable());
    TestPhaseChange(table);
    TestRatesAndLedger(table);
    TestConditions(table);
    TestContention();
    TestEviction(table);
    TestOverflowGrid(table);
    TestCoverageChecks();
    ReportPackage();

    if (failureCount != 0) {
        std::printf("cell_rows_test: %d 件が合わない\n", failureCount);
        return 1;
    }

    std::printf("cell_rows_test: OK\n");
    return 0;
}
