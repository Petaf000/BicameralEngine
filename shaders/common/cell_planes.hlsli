// cell_planes.hlsli — 1 セル 48 B のページ(8³)の面 A〜E の登録(T-1651・ADR-0644・design-gpuworld-pages §2・design-cells §1.1〜§1.3)。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。
//
// 面の並びは登録の順(CellPlaneFieldDesc の番号の順)から state_field.hlsli の SfPlaceOnPage が計算する(ADR-0548 の 2)。
// シェーダーが読む番地の定数(CELL_PLANE_*・CELL_C_* など)は、登録から出る値と同じであることを C++ のコンパイル時に確かめる
// (下の static_assert)。手で書いた別の番地(液体の LQ_PLANE_*・試作の CP_PLANE_* / SP_PLANE_*)は tests/cell_plane_layout_test.cpp が
// ファイルの文字から読んで突き合わせる(番地の二重持ちを登録 1 つにする途中。液体のファイルは段 7 で寄せる = 設計 §5)。
//
// 並び(ADR-0585・T-1519 の並び。面 C の余りは 0 B):
//   A  8 B: 物質 ID u8 × 8(ID の昇順・空きは後ろ)
//   B 16 B: 量 u16 × 8(1.0 = 60000)
//   C  8 B: 温度 u16(1/16 K)| 液体の P の暖めた始まり f16 | 気体の揺れの成分 q f16 | 気体の前の小刻みの Δp' f16
//   D  8 B: 気体の面の速さ f16 × 3(+ 側の 3 面)| 気体の圧のずれ p' f16
//   E  8 B: 液体の面の速さ f16 × 3 | 印 u16
// 気体の値(soft_air.hlsli の Q20・Q10 の整数)は f16_pack.hlsli の F16NearestFromFixed / FixedFromF16Bits で詰めて戻す。
#ifndef BICAMERAL_CELL_PLANES_HLSLI
#define BICAMERAL_CELL_PLANES_HLSLI

#include "state_field.hlsli"

#ifdef __cplusplus
#define CELL_PLANES_NAMESPACE_BEGIN      \
    namespace bicameral::cell_planes {   \
        using namespace ::bicameral::fx; \
        using namespace ::bicameral::state_field;
#define CELL_PLANES_NAMESPACE_END }
#else
#define CELL_PLANES_NAMESPACE_BEGIN
#define CELL_PLANES_NAMESPACE_END
#endif

CELL_PLANES_NAMESPACE_BEGIN

// --- 欄の番号(登録の順 = 並びの順)---
FX_CONST uint32_t CELL_FIELD_SPECIES = 0;              // A 物質 ID u8 × 8
FX_CONST uint32_t CELL_FIELD_AMOUNT = 1;               // B 量 u16 × 8
FX_CONST uint32_t CELL_FIELD_TEMPERATURE = 2;          // C 温度 u16
FX_CONST uint32_t CELL_FIELD_LIQUID_WARM = 3;          // C 液体の P の暖めた始まり f16
FX_CONST uint32_t CELL_FIELD_GAS_OSCILLATION = 4;      // C 気体の q f16
FX_CONST uint32_t CELL_FIELD_GAS_PREVIOUS_CHANGE = 5;  // C 気体の前の Δp' f16
FX_CONST uint32_t CELL_FIELD_GAS_FACE_SPEED = 6;       // D 気体の面の速さ f16 × 3
FX_CONST uint32_t CELL_FIELD_GAS_PRESSURE = 7;         // D 気体の圧のずれ p' f16
FX_CONST uint32_t CELL_FIELD_LIQUID_FACE_SPEED = 8;    // E 液体の面の速さ f16 × 3
FX_CONST uint32_t CELL_FIELD_MARK = 9;                 // E 印 u16
FX_CONST uint32_t CELL_FIELD_COUNT = 10;

// --- シェーダーが読む番地(登録から出る値と同じ。下の static_assert)---
FX_CONST uint32_t CELL_PAGE_CELLS = 512;
FX_CONST uint32_t CELL_BYTES = 48;
FX_CONST uint32_t CELL_PAGE_BYTES = 24576;  // 24 KB
FX_CONST uint32_t CELL_PLANE_A = 0;         // 頁の中の面の始まり(B)
FX_CONST uint32_t CELL_PLANE_B = 4096;
FX_CONST uint32_t CELL_PLANE_C = 12288;
FX_CONST uint32_t CELL_PLANE_D = 16384;
FX_CONST uint32_t CELL_PLANE_E = 20480;
FX_CONST uint32_t CELL_STRIDE_A = 8;  // 面の 1 セルの大きさ(B)
FX_CONST uint32_t CELL_STRIDE_B = 16;
FX_CONST uint32_t CELL_STRIDE_C = 8;
FX_CONST uint32_t CELL_STRIDE_D = 8;
FX_CONST uint32_t CELL_STRIDE_E = 8;
FX_CONST uint32_t CELL_C_TEMPERATURE = 0;  // 面 C の 1 セルの中の始まり(B)
FX_CONST uint32_t CELL_C_LIQUID_WARM = 2;
FX_CONST uint32_t CELL_C_GAS_OSCILLATION = 4;
FX_CONST uint32_t CELL_C_GAS_PREVIOUS_CHANGE = 6;
FX_CONST uint32_t CELL_D_GAS_FACE_SPEED = 0;  // 面 D
FX_CONST uint32_t CELL_D_GAS_PRESSURE = 6;
FX_CONST uint32_t CELL_E_LIQUID_FACE_SPEED = 0;  // 面 E
FX_CONST uint32_t CELL_E_MARK = 6;

// --- 登録(1 行 = 1 欄。真実・ハッシュに入る・頁の面)---
FX_FN SfFieldDesc CellPlaneFieldDesc(uint32_t field) {
    const uint32_t truth = SF_FLAG_HASHED | SF_FLAG_PAGE_PLANE;
    if (field == CELL_FIELD_SPECIES)
        return SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME, truth, 8u);

    if (field == CELL_FIELD_AMOUNT)
        return SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_VOLUME, truth | SF_FLAG_CONSERVED,
                               8u);

    if (field == CELL_FIELD_TEMPERATURE)
        return SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1u);

    if (field == CELL_FIELD_GAS_FACE_SPEED || field == CELL_FIELD_LIQUID_FACE_SPEED)
        return SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3u);

    if (field == CELL_FIELD_MARK)
        return SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1u);

    // 液体の P の暖めた始まり・気体の q・前の Δp'・p'(f16 × 1)
    return SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1u);
}

// 欄の置き場(シェーダーが読む番地の定数で書いたもの。登録から出る値と同じ = static_assert)
FX_FN SfPlaneSlot CellPlaneSlot(uint32_t field) {
    SfPlaneSlot slot;
    slot.plane = 0u;
    slot.pageOffsetBytes = CELL_PLANE_A;
    slot.strideBytes = CELL_STRIDE_A;
    slot.cellOffsetBytes = 0u;
    if (field == CELL_FIELD_AMOUNT) {
        slot.plane = 1u;
        slot.pageOffsetBytes = CELL_PLANE_B;
        slot.strideBytes = CELL_STRIDE_B;
    } else if (field >= CELL_FIELD_TEMPERATURE && field <= CELL_FIELD_GAS_PREVIOUS_CHANGE) {
        slot.plane = 2u;
        slot.pageOffsetBytes = CELL_PLANE_C;
        slot.strideBytes = CELL_STRIDE_C;
        slot.cellOffsetBytes = field == CELL_FIELD_TEMPERATURE       ? CELL_C_TEMPERATURE
                               : field == CELL_FIELD_LIQUID_WARM     ? CELL_C_LIQUID_WARM
                               : field == CELL_FIELD_GAS_OSCILLATION ? CELL_C_GAS_OSCILLATION
                                                                     : CELL_C_GAS_PREVIOUS_CHANGE;
    } else if (field == CELL_FIELD_GAS_FACE_SPEED || field == CELL_FIELD_GAS_PRESSURE) {
        slot.plane = 3u;
        slot.pageOffsetBytes = CELL_PLANE_D;
        slot.strideBytes = CELL_STRIDE_D;
        slot.cellOffsetBytes = field == CELL_FIELD_GAS_FACE_SPEED ? CELL_D_GAS_FACE_SPEED : CELL_D_GAS_PRESSURE;
    } else if (field == CELL_FIELD_LIQUID_FACE_SPEED || field == CELL_FIELD_MARK) {
        slot.plane = 4u;
        slot.pageOffsetBytes = CELL_PLANE_E;
        slot.strideBytes = CELL_STRIDE_E;
        slot.cellOffsetBytes = field == CELL_FIELD_LIQUID_FACE_SPEED ? CELL_E_LIQUID_FACE_SPEED : CELL_E_MARK;
    }

    return slot;
}

#ifdef __cplusplus
// 登録の順に SfPlaceOnPage で積んだ並びが、上の番地の定数と全部同じか(コンパイル時)
constexpr bool CellPlanesMatchRegistration() {
    SfPlaneCursor cursor = SfMakePlaneCursor();
    for (uint32_t field = 0; field < CELL_FIELD_COUNT; ++field) {
        const SfFieldDesc desc = CellPlaneFieldDesc(field);
        const SfPlaneSlot placed = SfPlaneSlotOf(cursor, desc);
        const SfPlaneSlot written = CellPlaneSlot(field);
        if (!SfDescValid(desc) || placed.plane != written.plane || placed.pageOffsetBytes != written.pageOffsetBytes ||
            placed.strideBytes != written.strideBytes || placed.cellOffsetBytes != written.cellOffsetBytes)
            return false;

        cursor = SfPlaceOnPage(cursor, desc);
    }

    return cursor.planeCount == 5u && SfPlaneCellBytes(cursor) == CELL_BYTES &&
           SfPlanePageBytes(cursor) == CELL_PAGE_BYTES && CELL_PAGE_CELLS == SF_PAGE_CELLS;
}

static_assert(CellPlanesMatchRegistration(), "cell_planes.hlsli: 番地の定数が登録(SfPlaceOnPage)の並びと違う");
#endif

CELL_PLANES_NAMESPACE_END

#endif  // BICAMERAL_CELL_PLANES_HLSLI
