// soft_air_check.hlsli — 柔らかい圧の式の芯(common/soft_air.hlsli・T-1645・ADR-0642)を GPU と CPU で同じ入力に当てる確かめの入力と出力。
// HLSL(shaders/bench/soft_air_check.hlsl)と C++(tests/gpu_soft_air_test.cpp・tests/soft_air_test.cpp)の両方でコンパイルする。
// 入力は番号からハッシュで作る(どちらも同じ整数)。出力は 1 件 SA_CHECK_OUTPUTS 語。整数だけなので GPU・WARP・CPU でビット単位で同じはず。
#ifndef BICAMERAL_SOFT_AIR_CHECK_HLSLI
#define BICAMERAL_SOFT_AIR_CHECK_HLSLI

#include "common/soft_air.hlsli"

SA_NAMESPACE_BEGIN

FX_CONST uint32_t SA_CHECK_CASES = 16384;
FX_CONST uint32_t SA_CHECK_OUTPUTS = 8;

// SaMakeParams の既定(60 刻み/s・小刻み 1・0.5 m・c̃ 15 m/s・α 0.12・η 2/s・τ 1 s)と同じ値(soft_air_test が突き合わせる)
FX_FN SaParams SaCheckBaseParams() {
    SaParams params;
    params.dtOverDx = 2185;
    params.gravityDt = 171442;
    params.referenceTemperature = 4688;
    params.divergenceDamping = 7864;
    params.drag = 0;
    params.restSpeed = 2097;
    params.speedCap = 31457280;
    params.soundSquaredDtOverDx = 491520;
    params.pressureRelax = 0;
    params.oscillationRelax = 2185;
    params.memoryKeep = 64444;

    return params;
}

FX_FN uint32_t SaCheckHash(uint32_t value) {
    value ^= value >> 16u;
    value *= 0x7FEB352Du;
    value ^= value >> 15u;
    value *= 0x846CA68Bu;
    value ^= value >> 16u;

    return value;
}

// ハッシュの下 bits ビットを 0 を中心にした符号付きの値に
FX_FN int32_t SaCheckSigned(uint32_t hash, uint32_t bits) {
    return (int32_t)(hash & ((1u << bits) - 1u)) - (int32_t)(1u << (bits - 1u));
}

struct SaCheckResult {
    uint32_t face;
    uint32_t acceleration;
    uint32_t courant;
    uint32_t flux;
    uint32_t pressure;
    uint32_t oscillation;
    uint32_t change;
    uint32_t temperature;
};

// 件 caseIndex: 係数は既定を細かいレベル(× 2^k・k ≤ 3)と抵抗・β の有無で振り、入力は値の範囲いっぱいに振る
FX_FN SaCheckResult SaCheckRun(uint32_t caseIndex) {
    const uint32_t h0 = SaCheckHash(caseIndex * 8u + 1u);
    const uint32_t h1 = SaCheckHash(caseIndex * 8u + 2u);
    const uint32_t h2 = SaCheckHash(caseIndex * 8u + 3u);
    const uint32_t h3 = SaCheckHash(caseIndex * 8u + 4u);
    const uint32_t h4 = SaCheckHash(caseIndex * 8u + 5u);
    const uint32_t h5 = SaCheckHash(caseIndex * 8u + 6u);

    SaParams params = SaCheckBaseParams();
    const uint32_t level = caseIndex & 3u;
    params.dtOverDx <<= level;
    params.soundSquaredDtOverDx <<= level;
    params.drag = (caseIndex & 4u) != 0u ? 1092 : 0;
    params.pressureRelax = (caseIndex & 8u) != 0u ? 1092 : 0;

    const int32_t speed = SaCheckSigned(h0, 26);
    const int32_t upwind = SaCheckSigned(h1, 26);
    const int32_t myPressure = SaCheckSigned(h2, 24);
    const int32_t neighborPressure = SaCheckSigned(h3, 24);
    const uint32_t myTemperature = h4 & 0xFFFFu;
    const uint32_t neighborTemperature = h4 >> 16u;
    const bool vertical = (h5 & 1u) != 0u;

    SaCheckResult result;
    const int32_t accelerationDt = SaFaceAccelerationDt(params,
                                                        SaDampedPressure(params, myPressure, SaCheckSigned(h5, 20)),
                                                        neighborPressure, vertical, myTemperature, neighborTemperature);
    result.acceleration = (uint32_t)accelerationDt;
    result.face = (uint32_t)SaAdvanceFace(params, SaClamp(speed, -params.speedCap, params.speedCap), accelerationDt,
                                          SaClamp(upwind, -params.speedCap, params.speedCap));
    result.courant = SaCourant(params, speed);

    const uint32_t upstreamGas = h0 & 0xFFFFu;
    const uint32_t scale = SaFaceScale(SaLimitScale(upstreamGas, h1 & 0x1FFFFu),
                                       SaLimitScale(h2 & 0xFFFFu, h3 & 0x1FFFFu));
    result.flux = SaFaceFlux(upstreamGas, result.courant, scale);

    SaPressureState state;
    state.pressure = SaCheckSigned(h3, 28);
    state.oscillation = SaCheckSigned(h4, 26);
    state.previousChange = 0;
    const SaPressureState next = SaAdvancePressure(params, state, SaCheckSigned(h5, 28), (h5 & 2u) != 0u);
    result.pressure = (uint32_t)next.pressure;
    result.oscillation = (uint32_t)next.oscillation;
    result.change = (uint32_t)next.previousChange;
    result.temperature = SaMixTemperature(
        myTemperature,
        SaHeatIn(result.courant, myTemperature, neighborTemperature) + SaHeatIn(h1 & 0xFFFFu, myTemperature, h2 >> 16u),
        (result.courant >> 4u) + ((h1 & 0xFFFFu) >> 4u));

    return result;
}

SA_NAMESPACE_END

#endif  // BICAMERAL_SOFT_AIR_CHECK_HLSLI
