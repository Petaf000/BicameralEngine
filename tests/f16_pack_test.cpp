// f16_pack_test.cpp — f16 に詰める決まり(shaders/common/f16_pack.hlsli・ADR-0604・gaps C-4)の CPU の試験(T-1560)。
// 整数のビットで書いた本体を、別の作り方の参照(tests/f16_pack_reference.h = double の表と二分探索)と比べる。
// 入力: f32 のビットを 997 ごとに全部の範囲・有限の f16 の全部の値の前後(ちょうど・真ん中・真ん中の前後・1 つ下)・GPU の試験と同じ入力。
// 固定小数点 ↔ f16(T-1651・ADR-0644): F16NearestFromFixed を double の参照と(小数のビット 0〜30 × 乱れの値・端の値・GPU の試験と同じ入力)、
// FixedFromF16Bits を参照と(全部の f16 × 小数のビット 0〜30)比べ、表せる f16 は詰めて戻すと同じビットに戻ることを確かめる。
#include "f16_pack_reference.h"

#include <cstdio>

using namespace bicameral;
using namespace bicameral::f16_pack;

// --- コンパイル時に確かめられるもの ---
static_assert(F16NearestFromF32Bits(0x3F800000u) == 0x3C00u);  // 1.0
static_assert(F16NearestFromF32Bits(0xC0000000u) == 0xC000u);  // -2.0
static_assert(F16NearestFromF32Bits(0x477FE000u) == 0x7BFFu);  // 65504 = 最大
static_assert(F16NearestFromF32Bits(0x47800000u) == 0x7BFFu);  // 65536 は最大で止める
static_assert(F16NearestFromF32Bits(0x7F800000u) == 0x7C00u);  // inf
static_assert(F16NearestFromF32Bits(0x7FC00001u) == 0x7E00u);  // NaN
static_assert(F16NearestFromF32Bits(0x3F801000u) == 0x3C00u);  // 1 + 2^-11 = 真ん中 → 0 に近い方
static_assert(F16NearestFromF32Bits(0x3F801001u) == 0x3C01u);  // 真ん中より少し上
static_assert(F16NearestFromF32Bits(0x33000000u) == 0x0000u);  // 2^-25 = 0 と最小の非正規化の真ん中
static_assert(F16NearestFromF32Bits(0x33000001u) == 0x0001u);  // 2^-25 より少し上
static_assert(F16NearestFromF32Bits(0x387FE000u) == 0x03FFu);  // 非正規化の最大と最小の正規化の真ん中
static_assert(F16NearestFromF32Bits(0x387FF000u) == 0x0400u);  // その上 → 最小の正規化へ繰り上がる
static_assert(F32BitsFromF16(0x0001u) == 0x33800000u && F32BitsFromF16(0x3C00u) == 0x3F800000u);
static_assert(F16NearestFromFixed(1 << 20, 20) == 0x3C00u);     // Q20 の 1.0
static_assert(F16NearestFromFixed(-(3 << 10), 10) == 0xC200u);  // Q10 の -3.0
static_assert(F16NearestFromFixed(1025 << 10, 10) == 0x6401u);  // 1025 は正確に表せる(刻み 1)
static_assert(F16NearestFromFixed(2049 << 10, 10) == 0x6800u);  // 2049 = 2048 と 2050 の真ん中 → 0 に近い方
static_assert(F16NearestFromFixed(0x7FFFFFFF, 0) == 0x7BFFu);   // 最大で止める
static_assert(F16NearestFromFixed(static_cast<int32_t>(0x80000000u), 30) == 0xC000u);  // -2.0
static_assert(F16NearestFromFixed(1, 24) == 0x0001u &&
              F16NearestFromFixed(1, 25) == 0x0000u);  // 2^-24・2^-25(真ん中 → 0)
static_assert(FixedFromF16Bits(0x3C00u, 20) == (1 << 20) && FixedFromF16Bits(0xC200u, 10) == -(3 << 10));
static_assert(FixedFromF16Bits(0x7BFFu, 20) == 0x7FFFFFFF && FixedFromF16Bits(0xFC00u, 0) == -0x7FFFFFFF);
static_assert(FixedFromF16Bits(0x7E00u, 10) == 0 && FixedFromF16Bits(0x0001u, 20) == 0);  // NaN・表せない小さな値

namespace {

    int failureCount = 0;
    int caseCount = 0;
    int tieCount = 0;

    void Check(uint32_t floatBits) {
        ++caseCount;
        const test::F16Reference reference = test::ReferenceF16(floatBits);
        const uint32_t packed = F16NearestFromF32Bits(floatBits);
        if (reference.tie)
            ++tieCount;

        if (packed == reference.nearest)
            return;

        if (failureCount++ < 10)
            std::printf("FAILED: f32 %08x → %04x(参照 %04x)\n", floatBits, packed, reference.nearest);
    }

    void CheckEveryF16() {
        for (uint32_t f16Bits = 0; f16Bits < F16_EXPONENT_MASK; ++f16Bits) {
            const uint32_t exact = F32BitsFromF16(f16Bits);
            if (std::bit_cast<float>(exact) != static_cast<float>(test::F16Values()[f16Bits]) && failureCount++ < 10)
                std::printf("FAILED: F32BitsFromF16(%04x) = %08x\n", f16Bits, exact);

            for (const uint32_t sign : {0u, 0x80000000u}) {
                for (const uint32_t offset : {0u, 0x1000u, 0x0FFFu, 0x1001u})
                    Check((exact + offset) | sign);
                if (exact != 0u)
                    Check((exact - 1u) | sign);
            }

            // 真ん中(非正規化の範囲は f32 の仮数の 0x1000 ではないので値から作る)
            const double next = f16Bits + 1u < F16_EXPONENT_MASK ? test::F16Values()[f16Bits + 1u] : 65536.0;
            const uint32_t middle = std::bit_cast<uint32_t>(
                static_cast<float>((test::F16Values()[f16Bits] + next) / 2.0));
            Check(middle);
            Check(middle + 1u);
            Check(middle - 1u);
        }
    }

    // --- 固定小数点 ↔ f16(T-1651)---

    int fixedCaseCount = 0;

    void CheckFixed(int32_t value, uint32_t fractionBits) {
        ++fixedCaseCount;
        const uint32_t reference = test::ReferenceF16FromValue(
            std::ldexp(static_cast<double>(value), -static_cast<int>(fractionBits)));
        const uint32_t packed = F16NearestFromFixed(value, fractionBits);
        if (packed != reference && failureCount++ < 10)
            std::printf("FAILED: 固定 %d(小数 %u)→ %04x(参照 %04x)\n", value, fractionBits, packed, reference);
    }

    void CheckFixedRange() {
        uint32_t state = 0x12345678u;
        for (uint32_t fractionBits = 0; fractionBits <= F16_FIXED_FRACTION_MAX; ++fractionBits) {
            for (const int32_t edge : {0, 1, -1, 2, 1023, 1024, 2047, 2048, 2049, 65504, 65505, 65519, 65520,
                                       0x7FFFFFFF, -0x7FFFFFFF, static_cast<int32_t>(0x80000000u)})
                CheckFixed(edge, fractionBits);
            for (int index = 0; index < 100000; ++index) {
                state ^= state << 13u;
                state ^= state >> 17u;
                state ^= state << 5u;
                const uint32_t magnitude = state >> (static_cast<uint32_t>(index) % 32u);
                CheckFixed((index & 1) != 0 ? static_cast<int32_t>(0u - magnitude) : static_cast<int32_t>(magnitude),
                           fractionBits);
            }

            // f16 の全部 → 固定小数点(参照と)・表せる値は詰めて戻すと同じビット
            for (uint32_t bits = 0; bits < 0x10000u; ++bits) {
                const int32_t fixed = FixedFromF16Bits(bits, fractionBits);
                if (fixed != test::ReferenceFixedFromF16(bits, fractionBits) && failureCount++ < 10)
                    std::printf("FAILED: f16 %04x(小数 %u)→ %d(参照 %lld)\n", bits, fractionBits, fixed,
                                static_cast<long long>(test::ReferenceFixedFromF16(bits, fractionBits)));

                const uint32_t magnitudeBits = bits & 0x7FFFu;
                if (magnitudeBits == 0u || magnitudeBits >= F16_EXPONENT_MASK)
                    continue;

                const double exact = std::ldexp(test::F16Values()[magnitudeBits], static_cast<int>(fractionBits));
                const bool representable = exact == std::trunc(exact) && exact < 2147483647.0;
                if (representable && F16NearestFromFixed(fixed, fractionBits) != bits && failureCount++ < 10)
                    std::printf("FAILED: f16 %04x(小数 %u)を詰めて戻すと %04x\n", bits, fractionBits,
                                F16NearestFromFixed(fixed, fractionBits));
            }
        }

        for (uint32_t caseIndex = 0; caseIndex < F16_CHECK_CASES; ++caseIndex)
            CheckFixed(F16FixedCheckValue(caseIndex), F16FixedCheckFraction(caseIndex));
    }

}  // namespace

int main() {
    for (uint64_t bits = 0; bits < (1ull << 32u); bits += 997u)
        Check(static_cast<uint32_t>(bits));

    CheckEveryF16();
    for (uint32_t caseIndex = 0; caseIndex < F16_CHECK_CASES; ++caseIndex)
        Check(F16CheckInput(caseIndex));

    CheckFixedRange();

    std::printf("f16_pack: %d 件(真ん中 %d)・固定小数点 %d 件・食い違い %d\n", caseCount, tieCount, fixedCaseCount,
                failureCount);
    return failureCount == 0 ? 0 : 1;
}
