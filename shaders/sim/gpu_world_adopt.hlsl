// gpu_world_adopt.hlsl — 新しい世界(GpuWorld)のスナップショットの早送りの写す段(R-8b・T-1528。sim/gpu_world_adopt.cpp)。
//   AdoptSpan: 同じ作りの別の世界(写す元)の状態の置き場 1 つ(GpuMultires::SaveSpans の 1 つ)を、この世界の同じ置き場へ語ごとに写す
// ルート署名は多重解像度のもの(multires_bindings.hlsli)に外のバッファ u4 = 写し先(この世界)・u5 = 写す元(読むだけ。D-403)を足して使う
// (gpu_world_save.hlsl と同じ形)。ルートの UAV は大きさを持たないので、語の数は定数で渡す(CLAUDE.md §4 の GetDimensions)。
// 語をそのまま写すだけなので、写しはビット単位で写す元と同じ(同じ機械で写し = 本物。D-709)。浮動小数点は使わない。
#include "common/gpu_world.hlsli"
#include "sim/multires_bindings.hlsli"

RWStructuredBuffer<uint32_t> g_adoptTo : register(u4);
RWStructuredBuffer<uint32_t> g_adoptFrom : register(u5);

// g_external0 = 置き場の語の数・1 = この起動の最初の語(起動のグループの数の上限で分ける)
[numthreads(GW_GROUP_THREADS, 1, 1)] void AdoptSpan(uint32_t3 dispatch : SV_DispatchThreadID) {
    const uint32_t word = g_external1 + dispatch.x;
    if (word < g_external0)
        g_adoptTo[word] = g_adoptFrom[word];
}
