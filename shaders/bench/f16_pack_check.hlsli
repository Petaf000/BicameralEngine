// f16_pack_check.hlsli — f16 に詰める決まりの GPU の確かめの入力の作り方(T-1560・ADR-0604)。HLSL と C++ の両方で読む。
// 1 つの f16 の値 h(符号 2 つ × 有限の 31744 個)ごとに 8 つの入力: ちょうどの値・真ん中(f32 の仮数の下 13 bit = 0x1000)・
// 真ん中の前後・1 つ下・ばらした乱れのビット 3 つ(inf / NaN / 大きすぎ・小さすぎを含む)。呼ぶ側は bench/f16_pack_check.hlsl と
// tests/f16_pack_reference.h。
// 固定小数点 ↔ f16(T-1651・ADR-0644): 同じ件の番号から固定小数点の値(全部の桁の大きさ・両方の符号)と小数のビット(0〜30)を作り、
// F16NearestFromFixed・FixedFromF16Bits(件の番号の下 16 bit の f16)・詰めて戻した値の 3 つを出す。
#ifndef BICAMERAL_F16_PACK_CHECK_HLSLI
#define BICAMERAL_F16_PACK_CHECK_HLSLI

#include "common/f16_pack.hlsli"

#ifdef __cplusplus
#define F16_CHECK_NAMESPACE_BEGIN namespace bicameral::f16_pack {
#define F16_CHECK_NAMESPACE_END }
#else
#define F16_CHECK_NAMESPACE_BEGIN
#define F16_CHECK_NAMESPACE_END
#endif

F16_CHECK_NAMESPACE_BEGIN

F16_CONST uint32_t F16_CHECK_KINDS = 8u;
F16_CONST uint32_t F16_CHECK_VALUES = 2u * F16_EXPONENT_MASK;             // 符号 2 つ × 有限の f16
F16_CONST uint32_t F16_CHECK_CASES = F16_CHECK_VALUES * F16_CHECK_KINDS;  // 507904 = 64 × 7936
F16_CONST uint32_t F16_CHECK_FLOAT_OUTPUTS = 3u;                          // 決まり・液体の前の形・f32tof16 のまま
F16_CONST uint32_t F16_CHECK_FIXED_OUTPUTS = 3u;  // 固定小数点 → f16・f16 → 固定小数点・詰めて戻す(T-1651)
F16_CONST uint32_t F16_CHECK_OUTPUTS = F16_CHECK_FLOAT_OUTPUTS + F16_CHECK_FIXED_OUTPUTS;

// 乱れのビット(整数の混ぜ。lowbias32)
F16_FN uint32_t F16CheckMix(uint32_t value) {
    value ^= value >> 16u;
    value *= 0x7FEB352Du;
    value ^= value >> 15u;
    value *= 0x846CA68Bu;
    value ^= value >> 16u;
    return value;
}

F16_FN uint32_t F16CheckInput(uint32_t caseIndex) {
    const uint32_t valueIndex = caseIndex / F16_CHECK_KINDS;
    const uint32_t kind = caseIndex % F16_CHECK_KINDS;
    const uint32_t f16Bits = (valueIndex % F16_EXPONENT_MASK) | (valueIndex >= F16_EXPONENT_MASK ? F16_SIGN : 0u);
    const uint32_t exact = F32BitsFromF16(f16Bits);
    if (kind == 0u)
        return exact;
    if (kind == 1u)
        return exact + 0x1000u;
    if (kind == 2u)
        return exact + 0x0FFFu;
    if (kind == 3u)
        return exact + 0x1001u;
    if (kind == 4u)
        return (exact & 0x7FFFFFFFu) == 0u ? exact : exact - 1u;

    return F16CheckMix(caseIndex * 0x9E3779B9u + kind);
}

// --- 固定小数点 ↔ f16 の入力(T-1651)---

// 値: 乱れのビットを 0〜31 ビット右へ寄せる(全部の桁の大きさ)・件の番号の bit 5 で符号を替える(int32 の最小も出る)
F16_FN int32_t F16FixedCheckValue(uint32_t caseIndex) {
    const uint32_t magnitude = F16CheckMix(caseIndex * 0x85EBCA6Bu + 7u) >> (caseIndex % 32u);
    return (caseIndex & 32u) != 0u ? (int32_t)(0u - magnitude) : (int32_t)magnitude;
}

F16_FN uint32_t F16FixedCheckFraction(uint32_t caseIndex) {
    return (caseIndex / 64u) % (F16_FIXED_FRACTION_MAX + 1u);
}

F16_CHECK_NAMESPACE_END

#endif  // BICAMERAL_F16_PACK_CHECK_HLSLI
