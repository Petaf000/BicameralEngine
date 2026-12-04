// f16_pack_test.cpp — f16 に詰める決まり(shaders/common/f16_pack.hlsli・ADR-0604・gaps C-4)の CPU の試験(T-1560)。
// 整数のビットで書いた本体を、別の作り方の参照(tests/f16_pack_reference.h = double の表と二分探索)と比べる。
// 入力: f32 のビットを 997 ごとに全部の範囲・有限の f16 の全部の値の前後(ちょうど・真ん中・真ん中の前後・1 つ下)・GPU の試験と同じ入力。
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

}  // namespace

int main() {
    for (uint64_t bits = 0; bits < (1ull << 32u); bits += 997u)
        Check(static_cast<uint32_t>(bits));

    CheckEveryF16();
    for (uint32_t caseIndex = 0; caseIndex < F16_CHECK_CASES; ++caseIndex)
        Check(F16CheckInput(caseIndex));

    std::printf("f16_pack: %d 件(真ん中 %d)・食い違い %d\n", caseCount, tieCount, failureCount);
    return failureCount == 0 ? 0 : 1;
}
