// cell_page_table.hlsli — 新しい世界(GpuWorld)の真実のセルの「レベルごとのページの表」と、ページのプール・一様の値の番地
// (T-1652・ADR-0648・design-gpuworld-pages §1.2・§4 の段 2)。HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。
//
// 表の並びは液体のコアの pageOf(shaders/sim/liquid_pressure.hlsli の LQ_LEVELS・PageCoordIndex)と同じ:
//   [頭 CPT_LEVELS 語 = レベルごとの表の始まり(無いレベルは CPT_NONE)][レベル 0 の表][レベル 1 の表]…
//   レベル L の表 = そのレベルのページの位置 x + X (z + Z y)(X・Z はそのレベルのページの数)→ 表の入り口 1 語。
//   レベル L のページの数 = レベル 0 の数を 2^L で割って切り上げ。セルの辺 = レベル 0 の辺 × 2^L。
// 表の入り口 1 語(上の 2 bit が種類):
//   00 = ページ(下の 30 bit = ページのプールの番号。液体の pageOf の値と同じ意味)/ 10 = 一様(下の 30 bit = 一様の値のスロット)/
//   CPT_COVERED = 覆われた(細かいレベルが真実)/ CPT_NONE = 無い(液体の LQ_NONE と同じ値)。
//   液体のコアは今「CPT_NONE でなければプールの番号」と読む。液体を GpuWorld の表へ繋ぐ時(段 7 = T-1647)に、液体の側を
//   CptEntryIsPage で読む形へ寄せ、液体の側の表の定義をここへ寄せる(液体のファイルは段 7 まで変えない = 設計 §5)。
// ページのプール: スロット s = CELL_PAGE_BYTES(24 KB)の塊。中の並びは cell_planes.hlsli の面 A〜E(SoA)。
//   スロットの番号は器(cell_page_store.hlsli)のページの番号と同じ(見出し・F0・預かり・p' の基準 CP_SIDE_GAS_PRESSURE_BASE を同じ番号で引く)。
// 一様の値: スロット 1 つ = 1 セルの 48 B(CPT_UNIFORM_WORDS 語)を面 A・B・C・D・E の順に詰めたもの(ページの全部のセルがこの値)。
// ページの中のセルの番号 = (z × 8 + y)× 8 + x(液体の LocalIndex と同じ)。
#ifndef BICAMERAL_CELL_PAGE_TABLE_HLSLI
#define BICAMERAL_CELL_PAGE_TABLE_HLSLI

#include "cell_planes.hlsli"

#ifdef __cplusplus
#define CPT_NAMESPACE_BEGIN              \
    namespace bicameral::cell_table {    \
        using namespace ::bicameral::fx; \
        using namespace ::bicameral::cell_planes;
#define CPT_NAMESPACE_END }
#else
#define CPT_NAMESPACE_BEGIN
#define CPT_NAMESPACE_END
#endif

CPT_NAMESPACE_BEGIN

FX_CONST uint32_t CPT_LEVELS = 4;  // 表のレベルの数(0 = 一番細かい。液体の LQ_LEVELS と同じ)
FX_CONST uint32_t CPT_PAGE_EDGE = 8;

// --- 表の入り口 ---
FX_CONST uint32_t CPT_NONE = 0xFFFFFFFFu;     // 無い(液体の LQ_NONE と同じ)
FX_CONST uint32_t CPT_COVERED = 0xFFFFFFFEu;  // 覆われた: 細かいレベルが真実
FX_CONST uint32_t CPT_KIND_SHIFT = 30;
FX_CONST uint32_t CPT_KIND_PAGE = 0u;     // 上の 2 bit = 00
FX_CONST uint32_t CPT_KIND_UNIFORM = 2u;  // 上の 2 bit = 10
FX_CONST uint32_t CPT_KIND_SPECIAL = 3u;  // 上の 2 bit = 11(CPT_NONE・CPT_COVERED)
FX_CONST uint32_t CPT_SLOT_MASK = 0x3FFFFFFFu;

FX_FN uint32_t CptMakePageEntry(uint32_t slot) {
    return slot & CPT_SLOT_MASK;
}

FX_FN uint32_t CptMakeUniformEntry(uint32_t slot) {
    return (CPT_KIND_UNIFORM << CPT_KIND_SHIFT) | (slot & CPT_SLOT_MASK);
}

FX_FN uint32_t CptEntryKind(uint32_t entry) {
    return entry >> CPT_KIND_SHIFT;
}

FX_FN bool CptEntryIsPage(uint32_t entry) {
    return CptEntryKind(entry) == CPT_KIND_PAGE;
}

FX_FN bool CptEntryIsUniform(uint32_t entry) {
    return CptEntryKind(entry) == CPT_KIND_UNIFORM;
}

FX_FN uint32_t CptEntrySlot(uint32_t entry) {
    return entry & CPT_SLOT_MASK;
}

// --- 表の番地(軸ごと。レベル 0 のページの数 pages0)---
FX_FN uint32_t CptLevelPagesAxis(uint32_t pages0, uint32_t level) {
    return (pages0 + ((1u << level) - 1u)) >> level;
}

FX_FN uint32_t CptLevelPageCount(uint32_t pagesX0, uint32_t pagesY0, uint32_t pagesZ0, uint32_t level) {
    return CptLevelPagesAxis(pagesX0, level) * CptLevelPagesAxis(pagesY0, level) * CptLevelPagesAxis(pagesZ0, level);
}

// 頭 + 全部のレベルの表の語の数
FX_FN uint32_t CptTableWords(uint32_t pagesX0, uint32_t pagesY0, uint32_t pagesZ0) {
    uint32_t words = CPT_LEVELS;
    for (uint32_t level = 0; level < CPT_LEVELS; ++level)
        words += CptLevelPageCount(pagesX0, pagesY0, pagesZ0, level);

    return words;
}

// レベル level の表の始まり(全部のレベルを持つ並び。頭の語に書く値)
FX_FN uint32_t CptLevelStart(uint32_t pagesX0, uint32_t pagesY0, uint32_t pagesZ0, uint32_t level) {
    uint32_t start = CPT_LEVELS;
    for (uint32_t finer = 0; finer < CPT_LEVELS; ++finer) {
        if (finer < level)
            start += CptLevelPageCount(pagesX0, pagesY0, pagesZ0, finer);
    }

    return start;
}

// レベルの中のページの位置(液体の PageCoordIndex と同じ x + X (z + Z y))
FX_FN uint32_t CptPageCoordIndex(uint32_t x, uint32_t y, uint32_t z, uint32_t pagesX, uint32_t pagesZ) {
    return x + pagesX * (z + pagesZ * y);
}

// ページの中のセルの番号(液体の LocalIndex と同じ)
FX_FN uint32_t CptLocalIndex(uint32_t x, uint32_t y, uint32_t z) {
    return (z * CPT_PAGE_EDGE + y) * CPT_PAGE_EDGE + x;
}

// --- ページのプールの番地(B)---
FX_FN uint32_t CptPoolByte(uint32_t slot, uint32_t planeOffsetBytes, uint32_t strideBytes, uint32_t cell,
                           uint32_t cellOffsetBytes) {
    return slot * CELL_PAGE_BYTES + planeOffsetBytes + cell * strideBytes + cellOffsetBytes;
}

// --- 一様の値(1 セルの 48 B を面 A・B・C・D・E の順に詰めた 12 語)---
FX_CONST uint32_t CPT_UNIFORM_WORDS = CELL_BYTES / 4u;  // 12
FX_CONST uint32_t CPT_UNIFORM_A = 0;                    // 一様の値の中の面の始まり(B)
FX_CONST uint32_t CPT_UNIFORM_B = CELL_STRIDE_A;
FX_CONST uint32_t CPT_UNIFORM_C = CPT_UNIFORM_B + CELL_STRIDE_B;
FX_CONST uint32_t CPT_UNIFORM_D = CPT_UNIFORM_C + CELL_STRIDE_C;
FX_CONST uint32_t CPT_UNIFORM_E = CPT_UNIFORM_D + CELL_STRIDE_D;

FX_FN uint32_t CptUniformByte(uint32_t slot, uint32_t uniformOffsetBytes) {
    return slot * CELL_BYTES + uniformOffsetBytes;
}

#ifdef __cplusplus
static_assert(CPT_UNIFORM_E + CELL_STRIDE_E == CELL_BYTES, "cell_page_table.hlsli: 一様の値が 1 セルの 48 B と違う");
static_assert(CPT_LEVELS == 4u, "cell_page_table.hlsli: 液体の pageOf の頭(LQ_LEVELS = 4)と同じ");
#endif

CPT_NAMESPACE_END

#endif  // BICAMERAL_CELL_PAGE_TABLE_HLSLI
