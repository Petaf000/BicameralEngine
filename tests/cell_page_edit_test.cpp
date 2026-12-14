// cell_page_edit_test.cpp — GpuWorld の Pages の道の入口と出口(段 3 = T-1653・ADR-0654・common/cell_page_edit.hlsli)の CPU の試験:
//   1. 1 セルの式: 物質を ID の昇順に入れる・9 種目と u16 を超える量は断る・置き換え / 足す(温度は体積・量の重み)・
//      粗いセル(レベル 1)には覆ったレベル 0 のセルの数 ÷ 8 の割合で・つつくは 2700 K ÷ 8^レベル・付け替えは ID の昇順に並べ直す
//   2. 像の上の置く: 一様なページはプールの空きスロット(番号の小さい順)を使い始める・ledger(液体)は置いた単位 × 覆ったセルと一致・
//      粗いページ(レベル 1)に置くと ledger は (単位 ÷ 8 の切り捨て)× 8 だけ増える
//   3. 入口の直しの数え: 試験の表(燃焼 + 標準の物質)の密度の無い凝縮相の数と名前・気体の基準のモル体積(世界の基準の大気から)
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "common/cell_page_edit.hlsli"
#include "core/log.h"
#include "core/singleton.h"
#include "sim/gpu_world.h"
#include "sim/gpu_world_pages.h"
#include "sim/world_command.h"
#include "world_pages_scene.h"

using namespace bicameral;
using namespace bicameral::cell_page_edit;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Sim, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr int64_t CELL_MM = sim::GpuWorld::CELL_SIZE_MM;

    CpeCell MakeCell(std::array<uint32_t, 2> ids, std::array<uint32_t, 2> units, uint32_t temperature) {
        CpeCell cell{};
        CpeSlots slots{};
        slots.id[0] = ids[0];
        slots.id[1] = ids[1];
        slots.units[0] = units[0];
        slots.units[1] = units[1];
        return CpeWithTemperature(CpeWithSlots(cell, slots), temperature);
    }

    sim::CellEditPlace OnePlace(uint32_t species, uint32_t units, bool replace, uint32_t milliKelvin) {
        sim::CellEditPlace place{};
        place.valid = 1;
        place.mode = replace ? sim::CELL_EDIT_PLACE_MODE_REPLACE : sim::CELL_EDIT_PLACE_MODE_ADD;
        place.count = 1;
        place.temperature = milliKelvin;
        place.species[0] = species;
        place.amounts[0] = units;
        return place;
    }

    // --- 1. 1 セルの式 ---
    void CheckCell() {
        // 入れる位置・同じ物質は足す・断る
        CpeSlots slots = CpeUnpack(MakeCell({3, 9}, {100, 200}, 0));
        CpeSlotsResult added = CpeAddSpecies(slots, 5, 50);
        Expect(added.ok == 1 && added.slots.id[0] == 3 && added.slots.id[1] == 5 && added.slots.id[2] == 9 &&
                   added.slots.units[1] == 50 && added.slots.units[2] == 200,
               "物質を ID の昇順の位置へ入れる");
        added = CpeAddSpecies(added.slots, 9, 65335);
        Expect(added.ok == 1 && added.slots.units[2] == 65535, "同じ物質は足す(u16 の上限まで)");
        Expect(CpeAddSpecies(added.slots, 9, 1).ok == 0, "u16 を超える量は断る");
        CpeSlots full{};
        for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
            full.id[i] = 10 + i;
            full.units[i] = 1;
        }
        Expect(CpeAddSpecies(full, 2, 1).ok == 0, "9 種目は断る");

        // 置き換え(レベル 0): 前の物質は消え、温度は置く温度。足す: 温度は量の重み
        const CpeCell cell = MakeCell({3, 9}, {30000, 30000}, 300 * 16);
        CpePlaced placed = CpeApplyPlace(cell, OnePlace(5, 20000, true, 400000), 0, 1);
        CpeSlots after = CpeUnpack(placed.cell);
        Expect(placed.applied == 1 && after.id[0] == 5 && after.units[0] == 20000 && after.id[1] == 0 &&
                   CpeTemperature(placed.cell) == 400 * 16,
               "置き換えはセルの中身を材料にする");
        placed = CpeApplyPlace(cell, OnePlace(5, 20000, false, 400000), 0, 1);
        Expect(placed.applied == 1 && CpeTotalUnits(CpeUnpack(placed.cell)) == 80000 - 0 &&
                   CpeTemperature(placed.cell) == ((300 * 16 * 60000) + (400 * 16 * 20000)) / 80000,
               "足すは量の重みの温度");

        // 粗いセル(レベル 1・8 セルのうち 3 つを覆う)
        placed = CpeApplyPlace(cell, OnePlace(5, 16000, false, 300000), 1, 3);
        after = CpeUnpack(placed.cell);
        Expect(placed.applied == 1 && after.id[1] == 5 && after.units[1] == 6000, "粗いセルに足すのは 3/8");
        placed = CpeApplyPlace(cell, OnePlace(5, 16000, true, 300000), 1, 3);
        after = CpeUnpack(placed.cell);
        Expect(placed.applied == 1 && after.units[0] == 18750 && after.units[1] == 6000 && after.units[2] == 18750,
               "粗いセルの置き換えは今の量を 5/8 に縮めて材料を 3/8");
        Expect(CpeTemperature(CpePoke(cell, 1)) == (300 * 16) + (2700 * 16 / 8), "粗いセルのつつく熱は 1/8");
        Expect(CpeTemperature(CpePoke(MakeCell({3, 0}, {1, 0}, 65000), 0)) == CPE_TEMPERATURE_MAX,
               "つつく温度は上限で止まる");

        // 付け替え: ID を替えて昇順に並べ直す
        const std::array<uint32_t, 10> newIds = {0, 0, 0, 8, 0, 0, 0, 0, 0, 2};
        struct Remap {
            std::span<const uint32_t> ids;
            [[nodiscard]] uint32_t NewId(uint32_t oldId) const { return ids[oldId]; }
        };
        const CpeSlots remapped = CpeUnpack(CpeRemapCell(Remap{newIds}, cell));
        Expect(remapped.id[0] == 2 && remapped.id[1] == 8 && remapped.units[0] == 30000, "付け替えは昇順に並べ直す");

        // 温度の換算(sim::CellTemperatureFromMilliKelvin と同じ値)
        for (uint32_t milliKelvin : {0u, 62u, 63u, 125u, 299999u, 300000u, 4095937u, 4096000u, 6000000u}) {
            Expect(CpeTemperatureFromMilliKelvin(milliKelvin) == sim::CellTemperatureFromMilliKelvin(milliKelvin),
                   "温度の換算が CPU の入口の直しと同じ");
        }
    }

    uint32_t UsedSlots(const sim::GpuWorldPagesImage& image) {
        uint32_t used = 0;
        for (uint32_t slot = 0; slot < image.poolPages; ++slot) {
            used += (image.side.at(cell_page::CpSideWord(slot, cell_page::CP_H_FLAGS)) & cell_page::CP_FLAG_IN_USE) != 0
                        ? 1
                        : 0;
        }

        return used;
    }

    uint32_t FirstLiquid(const sim::BakedReactionTable& table) {
        for (uint32_t species = 1; species < table.speciesPhase.size(); ++species) {
            if (table.speciesPhase[species] == sim::SpeciesPhase::Liquid && table.speciesMolarVolume.at(species) != 0)
                return species;
        }

        return 0;
    }

    sim::Command PlaceCommand(const sim::BakedReactionTable& table, uint32_t species, std::array<uint32_t, 3> cell,
                              uint32_t halfWidthMm, const sim::GpuWorldOptions& options) {
        const sim::WorldPlace shape{.center = {.x = (cell[0] * CELL_MM) + (CELL_MM / 2),
                                               .y = (cell[1] * CELL_MM) + (CELL_MM / 2),
                                               .z = (cell[2] * CELL_MM) + (CELL_MM / 2)},
                                    .size1Mm = halfWidthMm,
                                    .size2Mm = halfWidthMm,
                                    .size3Mm = halfWidthMm,
                                    .kind = sim::WorldPlaceKind::Box,
                                    .replace = false};
        const std::array<sim::WorldPlaceAmount, 1> amounts = {
            {{.species = species,
              .micromolesPerCubicMeter = 500000000000000ULL / table.speciesMolarVolume.at(species)}}};
        const sim::Command world = sim::MakeWorldPlaceCommand(1, 0, shape, amounts);
        return sim::ToGpuWorldBoxCommand(world, options, table).value_or(sim::Command{});
    }

    // --- 2. 像の上の置く ---
    void CheckImage(const sim::BakedReactionTable& table) {
        sim::GpuWorldOptions options{.shape = SHAPE, .start = sim::GpuWorldStart::Layout};
        options.truth = sim::GpuWorldTruth::Pages;
        options.cellPages.poolPages = 4;
        const auto image = sim::BuildGpuWorldPages(sim::MakeGpuWorldNest(table, options), table, SHAPE,
                                                   sim::GpuWorld::CELL_SIZE_MM, options.cellPages, 0);
        const uint32_t liquid = FirstLiquid(table);
        Expect(image.has_value() && liquid != 0, "像と液体の物質がある");
        if (!image || liquid == 0)
            return;

        const auto units = sim::GpuWorldPlaceUnits(table, liquid, 500000000000000ULL / table.speciesMolarVolume[liquid],
                                                   sim::GpuWorld::CELL_SIZE_MM);
        Expect(units.has_value() && *units >= 29990 && *units <= 30000, "半分の濃さは約 30000 単位");
        const auto speciesCount = static_cast<uint32_t>(table.species.size());

        // 一様なページ(空気)に 3³ を足す: ページ (1, 1, 1) を使い始める・ledger = 単位 × 27
        sim::GpuWorldPagesImage edited = *image;
        const sim::Command box = PlaceCommand(table, liquid, {12, 12, 12}, CELL_MM, options);
        Expect(box.type == gpuworld::GW_COMMAND_TYPE_PLACE_PAGE_CELLS, "Pages の道の置くの型");
        Expect(sim::ApplyGpuWorldPagesCommand(edited, box, speciesCount), "置くを当てる");
        Expect(UsedSlots(edited) == UsedSlots(*image) + 1, "一様なページを 1 つ使い始める");
        Expect(sim::SummarizeGpuWorldPages(edited, table).liquidUnits == uint64_t{*units} * 27,
               "ledger が置いた量と一致");

        // ページの境目をまたぐ(7〜9)= 一様な 7 ページ。空きは 3 つ(プール 4)→ 3 つだけ使い始め、残りは当てない
        sim::GpuWorldPagesImage crossed = *image;
        Expect(sim::ApplyGpuWorldPagesCommand(crossed, PlaceCommand(table, liquid, {8, 8, 8}, CELL_MM, options),
                                              speciesCount),
               "境目をまたいで置く");
        Expect(UsedSlots(crossed) == 4, "プールが尽きるまで使い始める");

        // 粗いページ: レベル 0 のページ (1, 1, 1) を無しにして、レベル 1 のページ (0, 0, 0) をプールのスロット 3 に
        sim::GpuWorldPagesImage coarse = *image;
        const uint32_t start0 = coarse.table[0];
        const uint32_t start1 = coarse.table[1];
        coarse.table[start0 + CptPageCoordIndex(1, 1, 1, 2, 2)] = CPT_NONE;
        coarse.table[start1] = CptMakePageEntry(3);
        coarse.side.at(cell_page::CpSideWord(3, cell_page::CP_H_FLAGS)) = cell_page::CP_FLAG_IN_USE;
        const uint64_t before = sim::SummarizeGpuWorldPages(coarse, table).liquidUnits;
        Expect(
            sim::ApplyGpuWorldPagesCommand(coarse, PlaceCommand(table, liquid, {12, 12, 12}, 0, options), speciesCount),
            "粗いページに置く");
        Expect(sim::SummarizeGpuWorldPages(coarse, table).liquidUnits == before + ((uint64_t{*units} >> 3) << 3),
               "粗いセルの 1/8 を覆うと ledger は (単位 ÷ 8)× 8 増える");
        const auto view = sim::GpuWorldPagesViewCell(coarse, table, 12, 12, 12, {liquid, 0, 0});
        Expect(view[1] == (*units >> 3), "見る体積は粗いセルの量(体積の割合)");
    }

    // --- 3. 入口の直しの数え ---
    void CheckDensityCount(const sim::BakedReactionTable& table) {
        const std::vector<std::string> missing = sim::SpeciesWithoutDensity(table);
        std::string names;
        for (const std::string& name : missing)
            names += (names.empty() ? "" : "・") + name;

        uint32_t condensed = 0;
        for (sim::SpeciesPhase phase : table.speciesPhase)
            condensed += phase != sim::SpeciesPhase::Gas ? 1 : 0;

        Log(Channel::Sim, Level::Info,
            "cell_page_edit_test: 試験の表(燃焼 + 標準)の凝縮相 {} 種のうち密度の無いもの {} "
            "種({})・気体の基準のモル体積 {} mm³/mol"
            "(基準の大気 {})",
            condensed, missing.size(), names, sim::GasReferenceMolarVolume(table),
            table.atmosphere.Empty() ? "無し = 298.15 K・101325 Pa" : "あり");
        Expect(sim::GasReferenceMolarVolume(table) > 20000000 && sim::GasReferenceMolarVolume(table) < 30000000,
               "気体の基準のモル体積が地上の空気の桁");
    }

}  // namespace

int main() {
    CheckCell();
    const auto table = test::MakeWorldPagesTable();
    Expect(table.has_value(), "組み立てつきの表を作れる");
    if (table) {
        CheckImage(*table);
        CheckDensityCount(*table);
    }

    if (failureCount == 0)
        Log(Channel::Sim, Level::Info, "cell_page_edit_test: OK");

    SingletonFinalizer::Finalize();
    return failureCount == 0 ? 0 : 1;
}
