// gpu_world_bodies.hlsl — 新しい世界(GpuWorld)の物の段(T-1685 = T-1641 段 a・ADR-0659 / T-1686 = 段 b・ADR-0660。sim/gpu_world_objects.cpp)。
//   ApplyWorldPushes: 刻み t の単位 0(セルのコマンドを当てる前)に、リングの先頭から刻み t の押すコマンドを番号の順に当てる
//   SummarizeWorldBodies: 物の刻みの後ろで、物の状態のハッシュを刻みの要約の欄 GW_SUMMARY_BODY_HASH_*(common/gpu_world.hlsli)へ書く
// ルート署名は多重解像度のもの(multires_bindings.hlsli)に外のバッファ u4・u5 を足して使う(gpu_world_adopt.hlsl と同じ形)。
// u4 = 押す段はコマンドのリング(読むだけ)・ハッシュの段はこのティックの要約 / u5 = 物のバッファ(GpuPhysics::Bodies)。
// ルートの UAV は大きさを持たないので、物の数は定数で渡す(CLAUDE.md §4)。
// 式は仮の世界の StoreBodyHash(probe_tick.hlsl)と同じ = PhysicsWorld::StateHash(物の番号の順に混ぜる。順に依存する混ぜ方なので
// 1 スレッドが番号の順に)。物の数は場面の物の数(積み木の場面で数十〜数百。数千になったら波で区切って混ぜる形に直す)。
// 浮動小数点は使わない(整数の混ぜ方だけ)。
#include "common/gpu_world.hlsli"
#include "common/physics_push.hlsli"
#include "common/physics_step.hlsli"
#include "common/world_command.hlsli"
#include "sim/multires_bindings.hlsli"

RWStructuredBuffer<uint32_t> g_bodyWords : register(u4);  // 押す段 = リング・ハッシュの段 = このティックの要約
RWStructuredBuffer<PxBody> g_bodyState : register(u5);

// 押す(仮の世界の ApplyPush = probe_tick.hlsl・CPU の PhysicsWorld::Push と同じ式 = common/physics_push.hlsli): 光線が最初に入る物を
// 番号の順に探し、動く物なら入った点に力積を加える。動かない物が手前にあれば何もしない。リングの先頭(この刻みのセルの段がまだ動かしていない)
// から刻み t までを見て、刻み t の押すコマンドだけを当てる(先頭は動かさない = セルの段が後で同じコマンドを読み飛ばす)。
// 1 スレッドがコマンドの番号の順に当てる(同じ物を 2 回押すと順で結果が変わるので分けない)。
// g_external0 = 物の数・1・2 = 刻みの下位・上位・3 = 物理の 1 秒あたりの小刻みの数(PxStepRate)
[numthreads(1, 1, 1)] void ApplyWorldPushes() {
    const uint32_t tail = g_bodyWords[GW_RING_TAIL];
    uint32_t head = g_bodyWords[GW_RING_HEAD];
    for (uint32_t visited = 0; visited < GW_RING_CAPACITY && head != tail; ++visited, ++head) {
        const uint32_t base = GwRecordWord(head);
        const int32_t order = GwCompareTick(g_bodyWords[base], g_bodyWords[base + 1], g_external1, g_external2);
        if (order > 0)
            break;

        const uint32_t type = g_bodyWords[base + 3] & 0xFFFFu;  // sim::Command の型は語 3 の下位 16 bit
        if (order < 0 || type != WORLD_COMMAND_TYPE_PUSH)
            continue;

        // payload [0..5] 原点(64bit × 3・2^-20 m)・[6..8] 向き(Q1.30)・[9] 力積(mN·s)= sim::MakePushCommand
        const uint32_t payload = base + 4;
        const PxVec3 origin = PxMakeVec3(
            (int64_t)((uint64_t)g_bodyWords[payload] | ((uint64_t)g_bodyWords[payload + 1] << 32)),
            (int64_t)((uint64_t)g_bodyWords[payload + 2] | ((uint64_t)g_bodyWords[payload + 3] << 32)),
            (int64_t)((uint64_t)g_bodyWords[payload + 4] | ((uint64_t)g_bodyWords[payload + 5] << 32)));
        const PxVec3 direction = PxMakeVec3((int32_t)g_bodyWords[payload + 6], (int32_t)g_bodyWords[payload + 7],
                                            (int32_t)g_bodyWords[payload + 8]);

        int64_t best = PX_RAY_MISS;
        uint32_t hit = g_external0;
        for (uint32_t index = 0; index < g_external0; ++index) {
            const int64_t distance = PxRayEntryDistance(g_bodyState[index], origin, direction);
            if (PxRayHitCloser(distance, best)) {
                best = distance;
                hit = index;
            }
        }

        if (hit == g_external0 || !PxIsDynamic(g_bodyState[hit]))
            continue;  // 何にも当たらない・動かない物が光線を止めた

        const PxBody body = g_bodyState[hit];
        const PxVec3 offset = PxSub(PxRayPoint(origin, direction, best), body.position);
        g_bodyState[hit] = PxApplyImpulse(body, offset, PxPushImpulse(direction, g_bodyWords[payload + 9]),
                                          (int64_t)g_external3);
    }
}

    // g_external0 = 物の数・1・2 = 要約の状態のティック(S(tick + 1) の tick + 1)の下位・上位
    [numthreads(1, 1, 1)] void SummarizeWorldBodies() {
    const uint64_t stateTick = (uint64_t)g_external1 | ((uint64_t)g_external2 << 32);
    uint64_t hash = FxMix64(stateTick);
    for (uint32_t index = 0; index < g_external0; ++index)
        hash = PxHashBody(hash, g_bodyState[index]);

    g_bodyWords[GW_SUMMARY_BODY_HASH_LOW] = (uint32_t)hash;
    g_bodyWords[GW_SUMMARY_BODY_HASH_HIGH] = (uint32_t)(hash >> 32);
}
