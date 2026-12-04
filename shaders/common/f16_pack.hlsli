// f16_pack.hlsli — f32 の値を f16 に詰める時の共通の決まり(T-1560・ADR-0604・design-foundation-gaps C-4)。
// 面の速さ・圧のずれ・q・液体の P の暖めた始まりのように、ページの面に f16 で持つ値を書く全部のパス(液体・気体・その試作)が使う。
// 決まり: 最も近い f16(同じ距離なら 0 に近い方)・有限の値が f16 の最大を越えたら最大の有限の値で止める・inf / NaN はそのまま。
// HLSL の f32tof16 は丸め方が決まっていない(T-1476 の測り: 0 へ向かう丸めと同じ減り方 = 定在波の 1 周期で 2 % 余計に減る)ので使わない。
//
// 整数のビットの操作だけで書く(浮動小数点を書かない = float_check の例外 ADR-0567・D-735 を広げずに shaders/common に置ける)。
// 呼ぶ側は浮動小数点を持つパス(例外のファイル・shaders/bench)で、値のビット(asuint)を渡す。液体の ToHalfNearest(liquid_pressure.hlsli)は
// これを呼ぶだけの名前(T-1476 からの名前を残した)。HLSL と C++ の両方でコンパイルする(C++ = 試験の参照: tests/f16_pack_test.cpp)。
#ifndef BICAMERAL_F16_PACK_HLSLI
#define BICAMERAL_F16_PACK_HLSLI

#ifdef __cplusplus
#include <cstdint>
#define F16_FN constexpr inline
#define F16_CONST inline constexpr
#define F16_NAMESPACE_BEGIN namespace bicameral::f16_pack {
#define F16_NAMESPACE_END }
#else
#define F16_FN
#define F16_CONST static const
#define F16_NAMESPACE_BEGIN
#define F16_NAMESPACE_END
#endif

F16_NAMESPACE_BEGIN

// --- f16 のビット(1 符号・5 指数・10 仮数)---
F16_CONST uint32_t F16_SIGN = 0x8000u;
F16_CONST uint32_t F16_EXPONENT_MASK = 0x7C00u;  // 指数が全部 1 = inf / NaN
F16_CONST uint32_t F16_MAX_FINITE = 0x7BFFu;     // 65504
F16_CONST uint32_t F16_QUIET_NAN = 0x7E00u;

// --- f32 の指数(偏り 127)と f16 の指数(偏り 15)の対応 ---
F16_CONST uint32_t F16_F32_EXPONENT_NORMAL_MIN = 113u;  // f32 の指数 113 = 2^-14 = f16 の正規化の最小
F16_CONST uint32_t F16_F32_EXPONENT_OVER = 143u;        // f32 の指数 143 = 2^16 以上は f16 の最大を越える
F16_CONST uint32_t F16_F32_EXPONENT_ZERO = 102u;        // f32 の指数 102 未満(2^-25 未満)は 0 に丸まる

// 仮数 significand(暗黙の 1 を含む 24 bit)を shift ビット右へ寄せ、捨てる分が半分より大きい時だけ 1 つ上げる
// (同じ距離 = ちょうど半分は上げない = 0 に近い方)。上げた結果の桁上がりは f16 の指数へそのまま繰り上がる
F16_FN uint32_t F16ShiftNearest(uint32_t significand, uint32_t shift) {
    const uint32_t kept = significand >> shift;
    const uint32_t dropped = significand & ((1u << shift) - 1u);
    const uint32_t middle = 1u << (shift - 1u);
    return dropped > middle ? kept + 1u : kept;
}

// f32 のビット → 最も近い f16 のビット(下位 16 bit)
F16_FN uint32_t F16NearestFromF32Bits(uint32_t bits) {
    const uint32_t sign = (bits >> 16u) & F16_SIGN;
    const uint32_t exponent = (bits >> 23u) & 0xFFu;
    const uint32_t mantissa = bits & 0x7FFFFFu;

    // inf はそのまま・NaN は静かな NaN 1 つに
    if (exponent == 0xFFu)
        return sign | (mantissa != 0u ? F16_QUIET_NAN : F16_EXPONENT_MASK);

    if (exponent >= F16_F32_EXPONENT_OVER)
        return sign | F16_MAX_FINITE;

    // 2^-25 未満(f32 の非正規化を含む)は 0。ちょうど 2^-25 は 0 と最小の非正規化の真ん中 = 0 に近い方
    if (exponent < F16_F32_EXPONENT_ZERO)
        return sign;

    const uint32_t significand = mantissa | 0x800000u;

    // f16 の正規化: 指数を付け替えて仮数の下 13 bit を丸める(仮数の桁上がりは指数へ。65504 を越えたら最大で止める)
    if (exponent >= F16_F32_EXPONENT_NORMAL_MIN) {
        const uint32_t packed = ((exponent - 112u) << 10u) + F16ShiftNearest(mantissa, 13u);
        return sign | (packed > F16_MAX_FINITE ? F16_MAX_FINITE : packed);
    }

    // f16 の非正規化(2^-25 以上 2^-14 未満): 暗黙の 1 ごと右へ寄せる(最小の正規化 0x0400 への桁上がりもそのまま正しい)
    return sign | F16ShiftNearest(significand, 126u - exponent);
}

// f16 のビット → f32 のビット(ちょうど表せる = 丸めなし。試験の入力作りと参照に使う)
F16_FN uint32_t F32BitsFromF16(uint32_t f16Bits) {
    const uint32_t sign = (f16Bits & F16_SIGN) << 16u;
    const uint32_t exponent = (f16Bits >> 10u) & 0x1Fu;
    const uint32_t mantissa = f16Bits & 0x3FFu;
    if (exponent == 0x1Fu)
        return sign | 0x7F800000u | (mantissa << 13u);

    if (exponent != 0u)
        return sign | ((exponent + 112u) << 23u) | (mantissa << 13u);

    if (mantissa == 0u)
        return sign;

    // 非正規化: 一番上の 1 を暗黙の 1 の位置へ寄せる
    uint32_t shifted = mantissa;
    uint32_t f32Exponent = 113u;
    while ((shifted & 0x400u) == 0u) {
        shifted <<= 1u;
        f32Exponent -= 1u;
    }
    return sign | (f32Exponent << 23u) | ((shifted & 0x3FFu) << 13u);
}

F16_NAMESPACE_END

#endif  // BICAMERAL_F16_PACK_HLSLI
