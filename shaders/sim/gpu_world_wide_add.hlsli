// gpu_world_wide_add.hlsli — 新しい世界(GpuWorld)の要約の段が 64bit の和を要約の語(g_worldOut = u4)へ足す道具(T-1435。
// 木の道 gpu_world.hlsl と Pages の道 gpu_world_pages.hlsl が共通に使う。T-1653 で gpu_world.hlsl から移した)。
// 含める前に RWStructuredBuffer<uint32_t> g_worldOut を宣言しておく。浮動小数点は使わない(シミュのコード)。
#ifndef BICAMERAL_GPU_WORLD_WIDE_ADD_HLSLI
#define BICAMERAL_GPU_WORLD_WIDE_ADD_HLSLI

// 64bit の和を 32bit の 2 つで(下位の桁上がりを上位へ)
void GwAddWide(uint32_t lowWord, uint32_t low, uint32_t high) {
    uint32_t previous = 0;
    InterlockedAdd(g_worldOut[lowWord], low, previous);

    const uint32_t carry = (previous + low) < previous ? 1u : 0u;
    InterlockedAdd(g_worldOut[lowWord + 1], high + carry);
}

// 64bit の値を波の中で足し、波の先頭が 1 回だけ原子的に足す。下位の語は 16bit の 2 つに分けて足す
// (波が 128 レーンまでなら 16bit × 128 は 32bit に収まる = 桁上がりを失わない)。64bit の引き算・比べは使わない(CLAUDE.md §4)
void GwWaveAddWide(uint32_t lowWord, uint64_t value) {
    const uint32_t low = (uint32_t)value;
    const uint32_t lowerHalves = WaveActiveSum(low & 0xFFFFu);
    const uint32_t upperHalves = WaveActiveSum(low >> 16);
    const uint32_t high = WaveActiveSum((uint32_t)(value >> 32));
    if (!WaveIsFirstLane())
        return;

    const uint32_t sumLow = lowerHalves + (upperHalves << 16);
    const uint32_t carry = sumLow < lowerHalves ? 1u : 0u;
    const uint32_t sumHigh = high + (upperHalves >> 16) + carry;
    if (sumLow != 0 || sumHigh != 0)
        GwAddWide(lowWord, sumLow, sumHigh);
}

#endif  // BICAMERAL_GPU_WORLD_WIDE_ADD_HLSLI
