// soft_air_check.hlsl — 柔らかい圧の式の芯(common/soft_air.hlsli・T-1645・ADR-0642)を GPU で走らせる確かめ。
// スレッド i が件 i(bench/soft_air_check.hlsli の SaCheckRun)の出力 8 語を書き、CPU(tests/gpu_soft_air_test.cpp)が同じ関数とビット単位で比べる。
// 式の芯はシミュのコード(浮動小数点なし)。確かめの入れ物なので bench に置く。
#include "bench/soft_air_check.hlsli"

RWByteAddressBuffer outputs : register(u0);

[numthreads(64, 1, 1)] void Main(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint caseIndex = dispatchThreadId.x;
    if (caseIndex >= SA_CHECK_CASES)
        return;

    const SaCheckResult result = SaCheckRun(caseIndex);
    const uint address = caseIndex * SA_CHECK_OUTPUTS * 4u;
    outputs.Store4(address, uint4(result.face, result.acceleration, result.courant, result.flux));
    outputs.Store4(address + 16u, uint4(result.pressure, result.oscillation, result.change, result.temperature));
}
