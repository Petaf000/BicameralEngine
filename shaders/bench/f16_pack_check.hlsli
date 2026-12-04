// f16_pack_check.hlsli — f16 に詰める決まりの GPU の確かめの入力の作り方(T-1560・ADR-0604)。HLSL と C++ の両方で読む。
// 1 つの f16 の値 h(符号 2 つ × 有限の 31744 個)ごとに 8 つの入力: ちょうどの値・真ん中(f32 の仮数の下 13 bit = 0x1000)・
// 真ん中の前後・1 つ下・ばらした乱れのビット 3 つ(inf / NaN / 大きすぎ・小さすぎを含む)。呼ぶ側は bench/f16_pack_check.hlsl と
// tests/f16_pack_reference.h。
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
F16_CONST uint32_t F16_CHECK_OUTPUTS = 3u;                                // 決まり・液体の前の形・f32tof16 のまま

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

F16_CHECK_NAMESPACE_END

#endif  // BICAMERAL_F16_PACK_CHECK_HLSLI
