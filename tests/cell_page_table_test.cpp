// cell_page_table_test.cpp — GpuWorld の真実の置き場をページへ移す段 2(T-1652・ADR-0648)の CPU の試験:
//   1. レベルごとのページの表の並び(common/cell_page_table.hlsli)が液体の pageOf(liquid_pressure.hlsli)と同じ番地の決まり・
//      表の入り口の種類(ページ = プールの番号そのまま・一様・覆われた・無い = LQ_NONE と同じ値)・一様の値は 1 セルの 48 B
//   2. 入口の直し(CellUnitsFromMicromoles): µmol → 体積の単位が double の参照と ±1 の内・レベルを 1 つ粗くすると 1/8・密度の無い凝縮相は無し
//      温度 mK → 1/16 K
//   3. 初めの世界の像(BuildGpuWorldPages): lab_fill の箱は全部一様(1 スロットを共有)/ 組み立ての箱(空気 + 木の塊)は木のページだけプール・
//      全部の箱のセルの 48 B が木のセルを独立に詰めた値と同じ・器の見出しは使うスロットだけ CP_FLAG_IN_USE・p' の基準は 0・
//      レベル 1 以上は覆われた・置き場を大きく決めると残りは 0
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "sim/gpu_world.h"
#include "sim/gpu_world_pages.h"
#include "world_pages_scene.h"

using namespace bicameral;
using namespace bicameral::cell_table;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Sim, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t SIDE = sim::LAB_BOX_EDGE * 2;
    constexpr uint32_t CELL_MM = sim::GpuWorld::CELL_SIZE_MM;

    // --- 1. 表の並び ---
    void CheckTableLayout() {
        // 液体の LevelPages = (pages + 2^L − 1) >> L・PageCoordIndex = x + X (z + Z y)
        Expect(CptLevelPagesAxis(5, 0) == 5 && CptLevelPagesAxis(5, 1) == 3 && CptLevelPagesAxis(5, 2) == 2 &&
                   CptLevelPagesAxis(5, 3) == 1,
               "レベルのページの数 = 切り上げの半分ずつ");
        Expect(CptPageCoordIndex(1, 2, 3, 4, 5) == 1 + (4 * (3 + (5 * 2))),
               "ページの位置 = x + X (z + Z y)(液体と同じ)");
        Expect(CptTableWords(4, 2, 4) == 4 + 32 + 4 + 1 + 1, "表の語の数 = 頭 4 + レベルごと");
        Expect(CptLevelStart(4, 2, 4, 0) == 4 && CptLevelStart(4, 2, 4, 1) == 36 && CptLevelStart(4, 2, 4, 3) == 41,
               "レベルの表の始まり");
        Expect(CptLocalIndex(1, 2, 3) == ((3 * 8) + 2) * 8 + 1, "ページの中のセルの番号(液体の LocalIndex と同じ)");
        Expect(CptMakePageEntry(12345) == 12345 && CptEntryIsPage(12345),
               "ページの入り口 = プールの番号そのまま(液体の pageOf と同じ)");
        Expect(CptEntryIsUniform(CptMakeUniformEntry(7)) && CptEntrySlot(CptMakeUniformEntry(7)) == 7, "一様の入り口");
        Expect(CPT_NONE == 0xFFFFFFFFu && !CptEntryIsPage(CPT_NONE) && !CptEntryIsPage(CPT_COVERED) &&
                   !CptEntryIsUniform(CPT_COVERED),
               "無い(= 液体の LQ_NONE)・覆われた は特別の種類");
        Expect(CPT_UNIFORM_WORDS * 4 == CELL_BYTES && CPT_UNIFORM_C == 24 && CPT_UNIFORM_E == 40,
               "一様の値 = 面 A〜E の 48 B");
        Expect(cell_page::CP_SIDE_GAS_PRESSURE_BASE == cell_page::CP_SIDE_SLOT_MAP + 2 &&
                   cell_page::CP_SIDE_WORDS == cell_page::CP_SIDE_GAS_PRESSURE_BASE + 1,
               "p' の基準は見出しの隣の密な並びの 1 語(D-768)");
    }

    // --- 2. 入口の直し ---
    void CheckUnits(const sim::BakedReactionTable& table) {
        const uint32_t nitrogen = table.SpeciesId("nitrogen");
        const uint64_t micromoles = sim::LabGasMicromoles(80000, test::PAGES_ROOM_MILLIKELVIN);
        const auto units = sim::CellUnitsFromMicromoles(table, nitrogen, micromoles, 0, CELL_MM);
        const double reference = static_cast<double>(micromoles) * 1e-6 *
                                 static_cast<double>(sim::GAS_REFERENCE_MOLAR_VOLUME_MM3) * 60000.0 /
                                 (500.0 * 500.0 * 500.0);
        Expect(units.has_value() && std::abs(static_cast<double>(*units) - reference) <= 1.0,
               "気体の µmol → 体積の単位が double の参照と ±1 の内");
        const auto coarse = sim::CellUnitsFromMicromoles(table, nitrogen, micromoles, 1, CELL_MM);
        Expect(coarse.has_value() && *coarse == *units / 8, "レベル 1 のセルの単位 = レベル 0 の 1/8(切り捨て)");
        Log(Channel::Sim, Level::Info, "cell_page_table_test: 窒素 {} µmol = {} 単位(参照 {:.2f})", micromoles,
            units.value_or(0), reference);

        uint32_t missing = 0;
        uint32_t condensed = 0;
        for (uint32_t species = 1; species < table.speciesNames.size(); ++species) {
            const bool gas = table.speciesPhase[species] == sim::SpeciesPhase::Gas;
            condensed += gas ? 0 : 1;
            const auto value = sim::CellUnitsFromMicromoles(table, species, 1000000, 0, CELL_MM);
            missing += value ? 0 : 1;
            Expect(value.has_value() == (gas || table.speciesMolarVolume[species] != 0),
                   "密度の無い凝縮相だけが直せない");
        }

        Log(Channel::Sim, Level::Info, "cell_page_table_test: 試験の表の凝縮相 {} 種のうち密度の無いもの {} 種",
            condensed, missing);
        Expect(sim::CellTemperatureFromMilliKelvin(300000) == 4800 && sim::CellTemperatureFromMilliKelvin(-5) == 0 &&
                   sim::CellTemperatureFromMilliKelvin(5000000) == 65535 &&
                   sim::CellTemperatureFromMilliKelvin(62) == 0 && sim::CellTemperatureFromMilliKelvin(63) == 1,
               "温度 mK → 1/16 K(切り捨て・0〜65535)");
    }

    // 木のセル 1 つを独立に詰めた 48 B(物質 ID の昇順・量は CellUnitsFromMicromoles・温度は面 C の頭)
    std::array<uint32_t, CPT_UNIFORM_WORDS> ExpectedCell(const sim::BakedReactionTable& table,
                                                         const reaction::RxCell& cell) {
        std::vector<std::pair<uint32_t, uint64_t>> amounts;
        for (uint32_t i = 0; i < cell.speciesCount; ++i) {
            const auto units = sim::CellUnitsFromMicromoles(table, cell.species[i], cell.amounts[i], 0, CELL_MM);
            if (cell.species[i] != 0 && units && *units != 0)
                amounts.emplace_back(cell.species[i], std::min<uint64_t>(*units, 0xFFFF));
        }

        std::ranges::sort(amounts);
        std::array<uint8_t, CELL_BYTES> bytes{};
        for (size_t slot = 0; slot < amounts.size() && slot < 8; ++slot) {
            bytes.at(slot) = static_cast<uint8_t>(amounts[slot].first);
            bytes.at(8 + (slot * 2)) = static_cast<uint8_t>(amounts[slot].second & 0xFF);
            bytes.at(9 + (slot * 2)) = static_cast<uint8_t>(amounts[slot].second >> 8);
        }

        const uint32_t temperature = sim::CellTemperatureFromMilliKelvin(
            reaction::RxComputeThermal(table.View(), cell).temperature);
        bytes.at(24) = static_cast<uint8_t>(temperature & 0xFF);
        bytes.at(25) = static_cast<uint8_t>(temperature >> 8);

        std::array<uint32_t, CPT_UNIFORM_WORDS> words{};
        for (uint32_t word = 0; word < CPT_UNIFORM_WORDS; ++word) {
            for (uint32_t b = 0; b < 4; ++b)
                words.at(word) |= uint32_t{bytes.at((word * 4) + b)} << (b * 8);
        }

        return words;
    }

    // --- 3. 初めの世界の像 ---
    void CheckImage(const sim::BakedReactionTable& table, sim::GpuWorldStart start, std::string_view label) {
        const sim::GpuWorldOptions options{.shape = SHAPE, .start = start};
        const sim::MultiresNest nest = sim::MakeGpuWorldNest(table, options);
        const auto image = sim::BuildGpuWorldPages(nest, table, SHAPE, CELL_MM, {}, 0);
        Expect(image.has_value(), "像を作れる");
        if (!image)
            return;

        const bool layout = start == sim::GpuWorldStart::Layout;
        Expect(image->pages0 == std::array<uint32_t, 3>{2, 2, 2}, "レベル 0 のページ 2 × 2 × 2");
        Expect(image->usedPages == (layout ? 1u : 0u) && image->usedUniform == 1,
               "木のページだけプール・ほかは 1 つの一様の値");
        Expect(image->poolPages == 1 && image->uniformSlots == 1, "自動の大きさ = 使う数(1 以上)");

        // --- 箱の全部のセル ---
        uint32_t mismatches = 0;
        for (uint32_t z = 0; z < SIDE; ++z) {
            for (uint32_t y = 0; y < SIDE; ++y) {
                for (uint32_t x = 0; x < SIDE; ++x) {
                    const reaction::RxCell cell = sim::LabBoxCell(nest, lab::LabCellIndex(x, y, z), SHAPE);
                    mismatches += sim::GpuWorldPagesCell(*image, x, y, z) == ExpectedCell(table, cell) ? 0 : 1;
                }
            }
        }

        Expect(mismatches == 0, "箱の全部のセルの 48 B が木のセルを独立に詰めた値と同じ");

        // --- 表: レベル 0 の入り口・レベル 1 以上は覆われた ---
        const uint32_t level0 = image->table.at(0);
        const uint32_t woodEntry = image->table.at(level0 + CptPageCoordIndex(0, 0, 0, 2, 2));
        Expect(layout ? (CptEntryIsPage(woodEntry) && CptEntrySlot(woodEntry) == 0) : CptEntryIsUniform(woodEntry),
               "ページ (0, 0, 0) の入り口");
        bool coarseCovered = true;
        for (uint32_t word = image->table.at(1); word < image->table.size(); ++word)
            coarseCovered = coarseCovered && image->table.at(word) == CPT_COVERED;

        Expect(coarseCovered, "レベル 1 以上は覆われた");

        // --- 器の見出し ---
        const uint32_t flags = image->side.at(cell_page::CpSideWord(0, cell_page::CP_H_FLAGS));
        Expect(flags == (layout ? cell_page::CP_FLAG_IN_USE : 0u), "使うスロットだけ CP_FLAG_IN_USE");
        Expect(image->side.at(cell_page::CpSideWord(0, cell_page::CP_SIDE_GAS_PRESSURE_BASE)) == 0, "p' の基準は 0");

        const sim::GpuWorldPagesStats& stats = image->stats;
        Log(Channel::Sim, Level::Info,
            "cell_page_table_test: {} 表 {} 語・プール {}・一様 {}・密度の無い物質のセル {}・0 単位に切れたセル "
            "{}・止めた {}・9 種以上 {}",
            label, image->table.size(), image->usedPages, image->usedUniform, stats.missingDensity,
            stats.truncatedToZero, stats.clamped, stats.tooManySpecies);

        // --- 大きさを決める ---
        sim::CellPageStoreSizes sizes;
        sizes.poolPages = 6;
        const auto large = sim::BuildGpuWorldPages(nest, table, SHAPE, CELL_MM, sizes, 3);
        const bool restZero = large && std::all_of(large->pool.begin() + (CELL_PAGE_BYTES / 4) * image->usedPages,
                                                   large->pool.end(), [](uint32_t w) { return w == 0; });
        Expect(large && large->poolPages == 6 && large->uniformSlots == 3 && restZero &&
                   large->side.size() == uint64_t{6} * cell_page::CP_SIDE_WORDS,
               "大きく決めた置き場の残りは 0");
    }

}  // namespace

int main() {
    CheckTableLayout();
    const auto table = test::MakeWorldPagesTable();
    Expect(table.has_value(), "組み立てつきの表を作れる");
    if (table) {
        CheckUnits(*table);
        CheckImage(*table, sim::GpuWorldStart::LabFill, "lab_fill");
        CheckImage(*table, sim::GpuWorldStart::Layout, "組み立て");
    }

    if (failureCount == 0)
        Log(Channel::Sim, Level::Info, "cell_page_table_test: OK");

    SingletonFinalizer::Finalize();
    return failureCount == 0 ? 0 : 1;
}
