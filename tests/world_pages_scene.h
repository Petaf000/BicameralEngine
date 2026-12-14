// world_pages_scene.h — ページの道の像の試験(cell_page_table_test・gpu_world_pages_test。T-1652)が使う場面:
// 燃焼の試験の表に、世界いっぱいの空気(酸素・窒素)と木の塊(4³)の組み立てを足した表。箱(根 2 × 2 × 2 = 16³)の初めの世界を
// GpuWorldStart::Layout で作ると、木の塊のあるページ (0, 0, 0) は一様でなく(プール)・空気だけの 7 ページは一様の値(1 つを共有)になる。
#pragma once

#include <algorithm>
#include <expected>
#include <string>
#include <vector>

#include "reaction_test_table.h"
#include "sim/lab_box.h"
#include "sim/reaction_table.h"
#include "sim/world_layout.h"

namespace bicameral::test {

    inline constexpr uint32_t PAGES_ROOM_MILLIKELVIN = 300000;
    inline constexpr uint32_t PAGES_WOOD_LOW = 2;  // 木の塊(2〜5 の 4³ = ページ (0, 0, 0) の中だけ)
    inline constexpr uint32_t PAGES_WOOD_EDGE = 4;

    // 組み立てつきの表の定義(箱は根 2 × 2 × 2 を世界の原点に置く)。conductivityBoost = 全部の物質の伝導率の倍率
    // (温度の伝導の試験 = T-1654。0.5 m のセルの現実の値では 1 ティックの温度の変わりが 1/16 K に届かない)
    inline std::expected<sim::ReactionTableDefinition, std::string> MakeWorldPagesDefinition(
        uint32_t conductivityBoost = 1) {
        sim::ReactionTableDefinition definition = sim::MakeCombustionTestTable();
        for (sim::SpeciesDefinition& species : definition.species)
            species.thermalConductivity *= conductivityBoost;

        const auto plain = sim::BakeReactionTable(definition);
        if (!plain)
            return std::unexpected("表を作れない");

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(*plain);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        std::vector<sim::WorldCellAmount> woodContents;
        for (const sim::SpeciesAmount& entry : wood->contents)
            woodContents.push_back({.species = plain->speciesNames[entry.species], .micromoles = entry.amount});

        const uint64_t oxygenAmount = sim::LabGasMicromoles(21000, PAGES_ROOM_MILLIKELVIN);
        const uint64_t nitrogenAmount = sim::LabGasMicromoles(80000, PAGES_ROOM_MILLIKELVIN);
        definition.worldLayout.cellRegions = {{.name = "air",
                                               .layer = 0,
                                               .wholeWorld = true,
                                               .contents = {{.species = "oxygen", .micromoles = oxygenAmount},
                                                            {.species = "nitrogen", .micromoles = nitrogenAmount}},
                                               .temperatureMilliKelvin = PAGES_ROOM_MILLIKELVIN},
                                              {.name = "wood",
                                               .layer = 1,
                                               .wholeWorld = false,
                                               .minCell = {PAGES_WOOD_LOW, PAGES_WOOD_LOW, PAGES_WOOD_LOW},
                                               .sizeCells = {PAGES_WOOD_EDGE, PAGES_WOOD_EDGE, PAGES_WOOD_EDGE},
                                               .contents = woodContents,
                                               .temperatureMilliKelvin = PAGES_ROOM_MILLIKELVIN}};
        return definition;
    }

    inline std::expected<sim::BakedReactionTable, std::string> MakeWorldPagesTable(uint32_t conductivityBoost = 1) {
        auto definition = MakeWorldPagesDefinition(conductivityBoost);
        if (!definition)
            return std::unexpected(definition.error());

        return sim::BakeReactionTable(*definition);
    }

    // 同じ物質で ID の並びだけ違う表(先頭の物質を末尾へ。表の差し替えの付け替えの試験。T-1653)
    inline std::expected<sim::BakedReactionTable, std::string> MakeWorldPagesRotatedTable(
        uint32_t conductivityBoost = 1) {
        auto definition = MakeWorldPagesDefinition(conductivityBoost);
        if (!definition || definition->species.empty())
            return std::unexpected("表を作れない");

        std::ranges::rotate(definition->species, definition->species.begin() + 1);
        return sim::BakeReactionTable(*definition);
    }

}  // namespace bicameral::test
