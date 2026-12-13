// gpu_world_pages.cpp — 初めの世界の木からページの道の像を作る(T-1652・ADR-0648。並びは gpu_world_pages.h の頭)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include "sim/gpu_world_pages.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <span>

#include "common/fixed.hlsli"
#include "common/reaction.hlsli"

namespace bicameral::sim {
    namespace {

        using namespace cell_table;
        using Cell48 = std::array<uint32_t, CPT_UNIFORM_WORDS>;

        constexpr uint32_t CELL_SPECIES_SLOTS = 8;  // 1 セルに置ける物質の種類(D-713)
        constexpr uint64_t U16_MAX = 0xFFFF;
        constexpr uint64_t MICROMOLES_PER_MOLE = 1000000;

        // 物質 1 つの直した量
        struct SlotAmount {
            uint32_t species = 0;
            uint64_t units = 0;
        };

        // 12 語の 1 セルの中の byte 番地に u8 / u16 を書く(little endian = GPU の ByteAddressBuffer の読みと同じ)
        void PutByte(Cell48& cell, uint32_t byte, uint32_t value) {
            uint32_t& word = cell.at(byte / 4);
            const uint32_t shift = (byte % 4) * 8;
            word = (word & ~(0xFFu << shift)) | ((value & 0xFFu) << shift);
        }

        void PutU16(Cell48& cell, uint32_t byte, uint32_t value) {
            PutByte(cell, byte, value);
            PutByte(cell, byte + 1, value >> 8);
        }

        // 木のセル 1 つ → 48 B(面 A 物質 ID・B 量・C 温度。ほかの面は 0)
        Cell48 PackCell(const BakedReactionTable& table, const reaction::RxCell& source, uint32_t cellSizeMm,
                        GpuWorldPagesStats& stats) {
            std::vector<SlotAmount> amounts;
            bool missingDensity = false;
            bool idTooLarge = false;
            bool truncated = false;
            bool clamped = false;
            for (uint32_t i = 0; i < source.speciesCount && i < reaction::RX_MAX_CELL_SPECIES; ++i) {
                const uint32_t species = source.species[i];
                const uint64_t micromoles = source.amounts[i];
                if (species == 0 || micromoles == 0)
                    continue;

                if (species > 0xFF) {
                    idTooLarge = true;
                    continue;
                }

                const std::optional<uint64_t> units = CellUnitsFromMicromoles(table, species, micromoles, 0,
                                                                              cellSizeMm);
                if (!units) {
                    missingDensity = true;
                    continue;
                }

                if (*units == 0) {
                    truncated = true;
                    continue;
                }

                clamped = clamped || *units > U16_MAX;
                amounts.push_back({.species = species, .units = std::min(*units, U16_MAX)});
            }

            // --- 9 種以上なら量の多い 8 種(同じ量は ID の小さい方)を残し、ID の昇順に並べる ---
            if (amounts.size() > CELL_SPECIES_SLOTS) {
                std::ranges::sort(amounts, [](const SlotAmount& a, const SlotAmount& b) {
                    return a.units != b.units ? a.units > b.units : a.species < b.species;
                });
                amounts.resize(CELL_SPECIES_SLOTS);
                ++stats.tooManySpecies;
            }

            std::ranges::sort(amounts, {}, &SlotAmount::species);
            stats.missingDensity += missingDensity ? 1 : 0;
            stats.idTooLarge += idTooLarge ? 1 : 0;
            stats.truncatedToZero += truncated ? 1 : 0;
            stats.clamped += clamped ? 1 : 0;

            Cell48 cell{};
            for (uint32_t slot = 0; slot < amounts.size(); ++slot) {
                PutByte(cell, CPT_UNIFORM_A + slot, amounts[slot].species);
                PutU16(cell, CPT_UNIFORM_B + (slot * 2), static_cast<uint32_t>(amounts[slot].units));
            }

            const int32_t temperature = reaction::RxComputeThermal(table.View(), source).temperature;
            PutU16(cell, CPT_UNIFORM_C + CELL_C_TEMPERATURE, CellTemperatureFromMilliKelvin(temperature));

            return cell;
        }

        // 1 セルの 48 B をプールのスロットの面 A〜E へ写す(面ごとの 1 セルの大きさ = CELL_STRIDE_*)
        void StoreCell(std::span<std::byte> pool, uint32_t slot, uint32_t cell, const Cell48& value) {
            const auto bytes = std::as_bytes(std::span(value));
            const std::array<std::array<uint32_t, 3>, 5> planes = {{{CELL_PLANE_A, CELL_STRIDE_A, CPT_UNIFORM_A},
                                                                    {CELL_PLANE_B, CELL_STRIDE_B, CPT_UNIFORM_B},
                                                                    {CELL_PLANE_C, CELL_STRIDE_C, CPT_UNIFORM_C},
                                                                    {CELL_PLANE_D, CELL_STRIDE_D, CPT_UNIFORM_D},
                                                                    {CELL_PLANE_E, CELL_STRIDE_E, CPT_UNIFORM_E}}};
            for (const auto& [plane, stride, offset] : planes) {
                const uint32_t to = CptPoolByte(slot, plane, stride, cell, 0);
                std::memcpy(pool.subspan(to, stride).data(), bytes.subspan(offset, stride).data(), stride);
            }
        }

        // プールのスロットの 1 セル(StoreCell の逆)
        Cell48 LoadCell(std::span<const std::byte> pool, uint32_t slot, uint32_t cell) {
            Cell48 value{};
            const auto bytes = std::as_writable_bytes(std::span(value));
            const std::array<std::array<uint32_t, 3>, 5> planes = {{{CELL_PLANE_A, CELL_STRIDE_A, CPT_UNIFORM_A},
                                                                    {CELL_PLANE_B, CELL_STRIDE_B, CPT_UNIFORM_B},
                                                                    {CELL_PLANE_C, CELL_STRIDE_C, CPT_UNIFORM_C},
                                                                    {CELL_PLANE_D, CELL_STRIDE_D, CPT_UNIFORM_D},
                                                                    {CELL_PLANE_E, CELL_STRIDE_E, CPT_UNIFORM_E}}};
            for (const auto& [plane, stride, offset] : planes) {
                const uint32_t from = CptPoolByte(slot, plane, stride, cell, 0);
                std::memcpy(bytes.subspan(offset, stride).data(), pool.subspan(from, stride).data(), stride);
            }

            return value;
        }

        // 箱のページ 1 つの 512 セル(ページの中のセルの番号 = CptLocalIndex の順)
        std::vector<Cell48> PackPage(const MultiresNest& nest, const BakedReactionTable& table, lab::LabBoxShape shape,
                                     uint32_t cellSizeMm, uint32_t pageX, uint32_t pageY, uint32_t pageZ,
                                     GpuWorldPagesStats& stats) {
            std::vector<Cell48> cells(CELL_PAGE_CELLS);
            for (uint32_t z = 0; z < CPT_PAGE_EDGE; ++z) {
                for (uint32_t y = 0; y < CPT_PAGE_EDGE; ++y) {
                    for (uint32_t x = 0; x < CPT_PAGE_EDGE; ++x) {
                        const uint32_t index = lab::LabCellIndex(
                            (pageX * CPT_PAGE_EDGE) + x, (pageY * CPT_PAGE_EDGE) + y, (pageZ * CPT_PAGE_EDGE) + z);
                        cells[CptLocalIndex(x, y, z)] = PackCell(table, LabBoxCell(nest, index, shape), cellSizeMm,
                                                                 stats);
                    }
                }
            }

            return cells;
        }

    }  // namespace

    std::optional<uint64_t> CellUnitsFromMicromoles(const BakedReactionTable& table, uint32_t species,
                                                    uint64_t micromoles, uint32_t level, uint32_t cellSizeMm) {
        const bool gas = species < table.speciesPhase.size() && table.speciesPhase[species] == SpeciesPhase::Gas;
        const uint64_t molarVolume = gas                                         ? GAS_REFERENCE_MOLAR_VOLUME_MM3
                                     : species < table.speciesMolarVolume.size() ? table.speciesMolarVolume[species]
                                                                                 : 0;
        if (molarVolume == 0)
            return std::nullopt;

        if (micromoles == 0)
            return 0;

        // 単位 = µmol × モル体積 × 60000 ÷(10^6 × レベル 0 のセルの体積 mm³ × 8^level)。積は 128bit のまま割る
        FX_ASSERT(level < cell_table::CPT_LEVELS && cellSizeMm > 0 && cellSizeMm <= 2000 &&
                  molarVolume < UINT64_MAX / CELL_UNITS_FULL);
        const uint64_t cellVolume = uint64_t{cellSizeMm} * cellSizeMm * cellSizeMm;
        const uint64_t denominator = (MICROMOLES_PER_MOLE * cellVolume) << (3 * level);
        const fx::FxU128 numerator = fx::FxMulU64Full(micromoles, molarVolume * CELL_UNITS_FULL);
        if (numerator.hi >= denominator)
            return UINT64_MAX;

        return fx::FxDivU128By64(numerator, denominator).quotient;
    }

    uint32_t CellTemperatureFromMilliKelvin(int64_t milliKelvin) {
        if (milliKelvin <= 0)
            return 0;

        // 1/16 K = 62.5 mK → mK × 2 ÷ 125
        const int64_t sixteenths = (milliKelvin * 2) / 125;
        return static_cast<uint32_t>(std::min<int64_t>(sixteenths, 0xFFFF));
    }

    std::expected<GpuWorldPagesImage, std::string> BuildGpuWorldPages(const MultiresNest& nest,
                                                                      const BakedReactionTable& table,
                                                                      lab::LabBoxShape shape, uint32_t cellSizeMm,
                                                                      const CellPageStoreSizes& cellPages,
                                                                      uint32_t uniformSlots) {
        using namespace cell_table;
        GpuWorldPagesImage image;
        image.pages0 = {(LAB_BOX_EDGE * shape.rootsX) / CPT_PAGE_EDGE, (LAB_BOX_EDGE * shape.rootsY) / CPT_PAGE_EDGE,
                        (LAB_BOX_EDGE * shape.rootsZ) / CPT_PAGE_EDGE};
        const auto [pagesX, pagesY, pagesZ] = image.pages0;

        // --- ページごとに詰める: 全部のセルが同じなら一様(同じ値は 1 つのスロット)・違えばプール(表の番号の順)---
        std::vector<uint32_t> level0(uint64_t{pagesX} * pagesY * pagesZ, CPT_NONE);
        std::vector<std::vector<Cell48>> pages;
        std::vector<Cell48> uniforms;
        std::map<Cell48, uint32_t> uniformOf;
        for (uint32_t pageY = 0; pageY < pagesY; ++pageY) {
            for (uint32_t pageZ = 0; pageZ < pagesZ; ++pageZ) {
                for (uint32_t pageX = 0; pageX < pagesX; ++pageX) {
                    std::vector<Cell48> cells = PackPage(nest, table, shape, cellSizeMm, pageX, pageY, pageZ,
                                                         image.stats);
                    const bool uniform = std::ranges::all_of(cells, [&](const Cell48& c) { return c == cells[0]; });
                    uint32_t& entry = level0[CptPageCoordIndex(pageX, pageY, pageZ, pagesX, pagesZ)];
                    if (!uniform) {
                        entry = CptMakePageEntry(static_cast<uint32_t>(pages.size()));
                        pages.push_back(std::move(cells));
                        continue;
                    }

                    const auto [found, added] = uniformOf.try_emplace(cells[0], static_cast<uint32_t>(uniforms.size()));
                    if (added)
                        uniforms.push_back(cells[0]);

                    entry = CptMakeUniformEntry(found->second);
                }
            }
        }

        // --- 大きさ ---
        image.usedPages = static_cast<uint32_t>(pages.size());
        image.usedUniform = static_cast<uint32_t>(uniforms.size());
        image.poolPages = cellPages.poolPages != 0 ? cellPages.poolPages : std::max(image.usedPages, 1u);
        image.uniformSlots = uniformSlots != 0 ? uniformSlots : std::max(image.usedUniform, 1u);
        if (image.poolPages < image.usedPages || image.uniformSlots < image.usedUniform ||
            image.poolPages > CPT_SLOT_MASK) {
            return std::unexpected(std::format("ページの道の置き場が足りない(プール {} / 要る {}・一様 {} / 要る {})",
                                               image.poolPages, image.usedPages, image.uniformSlots,
                                               image.usedUniform));
        }

        // --- 表: 頭 = レベルごとの始まり・レベル 0 = 上の入り口・レベル 1 以上 = 覆われた ---
        image.table.assign(CptTableWords(pagesX, pagesY, pagesZ), CPT_COVERED);
        for (uint32_t level = 0; level < CPT_LEVELS; ++level)
            image.table[level] = CptLevelStart(pagesX, pagesY, pagesZ, level);

        std::ranges::copy(level0, image.table.begin() + CptLevelStart(pagesX, pagesY, pagesZ, 0));

        // --- プールと一様の値 ---
        image.pool.assign(uint64_t{image.poolPages} * (CELL_PAGE_BYTES / 4), 0);
        const auto pool = std::as_writable_bytes(std::span(image.pool));
        for (uint32_t slot = 0; slot < image.usedPages; ++slot) {
            for (uint32_t cell = 0; cell < CELL_PAGE_CELLS; ++cell)
                StoreCell(pool, slot, cell, pages[slot][cell]);
        }

        image.uniform.assign(uint64_t{image.uniformSlots} * CPT_UNIFORM_WORDS, 0);
        for (uint32_t slot = 0; slot < image.usedUniform; ++slot)
            std::ranges::copy(uniforms[slot], image.uniform.begin() + (uint64_t{slot} * CPT_UNIFORM_WORDS));

        // --- 器: 使うスロットを使い始めた印に(p' の基準は 0)---
        CellPageStoreSizes sizes = cellPages;
        sizes.poolPages = image.poolPages;
        CellPageStore store(sizes);
        for (uint32_t slot = 0; slot < image.usedPages; ++slot)
            store.SetSideWord(slot, cell_page::CP_H_FLAGS, cell_page::CP_FLAG_IN_USE);

        image.side = store.SideImage();
        image.bundle = store.BundleImage();

        return image;
    }

    std::array<uint32_t, cell_table::CPT_UNIFORM_WORDS> GpuWorldPagesCell(const GpuWorldPagesImage& image, uint32_t x,
                                                                          uint32_t y, uint32_t z) {
        using namespace cell_table;
        const uint32_t start = image.table.at(0);
        const uint32_t entry = image.table.at(start + CptPageCoordIndex(x / CPT_PAGE_EDGE, y / CPT_PAGE_EDGE,
                                                                        z / CPT_PAGE_EDGE, image.pages0[0],
                                                                        image.pages0[2]));
        const uint32_t slot = CptEntrySlot(entry);
        if (CptEntryIsUniform(entry)) {
            Cell48 value{};
            std::copy_n(image.uniform.begin() + (uint64_t{slot} * CPT_UNIFORM_WORDS), CPT_UNIFORM_WORDS, value.begin());
            return value;
        }

        if (!CptEntryIsPage(entry))
            return {};

        const uint32_t cell = CptLocalIndex(x % CPT_PAGE_EDGE, y % CPT_PAGE_EDGE, z % CPT_PAGE_EDGE);
        return LoadCell(std::as_bytes(std::span(image.pool)), slot, cell);
    }

}  // namespace bicameral::sim
