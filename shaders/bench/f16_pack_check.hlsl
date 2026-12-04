// f16_pack_check.hlsl — f16 に詰める決まり(common/f16_pack.hlsli・ADR-0604)を GPU で走らせる確かめ(T-1560)。
// スレッド i が入力 F16CheckInput(i) を 3 つの形で詰めて書く: 0 = 決まり(整数のビット)・1 = 液体の前の形
// (T-1476 の ToHalfNearest = f32tof16 の後に隣と比べる)・2 = f32tof16 のまま(この機械の丸め方を見る)。
// CPU(tests/gpu_f16_pack_test.cpp)が 0 を同じ関数と、1 と 2 を参照の分類と比べる。浮動小数点を使うので bench(float_check の外)。
#include "bench/f16_pack_check.hlsli"

RWByteAddressBuffer outputs : register(u0);

uint PreviousNearest(float value) {
    const uint bits = f32tof16(value);
    if ((bits & 0x7C00u) == 0x7C00u)
        return bits;

    const uint next = bits + 1u;
    const float low = f16tof32(bits);
    const float high = f16tof32(next);
    return abs(value - low) <= abs(high - value) ? bits : next;
}

[numthreads(64, 1, 1)] void Main(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint caseIndex = dispatchThreadId.x;
    if (caseIndex >= F16_CHECK_CASES)
        return;

    const uint input = F16CheckInput(caseIndex);
    const float value = asfloat(input);
    const uint address = caseIndex * F16_CHECK_OUTPUTS * 4u;
    outputs.Store3(address, uint3(F16NearestFromF32Bits(input), PreviousNearest(value), f32tof16(value)));
}
