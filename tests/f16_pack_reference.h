// f16_pack_reference.h — f16 に詰める決まり(shaders/common/f16_pack.hlsli・ADR-0604)の参照(試験だけ。T-1560)。
// 整数のビットの操作で書いた本体とは別の作り方: 有限の f16 の全部の値を double の表にし、二分探索で挟む 2 つを見つけて近い方を選ぶ。
// 試験の入力の作り方(F16PackCaseInput)も CPU と GPU の試験(tests/f16_pack_test.cpp・gpu_f16_pack_test.cpp)で同じ。
#pragma once

#include "bench/f16_pack_check.hlsli"
#include "common/f16_pack.hlsli"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

namespace bicameral::test {

    // 有限で 0 以上の f16 の値(ビットの順 = 値の順)
    inline const std::vector<double>& F16Values() {
        static const std::vector<double> values = [] {
            std::vector<double> result;
            for (uint32_t bits = 0; bits < f16_pack::F16_EXPONENT_MASK; ++bits) {
                const int exponent = static_cast<int>(bits >> 10u);
                const double mantissa = static_cast<double>(bits & 0x3FFu) / 1024.0;
                result.push_back(exponent != 0 ? std::ldexp(1.0 + mantissa, exponent - 15) : std::ldexp(mantissa, -14));
            }
            return result;
        }();
        return values;
    }

    struct F16Reference {
        uint32_t nearest = 0;     // 決まりの答え(同じ距離なら 0 に近い方・最大を越えたら最大)
        uint32_t towardZero = 0;  // 0 へ向かう丸め(f32tof16 の丸め方を見分けるため)
        bool tie = false;         // ちょうど真ん中
        bool beyondMax = false;   // f16 の最大(65504)を越える有限の値
    };

    inline F16Reference ReferenceF16(uint32_t floatBits) {
        const uint32_t sign = (floatBits >> 16u) & f16_pack::F16_SIGN;
        const float value = std::bit_cast<float>(floatBits);
        if (std::isnan(value))
            return {sign | f16_pack::F16_QUIET_NAN, sign | f16_pack::F16_QUIET_NAN};

        if (std::isinf(value))
            return {sign | f16_pack::F16_EXPONENT_MASK, sign | f16_pack::F16_EXPONENT_MASK};

        // f32 の非正規化は 0 として扱う(どれも f16 の最小の非正規化の半分より小さい)
        const bool f32Denormal = (floatBits & 0x7F800000u) == 0u;
        const double magnitude = f32Denormal ? 0.0 : std::fabs(static_cast<double>(value));
        const std::vector<double>& values = F16Values();
        const auto low = static_cast<uint32_t>(std::upper_bound(values.begin(), values.end(), magnitude) -
                                               values.begin() - 1);
        if (low == f16_pack::F16_MAX_FINITE) {
            const bool beyond = magnitude > values[low];
            return {sign | low, sign | low, false, beyond};
        }

        const double below = magnitude - values[low];
        const double above = values[low + 1u] - magnitude;
        const uint32_t nearest = below <= above ? low : low + 1u;
        return {sign | nearest, sign | low, below == above, false};
    }

    // 有限の値(double で正確に表せるもの)→ 決まりの f16(同じ距離なら 0 に近い方・最大を越えたら最大)。0 は +0(T-1651)
    inline uint32_t ReferenceF16FromValue(double value) {
        if (value == 0.0)
            return 0u;

        const uint32_t sign = value < 0.0 ? f16_pack::F16_SIGN : 0u;
        const double magnitude = std::fabs(value);
        const std::vector<double>& values = F16Values();
        const auto low = static_cast<uint32_t>(std::upper_bound(values.begin(), values.end(), magnitude) -
                                               values.begin() - 1);
        if (low == f16_pack::F16_MAX_FINITE)
            return sign | low;

        const double below = magnitude - values[low];
        const double above = values[low + 1u] - magnitude;
        return sign | (below <= above ? low : low + 1u);
    }

    // f16 → 固定小数点の参照(値 × 2^fractionBits を 0 に向けて切る・±(2^31 − 1) で止める・NaN は 0。T-1651)
    inline int64_t ReferenceFixedFromF16(uint32_t bits, uint32_t fractionBits) {
        constexpr double LIMIT = 2147483647.0;
        const bool negative = (bits & f16_pack::F16_SIGN) != 0u;
        const uint32_t magnitudeBits = bits & 0x7FFFu;
        if (magnitudeBits > f16_pack::F16_EXPONENT_MASK)
            return 0;

        const double magnitude = magnitudeBits == f16_pack::F16_EXPONENT_MASK
                                     ? LIMIT
                                     : std::min(std::trunc(std::ldexp(F16Values()[magnitudeBits],
                                                                      static_cast<int>(fractionBits))),
                                                LIMIT);
        return static_cast<int64_t>(negative ? -magnitude : magnitude);
    }

}  // namespace bicameral::test
