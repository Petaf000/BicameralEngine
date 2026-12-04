// physics_object_ldlt.hlsli — 物の連立(物ごとの直接の解き。ADR-0549・ADR-0591 の (B2))の整数の式。HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。
// 試作(T-1425・O-2c。tools/physics_lab の object_fixed・object_direct_gpu)から、エンジンの物の物理の CPU の手本(engine/src/sim/physics_object.cpp。
// T-1555 本 4)に使うために shaders/common へ移した。GPU の物の連立(本 5)もここの式を使う。
// 物の連立(6×6 のブロックの疎な対称正定値)を、ブロックの LDLᵀ(L の対角のブロックは単位の下三角 L̃・D は 6 つずつの対角)で解く。
//   値の尺度: 左辺は各自由度を 2 の冪でずらして対角を [2^40, 2^42) に揃えた整数(physics_object.cpp・object_fixed.cpp)。L・L̃ は Q30。W = L D は値の尺度。
//   D で割る所は、対角の分解で D ごとに 1 回だけ逆数 R = floor(2^(62 + msb D) / D) を作り、掛け算とずらしにする
//   (割り算は GPU で重い。丸めは割り算と少し違うが、CPU と GPU で同じ式なのでビット単位で同じ)。
//   和はいつも 128bit のまま足して(厳密なので足す順は結果に効かない)、最後に 1 回だけ 0 方向へ切り捨てて 30 ずらす。
// 浮動小数点は使わない。
#ifndef BICAMERAL_OBJECT_LDLT_HLSLI
#define BICAMERAL_OBJECT_LDLT_HLSLI

#include "common/fixed.hlsli"

#ifdef __cplusplus
#include <array>
#define OBJ_NAMESPACE_BEGIN            \
    namespace bicameral::object_ldlt { \
        using namespace ::bicameral::fx;
#define OBJ_NAMESPACE_END }
#else
#define OBJ_NAMESPACE_BEGIN
#define OBJ_NAMESPACE_END
#endif

OBJ_NAMESPACE_BEGIN

FX_CONST uint32_t OBJ_FACTOR_SHIFT = 30;       // L・L̃ の Q
FX_CONST uint32_t OBJ_SOLUTION_SHIFT = 32;     // 解(D⁻¹ の後)の Q
FX_CONST uint32_t OBJ_PIVOT_FLOOR_SHIFT = 24;  // 消去の後の対角が元の対角のこの分の 1 より小さい向きは解かない

#ifdef __cplusplus
using ObjBlock = std::array<int64_t, 36>;
using ObjRow = std::array<int64_t, 6>;
#define OBJ_AT(array, i) array[i]
#else
struct ObjBlock {
    int64_t v[36];
};

struct ObjRow {
    int64_t v[6];
};

#define OBJ_AT(array, i) array.v[i]
#endif

// 対角のブロックの分解(L̃ は Q30 の単位の下三角。対角の 1 は持たない。pivots が 0 の向きは解かない)
struct ObjDiagonalFactor {
    ObjBlock lower;
    ObjRow pivots;
    ObjRow reciprocals;  // floor(2^(62 + msb D) / D)(D が 0 なら 0)
};

#ifdef __cplusplus
FX_FN ObjRow ObjZeroRow() {
    return ObjRow{};
}
#else
ObjRow ObjZeroRow() {
    return (ObjRow)0;
}
#endif

// --- 符号つきの 128bit(2 の補数のまま足し、最後に 1 回だけずらす)---
FX_FN FxU128 ObjWideAdd(FxU128 a, FxU128 b) {
    FxU128 sum;
    sum.lo = a.lo + b.lo;
    sum.hi = a.hi + b.hi + (sum.lo < a.lo ? (uint64_t)1 : (uint64_t)0);

    return sum;
}

FX_FN FxU128 ObjWideZero() {
    FxU128 zero;
    zero.hi = 0;
    zero.lo = 0;

    return zero;
}

FX_FN FxU128 ObjWideNegate(FxU128 value) {
    FxU128 negated;
    negated.lo = ~value.lo + 1;
    negated.hi = ~value.hi + (negated.lo == 0 ? (uint64_t)1 : (uint64_t)0);

    return negated;
}

// 和 += a × b
FX_FN FxU128 ObjWideMulAdd(FxU128 sum, int64_t a, int64_t b) {
    return ObjWideAdd(sum, FxMulS64Full(a, b));
}

// 右へ shift ずらして int64 へ(0 方向へ切り捨て)
FX_FN int64_t ObjWideShift(FxU128 value, uint32_t shift) {
    const bool negative = (value.hi >> 63) != 0;
    FxU128 magnitude = value;
    if (negative)
        magnitude = ObjWideNegate(value);

    return FxApplySign(FxShiftRightU128(magnitude, shift), negative);
}

// 値 − (和 >> 30)
FX_FN int64_t ObjSubtractSum(int64_t value, FxU128 sum) {
    return value - ObjWideShift(sum, OBJ_FACTOR_SHIFT);
}

// 正の D の逆数 floor(2^(62 + msb D) / D)(2^61 より大きく 2^62 以下)
FX_FN int64_t ObjReciprocal(int64_t pivot) {
    const uint32_t top = 62 + FxMsbU64((uint64_t)pivot);
    FxU128 numerator;
    numerator.hi = top >= 64 ? (uint64_t)1 << (top - 64) : (uint64_t)0;
    numerator.lo = top >= 64 ? (uint64_t)0 : (uint64_t)1 << top;

    return (int64_t)FxDivU128By64(numerator, (uint64_t)pivot).quotient;
}

// value × 2^shift / D(逆数の掛け算。D が 0 なら 0)
FX_FN int64_t ObjDividePivot(int64_t value, int64_t pivot, int64_t reciprocal, uint32_t shift) {
    if (pivot == 0)
        return 0;

    return FxMulShiftS64(value, reciprocal, 62 + FxMsbU64((uint64_t)pivot) - shift);
}

// 対角のブロック(下三角を読む)を L̃ D L̃ᵀ に分解する
FX_FN ObjDiagonalFactor ObjFactorDiagonal(FX_IN(ObjBlock) s) {
    ObjDiagonalFactor factor;
    ObjBlock scaled;  // L̃ D(値の尺度)
    FX_UNROLL for (uint32_t z = 0; z < 36; ++z) {
        OBJ_AT(factor.lower, z) = 0;
        OBJ_AT(scaled, z) = 0;
    }

    FX_UNROLL for (uint32_t p = 0; p < 6; ++p) {
        OBJ_AT(factor.pivots, p) = 0;
        OBJ_AT(factor.reciprocals, p) = 0;
    }

    FX_UNROLL for (uint32_t i = 0; i < 6; ++i) {
        FX_UNROLL for (uint32_t j = 0; j < 6; ++j) {
            if (j < i) {
                FxU128 sum = ObjWideZero();
                FX_UNROLL for (uint32_t m = 0; m < 6; ++m) {
                    if (m < j)
                        sum = ObjWideMulAdd(sum, OBJ_AT(factor.lower, i * 6 + m), OBJ_AT(scaled, j * 6 + m));
                }

                const int64_t value = ObjSubtractSum(OBJ_AT(s, i * 6 + j), sum);
                OBJ_AT(scaled, i * 6 + j) = value;
                OBJ_AT(factor.lower, i * 6 + j) = ObjDividePivot(value, OBJ_AT(factor.pivots, j),
                                                                 OBJ_AT(factor.reciprocals, j), OBJ_FACTOR_SHIFT);
            }
        }

        FxU128 sum = ObjWideZero();
        FX_UNROLL for (uint32_t m = 0; m < 6; ++m) {
            if (m < i)
                sum = ObjWideMulAdd(sum, OBJ_AT(factor.lower, i * 6 + m), OBJ_AT(scaled, i * 6 + m));
        }

        const int64_t pivot = ObjSubtractSum(OBJ_AT(s, i * 6 + i), sum);
        const int64_t pivotFloor = OBJ_AT(s, i * 6 + i) >> OBJ_PIVOT_FLOOR_SHIFT;
        if (pivot > pivotFloor) {
            OBJ_AT(factor.pivots, i) = pivot;
            OBJ_AT(factor.reciprocals, i) = ObjReciprocal(pivot);
        }
    }

    return factor;
}

// 下のブロックの 1 行 s から w(w L̃ᵀ = s。値の尺度)を作る。L の行は ObjLowerFromW
FX_FN ObjRow ObjSolveRowW(FX_IN(ObjDiagonalFactor) factor, FX_IN(ObjRow) s) {
    ObjRow w = ObjZeroRow();
    FX_UNROLL for (uint32_t t = 0; t < 6; ++t) {
        FxU128 sum = ObjWideZero();
        FX_UNROLL for (uint32_t u = 0; u < 6; ++u) {
            if (u < t)
                sum = ObjWideMulAdd(sum, OBJ_AT(factor.lower, t * 6 + u), OBJ_AT(w, u));
        }

        OBJ_AT(w, t) = ObjSubtractSum(OBJ_AT(s, t), sum);
    }

    return w;
}

// L の行 = w D⁻¹(Q30。解かない向きは 0)
FX_FN ObjRow ObjLowerFromW(FX_IN(ObjDiagonalFactor) factor, FX_IN(ObjRow) w) {
    ObjRow l = ObjZeroRow();
    FX_UNROLL for (uint32_t t = 0; t < 6; ++t) {
        OBJ_AT(l, t) = ObjDividePivot(OBJ_AT(w, t), OBJ_AT(factor.pivots, t), OBJ_AT(factor.reciprocals, t),
                                      OBJ_FACTOR_SHIFT);
    }

    return l;
}

// 前の代入の終わり: c(右辺 − 前の列の和)から L̃ z = c を解き、y = z D⁻¹(Q32)も返す
struct ObjForward {
    ObjRow z;
    ObjRow y;
};

FX_FN ObjForward ObjForwardDiagonal(FX_IN(ObjDiagonalFactor) factor, FX_IN(ObjRow) c) {
    ObjForward result;
    result.z = ObjZeroRow();
    result.y = ObjZeroRow();
    FX_UNROLL for (uint32_t i = 0; i < 6; ++i) {
        FxU128 sum = ObjWideZero();
        FX_UNROLL for (uint32_t u = 0; u < 6; ++u) {
            if (u < i)
                sum = ObjWideMulAdd(sum, OBJ_AT(factor.lower, i * 6 + u), OBJ_AT(result.z, u));
        }

        OBJ_AT(result.z, i) = ObjSubtractSum(OBJ_AT(c, i), sum);
        OBJ_AT(result.y, i) = ObjDividePivot(OBJ_AT(result.z, i), OBJ_AT(factor.pivots, i),
                                             OBJ_AT(factor.reciprocals, i), OBJ_SOLUTION_SHIFT);
    }

    return result;
}

// 後ろの代入の終わり: c(y − 後ろの列の和)から L̃ᵀ x = c を解く
FX_FN ObjRow ObjBackwardDiagonal(FX_IN(ObjDiagonalFactor) factor, FX_IN(ObjRow) c) {
    ObjRow x = ObjZeroRow();
    FX_UNROLL for (uint32_t back = 0; back < 6; ++back) {
        const uint32_t i = 5 - back;
        FxU128 sum = ObjWideZero();
        FX_UNROLL for (uint32_t u = 0; u < 6; ++u) {
            if (u > i)
                sum = ObjWideMulAdd(sum, OBJ_AT(factor.lower, u * 6 + i), OBJ_AT(x, u));
        }

        OBJ_AT(x, i) = ObjSubtractSum(OBJ_AT(c, i), sum);
    }

    return x;
}

OBJ_NAMESPACE_END

#endif  // BICAMERAL_OBJECT_LDLT_HLSLI
