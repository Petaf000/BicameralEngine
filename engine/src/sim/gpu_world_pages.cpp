// gpu_world_pages.cpp — 初めの世界の木からページの道の像を作る(T-1652・ADR-0648。並びは gpu_world_pages.h の頭)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#include "sim/gpu_world_pages.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <span>

#include "common/cell_page_conduct.hlsli"
#include "common/cell_page_edit.hlsli"
#include "common/fixed.hlsli"
#include "common/gpu_world.hlsli"
#include "common/reaction.hlsli"
#include "sim/cell_edit.h"
#include "sim/world_command.h"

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

        // --- common/cell_page_edit.hlsli の約束(CPU の像)---
        struct ImagePages {
            GpuWorldPagesImage* image = nullptr;
            uint32_t pagesX = 0;
            uint32_t pagesY = 0;
            uint32_t pagesZ = 0;
            uint32_t poolPages = 0;
            uint32_t uniformSlots = 0;

            [[nodiscard]] uint32_t Table(uint32_t index) const { return image->table.at(index); }
            void SetTable(uint32_t index, uint32_t value) const { image->table.at(index) = value; }
            [[nodiscard]] uint32_t Pool(uint32_t word) const { return image->pool.at(word); }
            void SetPool(uint32_t word, uint32_t value) const { image->pool.at(word) = value; }
            [[nodiscard]] uint32_t Uniform(uint32_t word) const { return image->uniform.at(word); }
            void SetUniform(uint32_t word, uint32_t value) const { image->uniform.at(word) = value; }
            [[nodiscard]] uint32_t Side(uint32_t word) const { return image->side.at(word); }
            void SetSide(uint32_t word, uint32_t value) const { image->side.at(word) = value; }
        };

        // 読むだけの約束(要約・見る体積)
        struct ReadOnlyPages {
            const GpuWorldPagesImage* image = nullptr;
            uint32_t pagesX = 0;
            uint32_t pagesY = 0;
            uint32_t pagesZ = 0;
            uint32_t poolPages = 0;
            uint32_t uniformSlots = 0;

            [[nodiscard]] uint32_t Table(uint32_t index) const { return image->table.at(index); }
            [[nodiscard]] uint32_t Pool(uint32_t word) const { return image->pool.at(word); }
            [[nodiscard]] uint32_t Uniform(uint32_t word) const { return image->uniform.at(word); }
        };

        ReadOnlyPages MakeReadOnlyPages(const GpuWorldPagesImage& image) {
            return {.image = &image,
                    .pagesX = image.pages0[0],
                    .pagesY = image.pages0[1],
                    .pagesZ = image.pages0[2],
                    .poolPages = image.poolPages,
                    .uniformSlots = image.uniformSlots};
        }

        ImagePages MakeImagePages(GpuWorldPagesImage& image) {
            return {.image = &image,
                    .pagesX = image.pages0[0],
                    .pagesY = image.pages0[1],
                    .pagesZ = image.pages0[2],
                    .poolPages = image.poolPages,
                    .uniformSlots = image.uniformSlots};
        }

        // 使い始めた一様なページの並び(GPU は groupshared)
        struct MaterializeList {
            std::vector<std::pair<uint32_t, uint32_t>>* entries = nullptr;

            [[nodiscard]] uint32_t Count() const { return static_cast<uint32_t>(entries->size()); }
            void Add(uint32_t slot, uint32_t uniformSlot) const { entries->emplace_back(slot, uniformSlot); }
        };

        struct WordMasks {
            std::span<const uint32_t> words;

            [[nodiscard]] uint32_t Mask(uint32_t word) const { return words[word]; }
        };

        struct IdRemap {
            std::span<const uint32_t> newIds;

            [[nodiscard]] uint32_t NewId(uint32_t oldId) const { return oldId < newIds.size() ? newIds[oldId] : 0u; }
        };

        // 物質の熱の表(cell_page_conduct.hlsli の Heat の約束)
        struct WordHeat {
            std::span<const uint32_t> words;

            [[nodiscard]] uint32_t Conductivity(uint32_t species) const {
                return words[species * cell_page_conduct::CPC_HEAT_WORDS];
            }
            [[nodiscard]] uint32_t Capacity(uint32_t species) const {
                return words[(species * cell_page_conduct::CPC_HEAT_WORDS) + 1];
            }
        };

        // 一様なページの印(Flags の約束)
        struct FlagWords {
            std::vector<uint32_t>* flags = nullptr;

            [[nodiscard]] uint32_t Flag(uint32_t index) const { return flags->at(index); }
            void ClearFlag(uint32_t index) const { flags->at(index) = 0; }
        };

        // 温度の控え(Cache の約束。1 語 = セル 2 つ)
        struct CacheWords {
            std::span<const uint32_t> words;

            [[nodiscard]] uint32_t Temperature(uint32_t slot, uint32_t cell) const {
                const uint32_t word = words[(slot * (CELL_PAGE_CELLS / 2)) + (cell / 2)];
                return (word >> ((cell % 2) * 16)) & 0xFFFFu;
            }
        };

        constexpr uint64_t GAS_CONSTANT_MICRO = 8314462618;  // R = 8.314462618 J/(mol·K) の 10^9 倍
        constexpr uint64_t PASCALS_TO_MILLI = 1000;

    }  // namespace

    uint64_t GasReferenceMolarVolume(const BakedReactionTable& table) {
        const WorldAtmosphere& atmosphere = table.atmosphere;
        if (atmosphere.Empty() || atmosphere.surfacePressurePascals == 0 ||
            atmosphere.points.front().temperatureMilliKelvin == 0)
            return GAS_REFERENCE_MOLAR_VOLUME_MM3;

        // V(mm³/mol)= R × T ÷ P × 10^9 = (R × 10^9)× T(mK)÷(P × 1000)
        const fx::FxU128 numerator = fx::FxMulU64Full(GAS_CONSTANT_MICRO,
                                                      atmosphere.points.front().temperatureMilliKelvin);
        return fx::FxDivU128By64(numerator, uint64_t{atmosphere.surfacePressurePascals} * PASCALS_TO_MILLI).quotient;
    }

    std::optional<uint32_t> GpuWorldPlaceUnits(const BakedReactionTable& table, uint32_t species,
                                               uint64_t micromolesPerCubicMeter, uint32_t cellSizeMm) {
        const uint64_t micromoles = CellAmountFromDensity(micromolesPerCubicMeter, cellSizeMm);
        const std::optional<uint64_t> units = CellUnitsFromMicromoles(table, species, micromoles, 0, cellSizeMm);
        if (!units)
            return std::nullopt;

        return static_cast<uint32_t>(std::min<uint64_t>(*units, cell_page_edit::CPE_UNITS_MAX));
    }

    std::vector<std::string> SpeciesWithoutDensity(const BakedReactionTable& table) {
        std::vector<std::string> names;
        for (size_t species = 1; species < table.speciesPhase.size(); ++species) {
            const bool condensed = table.speciesPhase[species] != SpeciesPhase::Gas;
            const bool missing = species >= table.speciesMolarVolume.size() || table.speciesMolarVolume[species] == 0;
            if (condensed && missing)
                names.push_back(species < table.speciesNames.size() ? table.speciesNames[species] : "?");
        }

        return names;
    }

    std::vector<uint32_t> MakePageSpeciesMasks(const BakedReactionTable& table) {
        using namespace cell_page_edit;
        std::vector<uint32_t> words(CPE_MASK_TOTAL_WORDS);
        const auto mark = [&](uint32_t kind, size_t species) {
            words[(kind * CPE_MASK_WORDS) + (species / 32)] |= 1u << (species % 32);
        };
        const size_t limit = std::min<size_t>(table.species.size(), size_t{CPE_MASK_WORDS} * 32);
        for (size_t species = 1; species < limit; ++species) {
            const SpeciesPhase phase = species < table.speciesPhase.size() ? table.speciesPhase[species]
                                                                           : SpeciesPhase::Gas;
            if (phase == SpeciesPhase::Liquid)
                mark(CPE_MASK_LIQUID, species);

            if (phase == SpeciesPhase::Solid)
                mark(CPE_MASK_SOLID, species);

            if (species < table.speciesPushed.size() && table.speciesPushed[species] != 0)
                mark(CPE_MASK_PUSHED, species);
        }

        return words;
    }

    std::optional<uint64_t> CellUnitsFromMicromoles(const BakedReactionTable& table, uint32_t species,
                                                    uint64_t micromoles, uint32_t level, uint32_t cellSizeMm) {
        const bool gas = species < table.speciesPhase.size() && table.speciesPhase[species] == SpeciesPhase::Gas;
        const uint64_t molarVolume = gas                                         ? GasReferenceMolarVolume(table)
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

    std::vector<uint32_t> MakePageHeatWords(const BakedReactionTable& table, uint32_t cellSizeMm) {
        using namespace cell_page_conduct;
        std::vector<uint32_t> words(CPC_HEAT_TOTAL_WORDS);
        const uint64_t cellVolume = uint64_t{cellSizeMm} * cellSizeMm * cellSizeMm;
        const size_t limit = std::min<size_t>(table.species.size(), CPC_SPECIES);
        for (size_t species = 1; species < limit; ++species) {
            const reaction::RxSpecies& entry = table.species[species];
            const bool gas = species >= table.speciesPhase.size() || table.speciesPhase[species] == SpeciesPhase::Gas;
            const uint64_t molarVolume = gas                                         ? GasReferenceMolarVolume(table)
                                         : species < table.speciesMolarVolume.size() ? table.speciesMolarVolume[species]
                                                                                     : 0;
            words[species * CPC_HEAT_WORDS] = entry.conductivity;
            if (molarVolume == 0)
                continue;

            // µJ/K = mJ/(mol·K) × 1000 × (セルの体積 ÷ 60000)÷ モル体積 = モル比熱 × セルの体積 ÷(60 × モル体積)
            const fx::FxU128 numerator = fx::FxMulU64Full(entry.heatCapacity, cellVolume);
            const uint64_t denominator = molarVolume * (CELL_UNITS_FULL / 1000);
            const uint64_t capacity = numerator.hi >= denominator ? UINT64_MAX
                                                                  : fx::FxDivU128By64(numerator, denominator).quotient;
            words[(species * CPC_HEAT_WORDS) + 1] = static_cast<uint32_t>(std::min<uint64_t>(capacity, UINT32_MAX));
        }

        return words;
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

    // --- CPU の参照(T-1653)---

    bool ApplyGpuWorldPagesCommand(GpuWorldPagesImage& image, const Command& boxCommand, uint32_t speciesCount) {
        using namespace cell_page_edit;
        const bool poke = boxCommand.type == gpuworld::GW_COMMAND_TYPE_POKE_CELL;
        if (!poke && boxCommand.type != gpuworld::GW_COMMAND_TYPE_PLACE_PAGE_CELLS)
            return false;

        // GPU の GwpCommandRange と同じ読み方(つつくの payload [0..2] = 箱のセル)
        CellEditPlace place = DecodeCellPlaceCommand(boxCommand, speciesCount);
        place.valid = poke ? 0 : place.valid;
        ImagePages pages = MakeImagePages(image);
        const CpeRange range = CpeMakeRange(poke ? 1 : 0, boxCommand.payload[0], boxCommand.payload[1],
                                            boxCommand.payload[2], place, pages.pagesX * CPT_PAGE_EDGE,
                                            pages.pagesY * CPT_PAGE_EDGE, pages.pagesZ * CPT_PAGE_EDGE);
        if (range.valid == 0)
            return false;

        // 1. 一様なページを使い始める → 2. 一様の値を写す → 3. セルに当てる(GPU の ApplyWorldPageCommands と同じ段)
        std::vector<std::pair<uint32_t, uint32_t>> materialized;
        CpePlanMaterialize(pages, MaterializeList{.entries = &materialized}, range);
        for (const auto& [slot, uniformSlot] : materialized) {
            for (uint32_t cell = 0; cell < CELL_PAGE_CELLS; ++cell)
                CpeMaterializeCell(pages, slot, uniformSlot, cell);
        }

        const uint32_t volume = CpeRangeVolume(range);
        for (uint32_t i = 0; i < volume; ++i)
            static_cast<void>(CpeApplyRangeCell(pages, range, i));

        return true;
    }

    uint32_t StepGpuWorldPagesConduction(GpuWorldPagesImage& image, std::span<const uint32_t> heatWords,
                                         uint64_t tick) {
        using namespace cell_page_conduct;
        ImagePages pages = MakeImagePages(image);
        const WordHeat heat{.words = heatWords};
        const uint32_t count = pages.pagesX * pages.pagesY * pages.pagesZ;

        // --- 1. 一様なページの印 → 2. 使い始める(GPU の ConductWorldPagesMark・Plan と同じ順)---
        std::vector<uint32_t> flags(count);
        for (uint32_t index = 0; index < count; ++index) {
            for (uint32_t position = 0; position < CPC_FACE_CELLS; ++position)
                flags[index] |= CpcUniformNeedsPage(pages, heat, index, position) ? 1u : 0u;
        }

        std::vector<std::pair<uint32_t, uint32_t>> materialized;
        CpcPlanPages(pages, FlagWords{.flags = &flags}, MaterializeList{.entries = &materialized});
        for (const auto& [slot, uniformSlot] : materialized) {
            for (uint32_t cell = 0; cell < CELL_PAGE_CELLS; ++cell)
                CpeMaterializeCell(pages, slot, uniformSlot, cell);
        }

        // --- 3. 温度の控え → 4. 伝導 ---
        std::vector<uint32_t> cache(size_t{image.poolPages} * (CELL_PAGE_CELLS / 2));
        for (uint32_t i = 0; i < cache.size(); ++i)
            cache[i] = CpcCacheWord(pages, i / (CELL_PAGE_CELLS / 2), i % (CELL_PAGE_CELLS / 2));

        const std::vector<uint32_t> before = image.pool;
        const CacheWords cached{.words = cache};
        for (uint32_t index = 0; index < count; ++index) {
            for (uint32_t cell = 0; cell < CELL_PAGE_CELLS; ++cell)
                CpcConductCell(pages, heat, cached, index, cell, static_cast<uint32_t>(tick));
        }

        uint32_t changed = 0;
        for (size_t word = 0; word < before.size(); ++word)
            changed += before[word] != image.pool[word] ? 1 : 0;

        return changed;
    }

    uint64_t GpuWorldRegionWordsHash(std::span<const uint32_t> words) {
        uint32_t lane0 = 0;
        uint32_t lane1 = 0;
        for (uint32_t position = 0; position < words.size(); ++position) {
            lane0 += gpuworld::GwRegionWordHash(0, position, words[position]);
            lane1 += gpuworld::GwRegionWordHash(1, position, words[position]);
        }

        return uint64_t{lane0} | (uint64_t{lane1} << 32);
    }

    GpuWorldPagesSummary SummarizeGpuWorldPages(const GpuWorldPagesImage& image, const BakedReactionTable& table) {
        using namespace cell_page_edit;
        const ReadOnlyPages pages = MakeReadOnlyPages(image);
        const std::vector<uint32_t> maskWords = MakePageSpeciesMasks(table);
        const WordMasks masks{.words = maskWords};
        GpuWorldPagesSummary summary;
        for (uint32_t index = CPT_LEVELS; index < image.table.size(); ++index) {
            const uint32_t entry = image.table[index];
            const bool page = CptEntryIsPage(entry);
            if (!CpeEntryValid(pages, entry))
                continue;

            uint64_t liquid = 0;
            uint64_t pushed = 0;
            const uint32_t cells = page ? CELL_PAGE_CELLS : 1;
            const uint64_t repeat = page ? 1 : CELL_PAGE_CELLS;
            for (uint32_t cell = 0; cell < cells; ++cell) {
                const CpeCell value = CpeLoadCell(pages, entry, cell);
                liquid += CpeMarkedUnits(masks, value, CPE_MASK_LIQUID) * repeat;
                pushed += CpeMarkedUnits(masks, value, CPE_MASK_PUSHED) * repeat;
            }

            const uint32_t shift = 3 * CpeLevelOfIndex(pages, index);
            summary.liquidUnits += liquid << shift;
            summary.pushedUnits += pushed << shift;
            ++summary.entries;
        }

        summary.regionHashes = {GpuWorldRegionWordsHash(image.table), GpuWorldRegionWordsHash(image.pool),
                                GpuWorldRegionWordsHash(image.uniform)};
        return summary;
    }

    std::array<uint32_t, 5> GpuWorldPagesViewCell(const GpuWorldPagesImage& image, const BakedReactionTable& table,
                                                  uint32_t x, uint32_t y, uint32_t z,
                                                  const std::array<uint32_t, 3>& viewSpecies) {
        using namespace cell_page_edit;
        const std::vector<uint32_t> maskWords = MakePageSpeciesMasks(table);
        const CpeViewValues view = CpeViewCell(MakeReadOnlyPages(image), WordMasks{.words = maskWords}, x, y, z,
                                               viewSpecies[0], viewSpecies[1], viewSpecies[2]);
        return {view.temperature, view.amount0, view.amount1, view.amount2, view.solid};
    }

    void RemapGpuWorldPages(GpuWorldPagesImage& image, std::span<const uint32_t> newIds) {
        using namespace cell_page_edit;
        ImagePages pages = MakeImagePages(image);
        const IdRemap remap{.newIds = newIds};
        for (uint32_t slot = 0; slot < image.poolPages; ++slot) {
            for (uint32_t cell = 0; cell < CELL_PAGE_CELLS; ++cell)
                CpeStoreCell(pages, slot, cell, CpeRemapCell(remap, CpeLoadCell(pages, CptMakePageEntry(slot), cell)));
        }

        for (uint32_t slot = 0; slot < image.uniformSlots; ++slot) {
            const CpeCell value = CpeRemapCell(remap, CpeLoadCell(pages, CptMakeUniformEntry(slot), 0));
            std::ranges::copy(value.words, image.uniform.begin() + (uint64_t{slot} * CPT_UNIFORM_WORDS));
        }
    }

}  // namespace bicameral::sim
