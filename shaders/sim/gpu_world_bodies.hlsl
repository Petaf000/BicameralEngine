// gpu_world_bodies.hlsl — 新しい世界(GpuWorld)の物の状態のハッシュの段(T-1685 = T-1641 段 a・ADR-0659。sim/gpu_world_objects.cpp)。
//   SummarizeWorldBodies: 物の刻みの後ろで、物の状態のハッシュを刻みの要約の欄 GW_SUMMARY_BODY_HASH_*(common/gpu_world.hlsli)へ書く
// ルート署名は多重解像度のもの(multires_bindings.hlsli)に外のバッファ u4 = このティックの要約・u5 = 物のバッファ(GpuPhysics::Bodies。
// 読むだけ)を足して使う(gpu_world_adopt.hlsl と同じ形)。ルートの UAV は大きさを持たないので、物の数は定数で渡す(CLAUDE.md §4)。
// 式は仮の世界の StoreBodyHash(probe_tick.hlsl)と同じ = PhysicsWorld::StateHash(物の番号の順に混ぜる。順に依存する混ぜ方なので
// 1 スレッドが番号の順に)。物の数は場面の物の数(積み木の場面で数十〜数百。数千になったら波で区切って混ぜる形に直す)。
// 浮動小数点は使わない(整数の混ぜ方だけ)。
#include "common/gpu_world.hlsli"
#include "common/physics_step.hlsli"
#include "sim/multires_bindings.hlsli"

RWStructuredBuffer<uint32_t> g_bodySummary : register(u4);
RWStructuredBuffer<PxBody> g_bodyState : register(u5);

// g_external0 = 物の数・1・2 = 要約の状態のティック(S(tick + 1) の tick + 1)の下位・上位
[numthreads(1, 1, 1)] void SummarizeWorldBodies() {
    const uint64_t stateTick = (uint64_t)g_external1 | ((uint64_t)g_external2 << 32);
    uint64_t hash = FxMix64(stateTick);
    for (uint32_t index = 0; index < g_external0; ++index)
        hash = PxHashBody(hash, g_bodyState[index]);

    g_bodySummary[GW_SUMMARY_BODY_HASH_LOW] = (uint32_t)hash;
    g_bodySummary[GW_SUMMARY_BODY_HASH_HIGH] = (uint32_t)(hash >> 32);
}
