// cell_page_edit.hlsli — 新しい世界(GpuWorld)の Pages の道の入口と出口(T-1653・ADR-0654・design-gpuworld-pages §3・§4 の段 3):
// 置く・つつく(粗いセルには体積の割合で)・一様なページを使い始める・見る体積の 1 セル・要約の ledger・物質の付け替え。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。GPU(shaders/sim/gpu_world_pages.hlsl)と CPU の参照
// (sim/gpu_world_pages_reference.cpp)が同じ関数を呼ぶので、結果はビット単位で同じ(反応・伝導は段 4 から)。
//
// 置き場の読み書きは呼ぶ側の Pages の約束(Table / SetTable / Pool / SetPool / Uniform / SetUniform / Side / SetSide と
// レベル 0 のページの数 pagesX・pagesY・pagesZ・プールのスロットの数 poolPages・一様の値のスロットの数 uniformSlots)で行う。
// 表の入り口がスロットの数の外を指していたら(壊れた表)無いとみなす(置き場の外を読み書きしない)。並びは cell_page_table.hlsli・cell_planes.hlsli。
//
// 量の単位(Q241 の仮 = 体積。design-gpuworld-pages §3.1): セルの量は「そのセルの体積の 1/60000」の u16。レベル L のセルの 1 単位は
// レベル 0 の 8^L 単位。置くコマンドの量はレベル 0 のセルあたりの体積の単位(CPU の入口 GpuWorldPlaceUnits で 1 回だけ直したもの)。
// 粗いセル(レベル L > 0)には、形が覆うレベル 0 のセルの数 c の割合で当てる: 足す量 = 量 × c ÷ 8^L(切り捨て)・置き換えは
// 今の量を (8^L − c) ÷ 8^L に縮めてから足す・温度は体積の重みの平均・つつく熱は 1 ÷ 8^L。
//
// 配列は決まった数の回し(FX_UNROLL)の定まった添字でだけ読む(書き換えた構造体の配列を動的な添字で読まない。T-0397・dxil_alloca_check)。
// 浮動小数点は使わない(シミュのコード。04 §4)。
#ifndef BICAMERAL_CELL_PAGE_EDIT_HLSLI
#define BICAMERAL_CELL_PAGE_EDIT_HLSLI

#include "cell_edit.hlsli"
#include "cell_page_store.hlsli"
#include "cell_page_table.hlsli"

#ifdef __cplusplus
#define CPE_NAMESPACE_BEGIN                       \
    namespace bicameral::cell_page_edit {         \
        using namespace ::bicameral::fx;          \
        using namespace ::bicameral::cell_planes; \
        using namespace ::bicameral::cell_table;  \
        using namespace ::bicameral::cell_page;   \
        using namespace ::bicameral::sim;
#define CPE_NAMESPACE_END }
#else
#define CPE_NAMESPACE_BEGIN
#define CPE_NAMESPACE_END
#endif

CPE_NAMESPACE_BEGIN

FX_CONST uint32_t CPE_SLOTS = 8;                // 1 セルに置ける物質の種類(D-713)
FX_CONST uint32_t CPE_UNITS_MAX = 65535;        // 量 u16 の上限(1.0 = 60000・液体の溢れの余地 5535)
FX_CONST uint32_t CPE_UNITS_FULL = 60000;       // セルいっぱい
FX_CONST uint32_t CPE_TEMPERATURE_MAX = 65535;  // 温度 u16(1/16 K)
FX_CONST uint32_t
    CPE_POKE_SIXTEENTHS = 2700 * 16;  // つつく = 2700 K(cell_edit.hlsli の CELL_EDIT_POKE_HEATING_MILLIKELVIN と同じ)
FX_CONST uint32_t
    CPE_MATERIALIZE_MAX = 128;  // 1 つのコマンドで使い始める一様なページの上限(17³ の形は 1 レベル 27 ページまで)
FX_CONST uint32_t CPE_MASK_WORDS = 8;   // 物質 ID u8 の印 1 つ(256 種)
FX_CONST uint32_t CPE_MASK_LIQUID = 0;  // 印の並び(CPE_MASK_WORDS 語ずつ): 液体・押す物質・固い物
FX_CONST uint32_t CPE_MASK_PUSHED = 1;
FX_CONST uint32_t CPE_MASK_SOLID = 2;
FX_CONST uint32_t CPE_MASK_TOTAL_WORDS = 3 * CPE_MASK_WORDS;

// 1 セルの 48 B(面 A・B・C・D・E の順の 12 語 = 一様の値と同じ詰め方)
struct CpeCell {
    uint32_t words[CPT_UNIFORM_WORDS];
};

// 面 A・B を開いたもの(ID 0 = 空き。ID の昇順・空きは後ろ)
struct CpeSlots {
    uint32_t id[CPE_SLOTS];
    uint32_t units[CPE_SLOTS];
};

struct CpeSlotsResult {
    CpeSlots slots;
    uint32_t ok;
};

struct CpePlaced {
    CpeCell cell;
    uint32_t applied;
};

// 置く・つつくの範囲(箱のレベル 0 のセル。軸ごと [begin, begin + size))
struct CpeRange {
    uint32_t valid;
    uint32_t poke;
    uint32_t beginX;
    uint32_t beginY;
    uint32_t beginZ;
    uint32_t sizeX;
    uint32_t sizeY;
    uint32_t sizeZ;
    CellEditPlace place;  // 量はレベル 0 のセルあたりの体積の単位
};

// 箱のセルを解いた先(entry が CPT_NONE なら当たる真実が無い)
struct CpeAt {
    uint32_t entry;
    uint32_t tableIndex;
    uint32_t level;
    uint32_t cell;  // ページの中のセルの番号(そのレベルのセル)
};

// 見る体積の 1 セル(common/view_volume.hlsli の並び: 温度 mK・見る物質 3 つの量・固い物か)
struct CpeViewValues {
    uint32_t temperature;
    uint32_t amount0;
    uint32_t amount1;
    uint32_t amount2;
    uint32_t solid;
};

// --- 1 セルの面 ---

FX_FN CpeSlots CpeUnpack(CpeCell cell) {
    CpeSlots slots;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        slots.id[i] = (cell.words[i / 4] >> ((i % 4) * 8)) & 0xFFu;
        slots.units[i] = (cell.words[2 + (i / 2)] >> ((i % 2) * 16)) & 0xFFFFu;
    }

    return slots;
}

FX_FN CpeCell CpeWithSlots(CpeCell cell, CpeSlots slots) {
    FX_UNROLL
    for (uint32_t word = 0; word < 2; ++word) {
        cell.words[word] = slots.id[4 * word] | (slots.id[(4 * word) + 1] << 8) | (slots.id[(4 * word) + 2] << 16) |
                           (slots.id[(4 * word) + 3] << 24);
    }

    FX_UNROLL
    for (uint32_t word = 0; word < 4; ++word)
        cell.words[2 + word] = slots.units[2 * word] | (slots.units[(2 * word) + 1] << 16);

    return cell;
}

FX_FN uint32_t CpeTemperature(CpeCell cell) {
    return cell.words[2 + 4] & 0xFFFFu;
}

FX_FN CpeCell CpeWithTemperature(CpeCell cell, uint32_t temperature) {
    cell.words[2 + 4] = (cell.words[2 + 4] & 0xFFFF0000u) | (temperature & 0xFFFFu);
    return cell;
}

// mK → 1/16 K(切り捨て・上限で止める。sim::CellTemperatureFromMilliKelvin と同じ値。置くの温度は 6000 K まで)
FX_FN uint32_t CpeTemperatureFromMilliKelvin(uint32_t milliKelvin) {
    const uint32_t sixteenths = (milliKelvin / 125u) * 2u + ((milliKelvin % 125u) * 2u) / 125u;
    return sixteenths < CPE_TEMPERATURE_MAX ? sixteenths : CPE_TEMPERATURE_MAX;
}

// 1/16 K → mK(見る体積。1/16 K = 62.5 mK を切り捨て)
FX_FN uint32_t CpeMilliKelvinFromTemperature(uint32_t temperature) {
    return (temperature * 125u) / 2u;
}

FX_FN uint32_t CpeTotalUnits(CpeSlots slots) {
    uint32_t total = 0;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i)
        total += slots.units[i];

    return total;
}

// 量が 0 の物質を外して前へ詰める(ID の昇順のまま)
FX_FN CpeSlots CpeCompact(CpeSlots slots) {
    CpeSlots result;
    FX_UNROLL
    for (uint32_t j = 0; j < CPE_SLOTS; ++j) {
        result.id[j] = 0;
        result.units[j] = 0;
    }

    uint32_t written = 0;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const bool keep = slots.id[i] != 0 && slots.units[i] != 0;
        FX_UNROLL
        for (uint32_t j = 0; j < CPE_SLOTS; ++j) {
            if (keep && j == written) {
                result.id[j] = slots.id[i];
                result.units[j] = slots.units[i];
            }
        }

        written += keep ? 1u : 0u;
    }

    return result;
}

// 物質 species を units 足す(あれば足し、無ければ ID の昇順の位置へ入れる)。u16 を超える・9 種目なら ok = 0(slots は元のまま)
FX_FN CpeSlotsResult CpeAddSpecies(CpeSlots slots, uint32_t species, uint32_t units) {
    CpeSlotsResult result;
    result.slots = slots;
    result.ok = 1;
    if (units == 0)
        return result;

    uint32_t found = 0;
    uint32_t count = 0;
    uint32_t position = 0;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const bool used = slots.id[i] != 0;
        count += used ? 1u : 0u;
        position += used && slots.id[i] < species ? 1u : 0u;
        found += slots.id[i] == species ? 1u : 0u;
    }

    if (found != 0) {
        FX_UNROLL
        for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
            if (slots.id[i] != species)
                continue;

            const uint32_t sum = slots.units[i] + units;
            if (sum > CPE_UNITS_MAX)
                result.ok = 0;
            else
                result.slots.units[i] = sum;
        }

        return result;
    }

    if (count >= CPE_SLOTS || units > CPE_UNITS_MAX) {
        result.ok = 0;
        return result;
    }

    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const uint32_t previous = i == 0 ? 0u : i - 1u;
        if (i == position) {
            result.slots.id[i] = species;
            result.slots.units[i] = units;
        } else if (i > position) {
            result.slots.id[i] = slots.id[previous];
            result.slots.units[i] = slots.units[previous];
        }
    }

    return result;
}

// ID の昇順に並べ直す(空き = 後ろ。奇偶の入れ替えを 8 回)
FX_FN CpeSlots CpeSortSlots(CpeSlots slots) {
    FX_UNROLL
    for (uint32_t pass = 0; pass < CPE_SLOTS; ++pass) {
        FX_UNROLL
        for (uint32_t i = pass % 2; i + 1 < CPE_SLOTS; i += 2) {
            const uint32_t keyA = slots.id[i] == 0 ? 256u : slots.id[i];
            const uint32_t keyB = slots.id[i + 1] == 0 ? 256u : slots.id[i + 1];
            if (keyA > keyB) {
                const uint32_t id = slots.id[i];
                const uint32_t units = slots.units[i];
                slots.id[i] = slots.id[i + 1];
                slots.units[i] = slots.units[i + 1];
                slots.id[i + 1] = id;
                slots.units[i + 1] = units;
            }
        }
    }

    return slots;
}

// --- 置く・つつく(1 セル)---

// レベル level のセルに、形が覆うレベル 0 のセル covered 個(1〜8^level)ぶん置く。place の量はレベル 0 のセルあたりの体積の単位。
// 置き換え: 今の物質を (8^L − c) ÷ 8^L に縮めてから材料を c ÷ 8^L 足す・温度は体積の重み(セルを丸ごと置き換えたら面 C の残り・D・E は 0)。
// 足す: 材料を c ÷ 8^L 足す・温度は量の重み。u16 を超える・9 種目のセルは当てない(applied = 0)
FX_FN CpePlaced CpeApplyPlace(CpeCell cell, CellEditPlace place, uint32_t level, uint32_t covered) {
    const uint32_t shift = 3 * level;
    const uint32_t volume = 1u << shift;
    const bool replace = place.mode == CELL_EDIT_PLACE_MODE_REPLACE;
    const uint32_t oldTemperature = CpeTemperature(cell);
    const uint32_t placeTemperature = CpeTemperatureFromMilliKelvin(place.temperature);
    CpePlaced result;
    result.cell = cell;
    result.applied = 0;

    CpeSlots slots = CpeUnpack(cell);
    if (replace) {
        FX_UNROLL
        for (uint32_t i = 0; i < CPE_SLOTS; ++i)
            slots.units[i] = (slots.units[i] * (volume - covered)) >> shift;

        slots = CpeCompact(slots);
    }

    const uint32_t keptUnits = CpeTotalUnits(slots);
    uint32_t addedUnits = 0;
    uint32_t ok = 1;
    FX_UNROLL
    for (uint32_t k = 0; k < CELL_EDIT_PLACE_MAX_SPECIES; ++k) {
        if (k >= place.count)
            continue;

        const uint32_t perCell = place.amounts[k] > (uint64_t)CPE_UNITS_MAX ? CPE_UNITS_MAX + 1u
                                                                            : (uint32_t)place.amounts[k];
        const uint32_t units = (perCell * covered) >> shift;
        const CpeSlotsResult added = CpeAddSpecies(slots, place.species[k], units);
        ok = perCell > CPE_UNITS_MAX || place.species[k] > 0xFFu ? 0u : ok * added.ok;
        slots = added.slots;
        addedUnits += units;
    }

    if (ok == 0)
        return result;

    uint32_t temperature = 0;
    if (replace) {
        temperature = ((oldTemperature * (volume - covered)) + (placeTemperature * covered)) >> shift;
    } else {
        const uint32_t total = keptUnits + addedUnits;
        const uint64_t weighted = ((uint64_t)oldTemperature * keptUnits) + ((uint64_t)placeTemperature * addedUnits);
        temperature = total == 0 ? placeTemperature
                                 : (uint32_t)FxDivU128By64(FxMulU64Full(weighted, 1), (uint64_t)total).quotient;
    }

    result.cell = CpeWithTemperature(CpeWithSlots(cell, slots), temperature);
    if (replace && covered == volume) {
        result.cell.words[2 + 4] &= 0xFFFFu;
        FX_UNROLL
        for (uint32_t word = 7; word < CPT_UNIFORM_WORDS; ++word)
            result.cell.words[word] = 0;
    }

    result.applied = 1;

    return result;
}

// つつく: 2700 K の熱をレベル level のセルの体積で割って足す(上限で止める)
FX_FN CpeCell CpePoke(CpeCell cell, uint32_t level) {
    const uint32_t heated = CpeTemperature(cell) + (CPE_POKE_SIXTEENTHS >> (3 * level));
    return CpeWithTemperature(cell, heated < CPE_TEMPERATURE_MAX ? heated : CPE_TEMPERATURE_MAX);
}

// --- 置き場の番地 ---

// プールのスロット slot のセル cell の 12 語の word 番目(面 A 0〜1・B 2〜5・C 6〜7・D 8〜9・E 10〜11)の語の番号
FX_FN uint32_t CpePoolWord(uint32_t slot, uint32_t cell, uint32_t word) {
    uint32_t plane = CELL_PLANE_E;
    uint32_t stride = CELL_STRIDE_E;
    uint32_t first = 10;
    if (word < 2) {
        plane = CELL_PLANE_A;
        stride = CELL_STRIDE_A;
        first = 0;
    } else if (word < 6) {
        plane = CELL_PLANE_B;
        stride = CELL_STRIDE_B;
        first = 2;
    } else if (word < 8) {
        plane = CELL_PLANE_C;
        stride = CELL_STRIDE_C;
        first = 6;
    } else if (word < 10) {
        plane = CELL_PLANE_D;
        stride = CELL_STRIDE_D;
        first = 8;
    }

    return (CptPoolByte(slot, plane, stride, cell, 0) / 4u) + (word - first);
}

template <typename Pages>
FX_FN CpeCell CpeLoadCell(Pages pages, uint32_t entry, uint32_t cell) {
    const uint32_t slot = CptEntrySlot(entry);
    CpeCell value;
    FX_UNROLL
    for (uint32_t word = 0; word < CPT_UNIFORM_WORDS; ++word) {
        if (CptEntryIsUniform(entry))
            value.words[word] = pages.Uniform((slot * CPT_UNIFORM_WORDS) + word);
        else
            value.words[word] = pages.Pool(CpePoolWord(slot, cell, word));
    }

    return value;
}

template <typename Pages>
FX_FN void CpeStoreCell(Pages pages, uint32_t slot, uint32_t cell, CpeCell value) {
    FX_UNROLL
    for (uint32_t word = 0; word < CPT_UNIFORM_WORDS; ++word)
        pages.SetPool(CpePoolWord(slot, cell, word), value.words[word]);
}

// 表の入り口がページか一様の値で、スロットの番号が置き場の中か
template <typename Pages>
FX_FN bool CpeEntryValid(Pages pages, uint32_t entry) {
    if (CptEntryIsPage(entry))
        return CptEntrySlot(entry) < pages.poolPages;

    return CptEntryIsUniform(entry) && CptEntrySlot(entry) < pages.uniformSlots;
}

// 箱のレベル 0 のセル (x, y, z) を、細かいレベルから順に表を引いて当たる真実へ(無いレベルは粗い方へ。覆われたに当たれば無し)
template <typename Pages>
FX_FN CpeAt CpeResolve(Pages pages, uint32_t x, uint32_t y, uint32_t z) {
    CpeAt at;
    at.entry = CPT_NONE;
    at.tableIndex = 0;
    at.level = 0;
    at.cell = 0;
    uint32_t done = 0;
    FX_UNROLL
    for (uint32_t level = 0; level < CPT_LEVELS; ++level) {
        if (done != 0)
            continue;

        const uint32_t cellX = x >> level;
        const uint32_t cellY = y >> level;
        const uint32_t cellZ = z >> level;
        const uint32_t index = pages.Table(level) + CptPageCoordIndex(cellX / CPT_PAGE_EDGE, cellY / CPT_PAGE_EDGE,
                                                                      cellZ / CPT_PAGE_EDGE,
                                                                      CptLevelPagesAxis(pages.pagesX, level),
                                                                      CptLevelPagesAxis(pages.pagesZ, level));
        const uint32_t entry = pages.Table(index);
        if (entry == CPT_NONE)
            continue;

        done = 1;
        if (!CpeEntryValid(pages, entry))
            continue;

        at.entry = entry;
        at.tableIndex = index;
        at.level = level;
        at.cell = CptLocalIndex(cellX % CPT_PAGE_EDGE, cellY % CPT_PAGE_EDGE, cellZ % CPT_PAGE_EDGE);
    }

    return at;
}

// --- 置く・つつくの範囲 ---

// つつく(poke = 1・中心 x・y・z)か置く(place)を箱(boxX・Y・Z セル)の中で切った範囲。箱の外・読めない置くは valid = 0
FX_FN CpeRange CpeMakeRange(uint32_t poke, uint32_t x, uint32_t y, uint32_t z, CellEditPlace place, uint32_t boxX,
                            uint32_t boxY, uint32_t boxZ) {
    CpeRange range;
    range.valid = 0;
    range.poke = poke;
    range.place = place;
    range.beginX = x;
    range.beginY = y;
    range.beginZ = z;
    range.sizeX = 1;
    range.sizeY = 1;
    range.sizeZ = 1;
    if (poke != 0) {
        range.valid = x < boxX && y < boxY && z < boxZ ? 1u : 0u;
        return range;
    }

    if (place.valid == 0 || place.x >= boxX || place.y >= boxY || place.z >= boxZ)
        return range;

    const uint32_t endX = CellEditPlaceEnd(place.x, place.extentX);
    const uint32_t endY = CellEditPlaceEnd(place.y, place.extentY);
    const uint32_t endZ = CellEditPlaceEnd(place.z, place.extentZ);
    range.beginX = CellEditPlaceBegin(place.x, place.extentX);
    range.beginY = CellEditPlaceBegin(place.y, place.extentY);
    range.beginZ = CellEditPlaceBegin(place.z, place.extentZ);
    range.sizeX = (endX < boxX ? endX : boxX) - range.beginX;
    range.sizeY = (endY < boxY ? endY : boxY) - range.beginY;
    range.sizeZ = (endZ < boxZ ? endZ : boxZ) - range.beginZ;
    range.valid = 1;

    return range;
}

FX_FN uint32_t CpeRangeVolume(CpeRange range) {
    return range.valid != 0 ? range.sizeX * range.sizeY * range.sizeZ : 0u;
}

// 範囲の通し番号 i のセル(x が速い)
FX_FN uint32_t CpeRangeX(CpeRange range, uint32_t i) {
    return range.beginX + (i % range.sizeX);
}

FX_FN uint32_t CpeRangeY(CpeRange range, uint32_t i) {
    return range.beginY + ((i / range.sizeX) % range.sizeY);
}

FX_FN uint32_t CpeRangeZ(CpeRange range, uint32_t i) {
    return range.beginZ + (i / (range.sizeX * range.sizeY));
}

FX_FN bool CpeRangeCovers(CpeRange range, uint32_t x, uint32_t y, uint32_t z) {
    return range.poke != 0 || CellEditPlaceCovers(range.place, x, y, z);
}

// --- 1. 一様なページを使い始める(1 つのコマンドの初めに 1 スレッドで)---
// 形が覆うセルの当たる先が一様なら、空いているプールのスロット(番号の小さい順)を取り、表をそのスロットのページに・器の見出しを
// 使い始めた印(CP_FLAG_IN_USE・密な並びは 0)にして、list に (スロット, 一様の値のスロット) を足す(セルの写しは 2. で)。
// スロットが尽きたら一様のまま(そのページには当てない)。Pages の約束 + List の約束(Count・Add)
template <typename Pages, typename List>
FX_FN void CpePlanMaterialize(Pages pages, List list, CpeRange range) {
    uint32_t nextFree = 0;
    const uint32_t volume = CpeRangeVolume(range);
    for (uint32_t i = 0; i < volume; ++i) {
        const uint32_t x = CpeRangeX(range, i);
        const uint32_t y = CpeRangeY(range, i);
        const uint32_t z = CpeRangeZ(range, i);
        if (!CpeRangeCovers(range, x, y, z))
            continue;

        const CpeAt at = CpeResolve(pages, x, y, z);
        if (!CptEntryIsUniform(at.entry) || at.entry == CPT_NONE || list.Count() >= CPE_MATERIALIZE_MAX)
            continue;

        while (nextFree < pages.poolPages && (pages.Side(CpSideWord(nextFree, CP_H_FLAGS)) & CP_FLAG_IN_USE) != 0)
            ++nextFree;

        if (nextFree >= pages.poolPages)
            continue;

        for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
            pages.SetSide(CpSideWord(nextFree, word), word == CP_H_FLAGS ? CP_FLAG_IN_USE : 0u);

        pages.SetTable(at.tableIndex, CptMakePageEntry(nextFree));
        list.Add(nextFree, CptEntrySlot(at.entry));
    }
}

// 2. 使い始めたページ slot のセル cell に一様の値 uniformSlot を写す(全部のスレッドで分けて)
template <typename Pages>
FX_FN void CpeMaterializeCell(Pages pages, uint32_t slot, uint32_t uniformSlot, uint32_t cell) {
    CpeStoreCell(pages, slot, cell, CpeLoadCell(pages, CptMakeUniformEntry(uniformSlot), 0));
}

// 3. 範囲の通し番号 i のセルに当てる(セルどうしは互いに読まない = スレッドの分け方に依らない)。当てたら true。
// 粗いセルは、そのセルと範囲の重なりの最小の角を受け持つ i だけが、重なりの中で形が覆うレベル 0 のセルを数えて 1 回当てる
template <typename Pages>
FX_FN bool CpeApplyRangeCell(Pages pages, CpeRange range, uint32_t i) {
    const uint32_t x = CpeRangeX(range, i);
    const uint32_t y = CpeRangeY(range, i);
    const uint32_t z = CpeRangeZ(range, i);
    const CpeAt at = CpeResolve(pages, x, y, z);
    if (at.entry == CPT_NONE || !CptEntryIsPage(at.entry))
        return false;

    // --- 粗いセルの受け持ちと、形が覆うレベル 0 のセルの数 ---
    const uint32_t lowX = (x >> at.level) << at.level;
    const uint32_t lowY = (y >> at.level) << at.level;
    const uint32_t lowZ = (z >> at.level) << at.level;
    const uint32_t cornerX = lowX > range.beginX ? lowX : range.beginX;
    const uint32_t cornerY = lowY > range.beginY ? lowY : range.beginY;
    const uint32_t cornerZ = lowZ > range.beginZ ? lowZ : range.beginZ;
    if (x != cornerX || y != cornerY || z != cornerZ)
        return false;

    const uint32_t edge = 1u << at.level;
    const uint32_t endX = lowX + edge < range.beginX + range.sizeX ? lowX + edge : range.beginX + range.sizeX;
    const uint32_t endY = lowY + edge < range.beginY + range.sizeY ? lowY + edge : range.beginY + range.sizeY;
    const uint32_t endZ = lowZ + edge < range.beginZ + range.sizeZ ? lowZ + edge : range.beginZ + range.sizeZ;
    uint32_t covered = 0;
    for (uint32_t cz = cornerZ; cz < endZ; ++cz) {
        for (uint32_t cy = cornerY; cy < endY; ++cy) {
            for (uint32_t cx = cornerX; cx < endX; ++cx)
                covered += CpeRangeCovers(range, cx, cy, cz) ? 1u : 0u;
        }
    }

    if (covered == 0)
        return false;

    // --- 当てる ---
    const uint32_t slot = CptEntrySlot(at.entry);
    const CpeCell before = CpeLoadCell(pages, at.entry, at.cell);
    if (range.poke != 0) {
        CpeStoreCell(pages, slot, at.cell, CpePoke(before, at.level));
        return true;
    }

    const CpePlaced placed = CpeApplyPlace(before, range.place, at.level, covered);
    if (placed.applied == 0)
        return false;

    CpeStoreCell(pages, slot, at.cell, placed.cell);
    return true;
}

// --- 要約・見る体積・付け替え ---

// 物質の印(Masks の約束 Mask(word))の kind(CPE_MASK_*)の物質の量の和(そのセルの単位)
template <typename Masks>
FX_FN uint32_t CpeMarkedUnits(Masks masks, CpeCell cell, uint32_t kind) {
    const CpeSlots slots = CpeUnpack(cell);
    uint32_t total = 0;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const uint32_t species = slots.id[i];
        const uint32_t word = masks.Mask((kind * CPE_MASK_WORDS) + (species >> 5));
        total += species != 0 && ((word >> (species & 31u)) & 1u) != 0 ? slots.units[i] : 0u;
    }

    return total;
}

// 表の番号 index のレベル(頭の語 = レベルごとの始まり)
template <typename Pages>
FX_FN uint32_t CpeLevelOfIndex(Pages pages, uint32_t index) {
    uint32_t level = 0;
    FX_UNROLL
    for (uint32_t finer = 1; finer < CPT_LEVELS; ++finer)
        level = index >= pages.Table(finer) ? finer : level;

    return level;
}

// 見る体積の 1 セル(箱のレベル 0 のセル。粗いセルの量は体積の割合なので同じ数・温度は mK)。見る物質は表の ID
template <typename Pages, typename Masks>
FX_FN CpeViewValues CpeViewCell(Pages pages, Masks masks, uint32_t x, uint32_t y, uint32_t z, uint32_t species0,
                                uint32_t species1, uint32_t species2) {
    CpeViewValues view;
    view.temperature = 0;
    view.amount0 = 0;
    view.amount1 = 0;
    view.amount2 = 0;
    view.solid = 0;
    const CpeAt at = CpeResolve(pages, x, y, z);
    if (at.entry == CPT_NONE)
        return view;

    const CpeCell cell = CpeLoadCell(pages, at.entry, at.cell);
    const CpeSlots slots = CpeUnpack(cell);
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const uint32_t species = slots.id[i];
        view.amount0 += species != 0 && species == species0 ? slots.units[i] : 0u;
        view.amount1 += species != 0 && species == species1 ? slots.units[i] : 0u;
        view.amount2 += species != 0 && species == species2 ? slots.units[i] : 0u;
    }

    view.temperature = slots.id[0] != 0 ? CpeMilliKelvinFromTemperature(CpeTemperature(cell)) : 0u;
    view.solid = 2 * CpeMarkedUnits(masks, cell, CPE_MASK_SOLID) >= CPE_UNITS_FULL ? 1u : 0u;

    return view;
}

// 物質の付け替え(表の差し替え。Remap の約束 NewId(old) = 新しい表の ID。消える物質の無い差し替えだけ = GpuWorld が確かめる)
template <typename Remap>
FX_FN CpeCell CpeRemapCell(Remap remap, CpeCell cell) {
    CpeSlots slots = CpeUnpack(cell);
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i)
        slots.id[i] = slots.id[i] != 0 ? remap.NewId(slots.id[i]) : 0u;

    return CpeWithSlots(cell, CpeSortSlots(slots));
}

CPE_NAMESPACE_END

#endif  // BICAMERAL_CELL_PAGE_EDIT_HLSLI
