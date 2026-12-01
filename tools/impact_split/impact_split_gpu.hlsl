// impact_split_gpu.hlsl — 物の列 O-4(T-1414)の試作: 当たった所からの分け直し(CPU の impact_split.cpp の手順)を Compute のパスにしたもの。
// 捨てる試作(shaders/ の共通部分に足さない)。tools の中なので浮動小数点を使う(シミュの float_check の外)。点の衝撃だけ(線は未移植)。
// 入: g_params(物の大きさ・衝撃・材料)・g_chunkOf(形のボクセルごとの塊の番号)・g_chunks(塊の表)・g_oldJoints(つなぎ目の表)。
// 出: g_chunkOf の書き換え・g_chunks の後ろに新しい塊・g_joints に新しいつなぎ目(切れた印と傷み)・g_counters(数)。
// パスは impact_gpu_main.cpp の PASSES の順に 1 本ずつ流し、間に UAV の壁と時刻を置く。
// 決定性(D-709): 結果は走る順に依らない。種と新しい塊の番号は「格子の番号の順」の数え上げ、つながりは小さい番号へつなぐ
// 素集合(根 = つながりの中の一番小さいボクセル)、和は整数の原子の足し算(足す順で値が変わらない)、つなぎ目の順は値で数えて決める。

#define GROUP_SIZE 256
#define SCAN_SIZE 1024
#define NO_INDEX 0xFFFFFFFFu
#define HIST_CAPACITY 1024
#define SEED_CAPACITY 4096
#define NEW_CHUNK_CAPACITY 8192
#define HASH_CAPACITY 16384
#define HASH_BITS 14
#define HASH_STRIDE 8
#define PREV_CAPACITY 4096
#define PREV_BITS 12
#define JOINT_CAPACITY 8192
#define ACCUM_STRIDE 20
#define GROUP_CAPACITY 8192
#define SEED_CELLS_PER_THREAD 16
#define FLAG_CUT 1u
#define FLAG_REMOVED 2u

// --- g_counters の欄 ---
#define C_SEEDS 0
#define C_NEW_CHUNKS 1
#define C_JOINTS 2
#define C_TARGET_CHUNKS 3
#define C_TARGET_VOXELS 4
#define C_JOINTS_CUT 5
#define C_OVERFLOW 6
#define C_ENERGY_USED 7
#define C_RADIUS 8
#define COUNTER_COUNT 16

// --- 塊ごとの和(g_accum)の欄 ---
#define A_COUNT 0
#define A_EXPOSED 1
#define A_SUM 2     // x y z
#define A_SQUARE 5  // xx yy zz xy xz yz
#define A_MIN 11    // x y z
#define A_MAX 14    // x y z
#define A_REACH 17  // 主軸ごとの |d| の最大(非負の float のビット)

struct Params {
    uint sizeX;
    uint sizeY;
    uint sizeZ;
    uint gridCount;
    uint cellsX;
    uint cellsY;
    uint cellsZ;
    uint cellCount;
    uint chunkCount;  // 分け直しの前の塊の数(= 新しい塊の番号の始まり)
    uint oldJointCount;
    uint keyLo;
    uint keyHi;
    uint histBins;
    uint groupCount;
    uint pad0;
    uint pad1;
    float voxelM;
    float r0;
    float fractureG;
    float coarseM;
    float3 impactPoint;  // CPU の pointM(point は予約語)
    float energyJ;
    float3 direction;
    float radiusFactor;
    float maxRadius;
    float directionBias;
    float pad2;
    float pad3;
};

struct Chunk {
    float3 seed;
    uint origin;
    float3 boundsMin;
    uint voxelCount;
    float3 boundsMax;
    uint exposedFaces;
    float3 massCenter;  // CPU の centroid(HLSL では centroid が予約語)
    uint isTarget;
    float3 axis0;
    float halfExtent0;
    float3 axis1;
    float halfExtent1;
    float3 axis2;
    float halfExtent2;
    float inertia[6];
    uint pad0;
    uint pad1;
};

struct Joint {
    uint chunkA;
    uint chunkB;
    uint faceCount;
    uint flags;
    float3 massCenter;  // CPU の centroid(HLSL では centroid が予約語)
    float damage;
    float3 normal;
    float area;
    float cutKey;
    uint pad0;
    uint pad1;
    uint pad2;
};

RWStructuredBuffer<Params> g_params : register(u0);
RWStructuredBuffer<uint> g_chunkOf : register(u1);
RWStructuredBuffer<Chunk> g_chunks : register(u2);
RWStructuredBuffer<uint> g_hist : register(u3);
RWStructuredBuffer<float4> g_seedSlots : register(u4);
RWStructuredBuffer<float4> g_seeds : register(u5);
RWStructuredBuffer<uint> g_assign : register(u6);
globallycoherent RWStructuredBuffer<uint> g_parent : register(u7);
RWStructuredBuffer<uint> g_groupScan : register(u8);
RWStructuredBuffer<uint> g_accum : register(u9);
RWStructuredBuffer<uint> g_hashKeys : register(u10);
RWStructuredBuffer<int> g_hashSums : register(u11);
RWStructuredBuffer<Joint> g_joints : register(u12);
RWStructuredBuffer<Joint> g_oldJoints : register(u13);
RWStructuredBuffer<uint> g_prevKeys : register(u14);  // [0, PREV) = 鍵・[PREV, 2 PREV) = 古いつなぎ目の番号
globallycoherent RWStructuredBuffer<uint> g_order : register(u15);
RWStructuredBuffer<uint> g_counters : register(u16);

// ============================================================================================================
// 小さな道具
// ============================================================================================================

uint3 Decode(uint index, Params p) {
    const uint rest = index / p.sizeX;
    return uint3(index % p.sizeX, rest % p.sizeY, rest / p.sizeY);
}

uint Encode(uint3 c, Params p) {
    return (c.z * p.sizeY + c.y) * p.sizeX + c.x;
}

float3 Center(uint3 c, float h) {
    return (float3(c) + 0.5f) * h;
}

// 6 つの隣の向き(+x −x +y −y +z −z。CPU の NEIGHBOR_STEPS と同じ順)
int3 Step(uint direction) {
    const uint axis = direction >> 1;
    const int sign = (direction & 1u) == 0 ? 1 : -1;
    return int3(axis == 0 ? sign : 0, axis == 1 ? sign : 0, axis == 2 ? sign : 0);
}

uint ChunkAtSigned(int3 c, Params p) {
    if (any(c < 0) || c.x >= (int)p.sizeX || c.y >= (int)p.sizeY || c.z >= (int)p.sizeZ)
        return NO_INDEX;
    return g_chunkOf[Encode(uint3(c), p)];
}

float DistanceToBox(float3 q, float3 boxMin, float3 boxMax) {
    const float3 d = max(max(boxMin - q, 0.0f), q - boxMax);
    return length(d);
}

// 分け直しの対象のボクセル(Relabel より前: 古い塊が対象 / Relabel の後: 新しい塊の番号)
bool IsTargetBefore(uint chunk) {
    return chunk != NO_INDEX && g_chunks[chunk].isTarget != 0;
}

bool IsTargetAfter(uint chunk, Params p) {
    return chunk != NO_INDEX && chunk >= p.chunkCount;
}

// --- 64bit の整数を 32bit の 2 つ(x = 下・y = 上)で回す(CPU の splitmix64 と同じ値)---
// 64bit の型を使わない(RTX で 64bit の定数・引き算の上の 32bit が壊れた実例: CLAUDE.md §4・T-1078)
uint2 Mul32x32(uint a, uint b) {
    const uint a0 = a & 0xFFFFu;
    const uint a1 = a >> 16;
    const uint b0 = b & 0xFFFFu;
    const uint b1 = b >> 16;
    const uint p00 = a0 * b0;
    const uint p01 = a0 * b1;
    const uint p10 = a1 * b0;
    const uint p11 = a1 * b1;
    const uint middle = (p00 >> 16) + (p01 & 0xFFFFu) + (p10 & 0xFFFFu);
    return uint2((p00 & 0xFFFFu) | (middle << 16), p11 + (p01 >> 16) + (p10 >> 16) + (middle >> 16));
}

uint2 Mul64(uint2 a, uint2 b) {
    uint2 r = Mul32x32(a.x, b.x);
    r.y += a.x * b.y + a.y * b.x;
    return r;
}

uint2 Add64(uint2 a, uint2 b) {
    const uint low = a.x + b.x;
    const uint carry = low < a.x ? 1u : 0u;
    return uint2(low, a.y + b.y + carry);
}

uint2 ShiftRight64(uint2 v, uint n) {  // 0 < n < 32
    return uint2((v.x >> n) | (v.y << (32u - n)), v.y >> n);
}

uint2 Mix64(uint2 v) {
    v = Add64(v, uint2(0x7F4A7C15u, 0x9E3779B9u));
    v = Mul64(v ^ ShiftRight64(v, 30), uint2(0x1CE4E5B9u, 0xBF58476Du));
    v = Mul64(v ^ ShiftRight64(v, 27), uint2(0x133111EBu, 0x94D049BBu));
    return v ^ ShiftRight64(v, 31);
}

uint2 HashKey(uint2 a, uint2 b) {
    return Mix64(a ^ Mix64(b));
}

// [0, 1)(CPU は上の 53bit。ここは上の 24bit。差は 2^-24 未満)
float Unit(uint2 hash) {
    return (float)(hash.y >> 8) * (1.0f / 16777216.0f);
}

// --- 1 群(SCAN_SIZE)の前からの和(Hillis-Steele。足す順が決まっているので float でも毎回同じ値)---
groupshared uint gs_scanU[SCAN_SIZE];
groupshared float gs_scanF[SCAN_SIZE];

uint GroupExclusiveScanU(uint value, uint gi, out uint total) {
    gs_scanU[gi] = value;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint offset = 1; offset < SCAN_SIZE; offset <<= 1) {
        const uint add = gi >= offset ? gs_scanU[gi - offset] : 0u;
        GroupMemoryBarrierWithGroupSync();
        gs_scanU[gi] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    total = gs_scanU[SCAN_SIZE - 1];
    const uint inclusive = gs_scanU[gi];
    GroupMemoryBarrierWithGroupSync();
    return inclusive - value;
}

// 戻り値 = 自分を含む和。exclusive = 自分の前までの和
float GroupInclusiveScanF(float value, uint gi, out float exclusive, out float total) {
    gs_scanF[gi] = value;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint offset = 1; offset < SCAN_SIZE; offset <<= 1) {
        const float add = gi >= offset ? gs_scanF[gi - offset] : 0.0f;
        GroupMemoryBarrierWithGroupSync();
        gs_scanF[gi] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    total = gs_scanF[SCAN_SIZE - 1];
    const float inclusive = gs_scanF[gi];
    exclusive = gi > 0 ? gs_scanF[gi - 1] : 0.0f;
    GroupMemoryBarrierWithGroupSync();
    return inclusive;
}

// --- 素集合(小さい番号へつなぐ。根 = つながりの中の一番小さいボクセル)---
// 半分にたどる(親を祖父へ付け替える)。付け替えるのは根でないボクセルだけで、指す先はいつも祖先なので、競合しても正しい
uint Find(uint x) {
    [loop] for (uint step = 0; step < 1u << 24; ++step) {
        const uint parent = g_parent[x];
        if (parent == x)
            return x;

        const uint grand = g_parent[parent];
        if (grand != parent)
            g_parent[x] = grand;
        x = grand;
    }
    return x;
}

void Union(uint a, uint b) {
    [loop] for (uint attempt = 0; attempt < 1u << 20; ++attempt) {
        a = Find(a);
        b = Find(b);
        if (a == b)
            return;

        const uint low = min(a, b);
        const uint high = max(a, b);
        uint previous = 0;
        InterlockedCompareExchange(g_parent[high], high, low, previous);
        if (previous == high)
            return;

        a = low;
        b = previous;  // high が先に別の根へつながった: その先で続ける
    }
}

// --- つなぎ目の面を数える表(鍵 = 塊の対 a << 16 | b)---
uint HashInsert(uint key) {
    uint slot = (key * 2654435761u) >> (32 - HASH_BITS);
    [loop] for (uint probe = 0; probe < HASH_CAPACITY; ++probe) {
        uint previous = 0;
        InterlockedCompareExchange(g_hashKeys[slot], NO_INDEX, key, previous);
        if (previous == NO_INDEX || previous == key)
            return slot;
        slot = (slot + 1) & (HASH_CAPACITY - 1);
    }
    InterlockedOr(g_counters[C_OVERFLOW], 4u);
    return NO_INDEX;
}

// 前の衝撃で切れた・傷んだつなぎ目(元の塊の対 → 古いつなぎ目の番号)
void PreviousInsert(uint key, uint jointIndex) {
    uint slot = (key * 2654435761u) >> (32 - PREV_BITS);
    [loop] for (uint probe = 0; probe < PREV_CAPACITY; ++probe) {
        uint previous = 0;
        InterlockedCompareExchange(g_prevKeys[slot], NO_INDEX, key, previous);
        if (previous == NO_INDEX) {
            g_prevKeys[PREV_CAPACITY + slot] = jointIndex;
            return;
        }
        slot = (slot + 1) & (PREV_CAPACITY - 1);
    }
    InterlockedOr(g_counters[C_OVERFLOW], 8u);
}

uint PreviousFind(uint key) {
    uint slot = (key * 2654435761u) >> (32 - PREV_BITS);
    [loop] for (uint probe = 0; probe < PREV_CAPACITY; ++probe) {
        const uint stored = g_prevKeys[slot];
        if (stored == key)
            return g_prevKeys[PREV_CAPACITY + slot];
        if (stored == NO_INDEX)
            return NO_INDEX;
        slot = (slot + 1) & (PREV_CAPACITY - 1);
    }
    return NO_INDEX;
}

uint PairKey(uint a, uint b) {
    return (min(a, b) << 16) | max(a, b);
}

// ============================================================================================================
// パス
// ============================================================================================================

// --- 0: 作業の表を空にする ---
[numthreads(GROUP_SIZE, 1, 1)] void ClearPass(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i < HASH_CAPACITY) {
        g_hashKeys[i] = NO_INDEX;
        [unroll] for (uint k = 0; k < HASH_STRIDE; ++k) g_hashSums[i * HASH_STRIDE + k] = 0;
    }
    if (i < NEW_CHUNK_CAPACITY) {
        [unroll] for (uint k = 0; k < ACCUM_STRIDE; ++k)
            g_accum[i * ACCUM_STRIDE + k] = (k >= A_MIN && k < A_MAX) ? NO_INDEX : 0u;
    }
    if (i < PREV_CAPACITY)
        g_prevKeys[i] = NO_INDEX;
    if (i < HIST_CAPACITY)
        g_hist[i] = 0;
    if (i < COUNTER_COUNT)
        g_counters[i] = 0;
}

// --- 1: 影響の半径のための、衝撃からの距離ごとのボクセルの数(§2.2 の 1)---
groupshared uint gs_hist[HIST_CAPACITY];

[numthreads(GROUP_SIZE, 1, 1)] void HistogramPass(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    for (uint b = gi; b < p.histBins; b += GROUP_SIZE)
        gs_hist[b] = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint index = id.x;
    if (index < p.gridCount && g_chunkOf[index] != NO_INDEX) {
        const float3 q = Center(Decode(index, p), p.voxelM);
        const uint bin = min(p.histBins - 1, (uint)(length(q - p.impactPoint) / p.voxelM));
        InterlockedAdd(gs_hist[bin], 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    for (uint b = gi; b < p.histBins; b += GROUP_SIZE) {
        if (gs_hist[b] != 0)
            InterlockedAdd(g_hist[b], gs_hist[b]);
    }
}

// --- 2: 半径を決め、対象の塊に印を付ける(1 群)---
groupshared float gs_radius;
groupshared uint gs_targets;

[numthreads(GROUP_SIZE, 1, 1)] void SetupPass(uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    if (gi == 0) {
        const float h = p.voxelM;
        const float needArea = p.energyJ / p.fractureG;
        float area = 0;
        float radius = p.maxRadius;
        for (uint bin = 0; bin < p.histBins; ++bin) {
            const float r = ((float)bin + 0.5f) * h;
            const float q = r / p.r0;
            const float accept = 1.0f / (1.0f + q * q);
            const float fragment = min(p.coarseM, p.r0 / pow(accept, 1.0f / 3.0f));
            area += 3.0f * (float)g_hist[bin] * h * h * h / fragment;
            if (area >= needArea) {
                radius = (float)(bin + 1) * h;
                break;
            }
        }
        gs_radius = clamp(p.radiusFactor * radius, 2.0f * p.r0, p.maxRadius);
        gs_targets = 0;
        g_counters[C_RADIUS] = asuint(gs_radius);
    }
    GroupMemoryBarrierWithGroupSync();

    const float radius = gs_radius;
    for (uint c = gi; c < p.chunkCount; c += GROUP_SIZE) {
        const Chunk chunk = g_chunks[c];
        const bool target = chunk.voxelCount != 0 &&
                            DistanceToBox(p.impactPoint, chunk.boundsMin, chunk.boundsMax) <= radius;
        g_chunks[c].isTarget = target ? 1u : 0u;
        if (target) {
            g_chunks[c].voxelCount = 0;  // 対象の古い塊は空になる(ボクセルは全部新しい番号へ)
            InterlockedAdd(gs_targets, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gi == 0)
        g_counters[C_TARGET_CHUNKS] = gs_targets;
}

    // --- 3: 種の候補(揺らした格子のセルごと)+ 対象に触れる古いつなぎ目を外す ---
    [numthreads(GROUP_SIZE, 1, 1)] void ScatterPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint t = id.x;
    if (t < p.cellCount) {
        const uint i = t % p.cellsX;
        const uint rest = t / p.cellsX;
        const uint j = rest % p.cellsY;
        const uint k = rest / p.cellsY;
        // CPU の cellKey = (k + 32768) << 32 | (j + 32768) << 16 | (i + 32768)
        const uint2 cellKey = uint2(((j + 32768u) << 16) | (i + 32768u), (k + 32768u) | ((j + 32768u) >> 16));
        const uint2 hash = HashKey(uint2(p.keyLo, p.keyHi), cellKey);
        const float3 q = float3((float)i + Unit(Mix64(hash)), (float)j + Unit(Mix64(Add64(hash, uint2(1, 0)))),
                                (float)k + Unit(Mix64(Add64(hash, uint2(2, 0))))) *
                         p.r0;
        const float distance = length(q - p.impactPoint);
        const float ratio = distance / p.r0;
        const float radius = asfloat(g_counters[C_RADIUS]);
        const bool accept = distance <= radius && Unit(Mix64(Add64(hash, uint2(3, 0)))) < 1.0f / (1.0f + ratio * ratio);
        g_seedSlots[t] = float4(q, accept ? 1.0f : 0.0f);
    }

    if (t < p.oldJointCount) {
        const Joint joint = g_oldJoints[t];
        if (g_chunks[joint.chunkA].isTarget != 0 || g_chunks[joint.chunkB].isTarget != 0) {
            g_oldJoints[t].flags = joint.flags | FLAG_REMOVED;
            if ((joint.flags & FLAG_CUT) != 0 || joint.damage > 0)
                PreviousInsert(PairKey(joint.chunkA, joint.chunkB), t);
        }
    }
}

// --- 4: 種を格子の番号の順に詰める(1 群。CPU の k, j, i の順と同じ)---
[numthreads(SCAN_SIZE, 1, 1)] void SeedCompactPass(uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    // 1 つのスレッドが続きの SEED_CELLS_PER_THREAD 個のセルを持つ(前からの和の回数を減らす)
    uint carry = 0;
    for (uint base = 0; base < p.cellCount; base += SCAN_SIZE * SEED_CELLS_PER_THREAD) {
        const uint first = base + gi * SEED_CELLS_PER_THREAD;
        uint count = 0;
        for (uint k = 0; k < SEED_CELLS_PER_THREAD; ++k) {
            const uint t = first + k;
            if (t < p.cellCount && g_seedSlots[t].w > 0.5f)
                count += 1;
        }
        uint total = 0;
        uint write = carry + GroupExclusiveScanU(count, gi, total);
        for (uint k2 = 0; k2 < SEED_CELLS_PER_THREAD && count != 0; ++k2) {
            const uint t = first + k2;
            if (t >= p.cellCount)
                break;
            const float4 slot = g_seedSlots[t];
            if (slot.w > 0.5f) {
                if (write < SEED_CAPACITY)
                    g_seeds[write] = float4(slot.xyz, 0);
                write += 1;
            }
        }
        carry += total;
    }
    if (gi == 0) {
        g_counters[C_SEEDS] = min(carry, (uint)SEED_CAPACITY);
        if (carry > SEED_CAPACITY)
            InterlockedOr(g_counters[C_OVERFLOW], 1u);
    }
}

// --- 5: 振り分け(一番近い新しい種か、自分の塊の種の近い方。種は群の共有メモリに載せて総当たり。§2.2 の 4)---
groupshared float3 gs_seeds[GROUP_SIZE];
groupshared uint gs_any;

[numthreads(GROUP_SIZE, 1, 1)] void AssignPass(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    if (gi == 0)
        gs_any = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint index = id.x;
    const uint chunk = index < p.gridCount ? g_chunkOf[index] : NO_INDEX;
    const bool target = IsTargetBefore(chunk);
    if (target)
        InterlockedOr(gs_any, 1u);
    GroupMemoryBarrierWithGroupSync();

    if (gs_any == 0)
        return;  // 群の全部が対象の外(群で同じ値なので、全員がここで抜ける)

    const float3 q = Center(Decode(index, p), p.voxelM);
    float bestSquared = 0;
    if (target) {
        const float3 own = g_chunks[chunk].seed - q;
        bestSquared = dot(own, own);
    }
    uint best = NO_INDEX;
    const uint seedCount = g_counters[C_SEEDS];
    for (uint base = 0; base < seedCount; base += GROUP_SIZE) {
        if (base + gi < seedCount)
            gs_seeds[gi] = g_seeds[base + gi].xyz;
        GroupMemoryBarrierWithGroupSync();

        const uint count = min((uint)GROUP_SIZE, seedCount - base);
        if (target) {
            for (uint s = 0; s < count; ++s) {
                const float3 d = gs_seeds[s] - q;
                const float distanceSquared = dot(d, d);
                // CPU と同じ: 等しい時は新しい種が自分の種に勝ち、種どうしは小さい番号
                if (distanceSquared < bestSquared || (distanceSquared == bestSquared && best == NO_INDEX)) {
                    bestSquared = distanceSquared;
                    best = base + s;
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (target) {
        g_assign[index] = best;
        g_parent[index] = index;
    }
}

    // --- 6〜7: つながり(同じ種・同じ元の塊で隣り合うボクセルを結ぶ → 根まで縮める)---
    [numthreads(GROUP_SIZE, 1, 1)] void UnionPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    if (index >= p.gridCount)
        return;

    const uint chunk = g_chunkOf[index];
    if (!IsTargetBefore(chunk))
        return;

    const uint seed = g_assign[index];
    const uint3 c = Decode(index, p);
    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const uint3 n = c + uint3(axis == 0 ? 1u : 0u, axis == 1 ? 1u : 0u, axis == 2 ? 1u : 0u);
        if (n.x >= p.sizeX || n.y >= p.sizeY || n.z >= p.sizeZ)
            continue;

        const uint neighbor = Encode(n, p);
        if (g_chunkOf[neighbor] == chunk && g_assign[neighbor] == seed)
            Union(index, neighbor);
    }
}

[numthreads(GROUP_SIZE, 1, 1)] void CompressPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    if (index < p.gridCount && IsTargetBefore(g_chunkOf[index]))
        g_parent[index] = Find(index);
}

// --- 8〜10: 根に新しい塊の番号を付ける(ボクセルの番号の順 = 群ごとの数 → 群の前からの和 → 群の中の順)---
groupshared uint gs_groupRoots;

[numthreads(GROUP_SIZE, 1, 1)] void CountRootsPass(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID,
                                                   uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    if (gi == 0)
        gs_groupRoots = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint index = id.x;
    if (index < p.gridCount && IsTargetBefore(g_chunkOf[index]) && g_parent[index] == index)
        InterlockedAdd(gs_groupRoots, 1u);
    GroupMemoryBarrierWithGroupSync();

    if (gi == 0)
        g_groupScan[group.x] = gs_groupRoots;
}

    [numthreads(SCAN_SIZE, 1, 1)] void ScanGroupsPass(uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    uint carry = 0;
    for (uint base = 0; base < p.groupCount; base += SCAN_SIZE) {
        const uint g = base + gi;
        const uint value = g < p.groupCount ? g_groupScan[g] : 0u;
        uint total = 0;
        const uint prefix = GroupExclusiveScanU(value, gi, total);
        if (g < p.groupCount)
            g_groupScan[GROUP_CAPACITY + g] = carry + prefix;
        carry += total;
    }
    if (gi == 0) {
        g_counters[C_NEW_CHUNKS] = min(carry, (uint)NEW_CHUNK_CAPACITY);
        if (carry > NEW_CHUNK_CAPACITY)
            InterlockedOr(g_counters[C_OVERFLOW], 2u);
    }
}

groupshared uint gs_waveRoots[GROUP_SIZE];

[numthreads(GROUP_SIZE, 1, 1)] void RootIdsPass(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID,
                                                uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    const uint index = id.x;
    const uint oldChunk = index < p.gridCount ? g_chunkOf[index] : NO_INDEX;
    const bool root = IsTargetBefore(oldChunk) && g_parent[index] == index;

    const uint lanes = WaveGetLaneCount();
    const uint wave = gi / lanes;
    const uint prefix = WavePrefixCountBits(root);
    const uint waveTotal = WaveActiveCountBits(root);
    if (WaveIsFirstLane())
        gs_waveRoots[wave] = waveTotal;
    GroupMemoryBarrierWithGroupSync();

    if (!root)
        return;

    uint local = g_groupScan[GROUP_CAPACITY + group.x] + prefix;
    for (uint w = 0; w < wave; ++w)
        local += gs_waveRoots[w];
    if (local >= NEW_CHUNK_CAPACITY)
        return;

    const uint newChunk = p.chunkCount + local;
    const uint seed = g_assign[index];
    Chunk chunk = (Chunk)0;
    chunk.seed = seed == NO_INDEX ? g_chunks[oldChunk].seed : g_seeds[seed].xyz;
    chunk.origin = oldChunk;
    g_chunks[newChunk] = chunk;
    g_assign[index] = newChunk;  // 根の欄は、ここから新しい塊の番号(Relabel が読む)
}

    // --- 11: 対象のボクセルを新しい塊の番号へ ---
    [numthreads(GROUP_SIZE, 1, 1)] void RelabelPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    const bool target = index < p.gridCount && IsTargetBefore(g_chunkOf[index]);
    const uint count = WaveActiveCountBits(target);
    if (WaveIsFirstLane() && count != 0)
        InterlockedAdd(g_counters[C_TARGET_VOXELS], count);
    if (target)
        g_chunkOf[index] = g_assign[g_parent[index]];
}

// --- 12〜14: 塊の値(整数の和 → 重心・慣性・主軸 → 主軸に沿った大きさ。§2.2 の 5)---
// 波の中で同じ塊のレーンをまとめて 1 回だけ原子の足し算をする(同じ塊のボクセルは並んでいるので、群がる所の待ちを減らす)
[numthreads(GROUP_SIZE, 1, 1)] void InfoSumPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    const uint chunk = index < p.gridCount ? g_chunkOf[index] : NO_INDEX;
    bool pending = IsTargetAfter(chunk, p);
    const uint3 c = Decode(index, p);
    uint exposed = 0;
    if (pending) {
        [unroll] for (uint d = 0; d < 6; ++d) {
            if (ChunkAtSigned(int3(c) + Step(d), p) == NO_INDEX)
                exposed += 1;
        }
    }

    [loop] while (WaveActiveAnyTrue(pending)) {
        if (pending) {
            const uint leader = WaveReadLaneFirst(chunk);
            if (chunk == leader) {
                const uint count = WaveActiveCountBits(true);
                const uint exposedSum = WaveActiveSum(exposed);
                const uint3 sum = WaveActiveSum(c);
                const uint3 squares = WaveActiveSum(c * c);
                const uint3 products = WaveActiveSum(uint3(c.x * c.y, c.x * c.z, c.y * c.z));
                const uint3 low = WaveActiveMin(c);
                const uint3 high = WaveActiveMax(c);
                if (WaveIsFirstLane()) {
                    const uint base = (chunk - p.chunkCount) * ACCUM_STRIDE;
                    InterlockedAdd(g_accum[base + A_COUNT], count);
                    InterlockedAdd(g_accum[base + A_EXPOSED], exposedSum);
                    InterlockedAdd(g_accum[base + A_SUM + 0], sum.x);
                    InterlockedAdd(g_accum[base + A_SUM + 1], sum.y);
                    InterlockedAdd(g_accum[base + A_SUM + 2], sum.z);
                    InterlockedAdd(g_accum[base + A_SQUARE + 0], squares.x);
                    InterlockedAdd(g_accum[base + A_SQUARE + 1], squares.y);
                    InterlockedAdd(g_accum[base + A_SQUARE + 2], squares.z);
                    InterlockedAdd(g_accum[base + A_SQUARE + 3], products.x);
                    InterlockedAdd(g_accum[base + A_SQUARE + 4], products.y);
                    InterlockedAdd(g_accum[base + A_SQUARE + 5], products.z);
                    InterlockedMin(g_accum[base + A_MIN + 0], low.x);
                    InterlockedMin(g_accum[base + A_MIN + 1], low.y);
                    InterlockedMin(g_accum[base + A_MIN + 2], low.z);
                    InterlockedMax(g_accum[base + A_MAX + 0], high.x);
                    InterlockedMax(g_accum[base + A_MAX + 1], high.y);
                    InterlockedMax(g_accum[base + A_MAX + 2], high.z);
                }
                pending = false;
            }
        }
    }
}

// 3×3 の対称行列の固有ベクトル(Jacobi の回し。CPU の SymmetricEigenvectors と同じ手順を float で)
void SymmetricEigenvectors(float xx, float yy, float zz, float xy, float xz, float yz, out float3 axis0,
                           out float3 axis1, out float3 axis2) {
    float a[3][3] = {{xx, xy, xz}, {xy, yy, yz}, {xz, yz, zz}};
    float v[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    [loop] for (uint sweep = 0; sweep < 12; ++sweep) {
        [unroll] for (uint pIndex = 0; pIndex < 2; ++pIndex) {
            [unroll] for (uint qIndex = pIndex + 1; qIndex < 3; ++qIndex) {
                if (abs(a[pIndex][qIndex]) < 1e-15f)
                    continue;

                const float theta = 0.5f * atan2(2.0f * a[pIndex][qIndex], a[qIndex][qIndex] - a[pIndex][pIndex]);
                const float c = cos(theta);
                const float s = sin(theta);
                [unroll] for (uint k = 0; k < 3; ++k) {
                    const float akp = a[k][pIndex];
                    const float akq = a[k][qIndex];
                    a[k][pIndex] = c * akp - s * akq;
                    a[k][qIndex] = s * akp + c * akq;
                }
                [unroll] for (uint k2 = 0; k2 < 3; ++k2) {
                    const float apk = a[pIndex][k2];
                    const float aqk = a[qIndex][k2];
                    a[pIndex][k2] = c * apk - s * aqk;
                    a[qIndex][k2] = s * apk + c * aqk;
                }
                [unroll] for (uint k3 = 0; k3 < 3; ++k3) {
                    const float vkp = v[k3][pIndex];
                    const float vkq = v[k3][qIndex];
                    v[k3][pIndex] = c * vkp - s * vkq;
                    v[k3][qIndex] = s * vkp + c * vkq;
                }
            }
        }
    }
    axis0 = float3(v[0][0], v[1][0], v[2][0]);
    axis1 = float3(v[0][1], v[1][1], v[2][1]);
    axis2 = float3(v[0][2], v[1][2], v[2][2]);
}

[numthreads(GROUP_SIZE, 1, 1)] void InfoFinishPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint t = id.x;
    if (t >= g_counters[C_NEW_CHUNKS])
        return;

    const uint base = t * ACCUM_STRIDE;
    const uint count = g_accum[base + A_COUNT];
    const uint chunkIndex = p.chunkCount + t;
    g_chunks[chunkIndex].voxelCount = count;
    g_chunks[chunkIndex].exposedFaces = g_accum[base + A_EXPOSED];
    if (count == 0)
        return;

    const float h = p.voxelM;
    const float n = (float)count;
    const float3 mean = float3(g_accum[base + A_SUM + 0], g_accum[base + A_SUM + 1], g_accum[base + A_SUM + 2]) / n;
    const float3 low = float3(g_accum[base + A_MIN + 0], g_accum[base + A_MIN + 1], g_accum[base + A_MIN + 2]);
    const float3 high = float3(g_accum[base + A_MAX + 0], g_accum[base + A_MAX + 1], g_accum[base + A_MAX + 2]);
    g_chunks[chunkIndex].boundsMin = low * h;
    g_chunks[chunkIndex].boundsMax = (high + 1.0f) * h;
    g_chunks[chunkIndex].massCenter = (mean + 0.5f) * h;

    // 散らばり(ボクセルの単位で出してから h² を掛ける。位置をずらしても同じ値)
    const float h2 = h * h;
    const float xx = ((float)g_accum[base + A_SQUARE + 0] / n - mean.x * mean.x) * h2;
    const float yy = ((float)g_accum[base + A_SQUARE + 1] / n - mean.y * mean.y) * h2;
    const float zz = ((float)g_accum[base + A_SQUARE + 2] / n - mean.z * mean.z) * h2;
    const float xy = ((float)g_accum[base + A_SQUARE + 3] / n - mean.x * mean.y) * h2;
    const float xz = ((float)g_accum[base + A_SQUARE + 4] / n - mean.x * mean.z) * h2;
    const float yz = ((float)g_accum[base + A_SQUARE + 5] / n - mean.y * mean.z) * h2;
    const float trace = xx + yy + zz;
    g_chunks[chunkIndex].inertia[0] = n * (trace - xx);
    g_chunks[chunkIndex].inertia[1] = n * (trace - yy);
    g_chunks[chunkIndex].inertia[2] = n * (trace - zz);
    g_chunks[chunkIndex].inertia[3] = -n * xy;
    g_chunks[chunkIndex].inertia[4] = -n * xz;
    g_chunks[chunkIndex].inertia[5] = -n * yz;

    float3 axis0;
    float3 axis1;
    float3 axis2;
    SymmetricEigenvectors(xx, yy, zz, xy, xz, yz, axis0, axis1, axis2);
    g_chunks[chunkIndex].axis0 = axis0;
    g_chunks[chunkIndex].axis1 = axis1;
    g_chunks[chunkIndex].axis2 = axis2;
}

    [numthreads(GROUP_SIZE, 1, 1)] void ExtentPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    const uint chunk = index < p.gridCount ? g_chunkOf[index] : NO_INDEX;
    bool pending = IsTargetAfter(chunk, p);
    uint3 reach = uint3(0, 0, 0);
    if (pending) {
        const Chunk info = g_chunks[chunk];
        const float3 d = Center(Decode(index, p), p.voxelM) - info.massCenter;
        reach = asuint(abs(float3(dot(d, info.axis0), dot(d, info.axis1), dot(d, info.axis2))));
    }

    [loop] while (WaveActiveAnyTrue(pending)) {
        if (pending) {
            const uint leader = WaveReadLaneFirst(chunk);
            if (chunk == leader) {
                const uint3 most = WaveActiveMax(reach);  // 非負の float のビットは大小の順が同じ
                if (WaveIsFirstLane()) {
                    const uint base = (chunk - p.chunkCount) * ACCUM_STRIDE;
                    InterlockedMax(g_accum[base + A_REACH + 0], most.x);
                    InterlockedMax(g_accum[base + A_REACH + 1], most.y);
                    InterlockedMax(g_accum[base + A_REACH + 2], most.z);
                }
                pending = false;
            }
        }
    }
}

// --- 15〜16: つなぎ目(違う塊が隣り合う面を、塊の対ごとに数える → 表に詰める。§2.2 の 6)---
// 対象どうしは + の向きだけ、対象の外とは両方の向き(CPU の RebuildJoints と同じ)
[numthreads(GROUP_SIZE, 1, 1)] void FacesPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint index = id.x;
    const uint self = index < p.gridCount ? g_chunkOf[index] : NO_INDEX;
    const bool active = IsTargetAfter(self, p);
    const int3 c = int3(Decode(index, p));

    [unroll] for (uint d = 0; d < 6; ++d) {
        const int3 step = Step(d);
        uint key = NO_INDEX;
        int3 face = int3(0, 0, 0);
        int3 normal = int3(0, 0, 0);
        if (active) {
            const uint other = ChunkAtSigned(c + step, p);
            const bool skip = other == NO_INDEX || other == self || (other >= p.chunkCount && (d & 1u) != 0);
            if (!skip) {
                key = PairKey(self, other);
                face = 2 * c + 1 + step;  // 面の中心(半ボクセルの単位)
                normal = self < other ? step : -step;
            }
        }

        bool pending = key != NO_INDEX;
        [loop] while (WaveActiveAnyTrue(pending)) {
            if (pending) {
                const uint leader = WaveReadLaneFirst(key);
                if (key == leader) {
                    const uint faces = WaveActiveCountBits(true);
                    const int3 faceSum = WaveActiveSum(face);
                    const int3 normalSum = WaveActiveSum(normal);
                    if (WaveIsFirstLane()) {
                        const uint slot = HashInsert(key);
                        if (slot != NO_INDEX) {
                            const uint base = slot * HASH_STRIDE;
                            InterlockedAdd(g_hashSums[base + 0], (int)faces);
                            InterlockedAdd(g_hashSums[base + 1], faceSum.x);
                            InterlockedAdd(g_hashSums[base + 2], faceSum.y);
                            InterlockedAdd(g_hashSums[base + 3], faceSum.z);
                            InterlockedAdd(g_hashSums[base + 4], normalSum.x);
                            InterlockedAdd(g_hashSums[base + 5], normalSum.y);
                            InterlockedAdd(g_hashSums[base + 6], normalSum.z);
                        }
                    }
                    pending = false;
                }
            }
        }
    }
}

    // 表の埋まった所をつなぎ目の列へ(列の順は走る順で変わるが、次の Rank が値で順を決める)+ 塊の箱の大きさの仕上げ
    [numthreads(GROUP_SIZE, 1, 1)] void HashCompactPass(uint3 id : SV_DispatchThreadID) {
    const Params p = g_params[0];
    const uint t = id.x;
    const float h = p.voxelM;
    if (t < g_counters[C_NEW_CHUNKS]) {
        const uint base = t * ACCUM_STRIDE;
        const uint chunkIndex = p.chunkCount + t;
        g_chunks[chunkIndex].halfExtent0 = asfloat(g_accum[base + A_REACH + 0]) + 0.5f * h;
        g_chunks[chunkIndex].halfExtent1 = asfloat(g_accum[base + A_REACH + 1]) + 0.5f * h;
        g_chunks[chunkIndex].halfExtent2 = asfloat(g_accum[base + A_REACH + 2]) + 0.5f * h;
    }

    if (t < JOINT_CAPACITY)
        g_groupScan[t] = 0;  // 次の RankCountPass の数え先(群の数の欄はもう使わない)

    if (t >= HASH_CAPACITY)
        return;
    const uint key = g_hashKeys[t];
    if (key == NO_INDEX)
        return;

    uint jointIndex = 0;
    InterlockedAdd(g_counters[C_JOINTS], 1u, jointIndex);
    if (jointIndex >= JOINT_CAPACITY) {
        InterlockedOr(g_counters[C_OVERFLOW], 16u);
        return;
    }

    const uint base = t * HASH_STRIDE;
    const int faces = g_hashSums[base + 0];
    Joint joint = (Joint)0;
    joint.chunkA = key >> 16;
    joint.chunkB = key & 0xFFFFu;
    joint.faceCount = (uint)faces;
    joint.massCenter = float3(g_hashSums[base + 1], g_hashSums[base + 2], g_hashSums[base + 3]) / (float)faces *
                       (0.5f * h);
    const float3 normalSum = float3(g_hashSums[base + 4], g_hashSums[base + 5], g_hashSums[base + 6]);
    const float normalLength = length(normalSum);
    joint.normal = normalLength > 0 ? normalSum / normalLength : float3(0, 0, 0);
    joint.area = (float)faces * h * h;

    // 元の塊どうしのつなぎ目の切れ・傷みを引き継ぐ(ADR-0550 の 3)
    const uint originA = joint.chunkA < p.chunkCount ? joint.chunkA : g_chunks[joint.chunkA].origin;
    const uint originB = joint.chunkB < p.chunkCount ? joint.chunkB : g_chunks[joint.chunkB].origin;
    if (originA != originB) {
        const uint previous = PreviousFind(PairKey(originA, originB));
        if (previous != NO_INDEX) {
            const Joint old = g_oldJoints[previous];
            joint.flags = old.flags & FLAG_CUT;
            joint.damage = old.damage;
        }
    }

    // 切る順(点: 距離 − 向きの重み × 当たった向きへの奥行き。§2.2 の 7)
    const float3 d = joint.massCenter - p.impactPoint;
    joint.cutKey = length(d) - p.directionBias * max(0.0f, dot(d, p.direction));
    g_joints[jointIndex] = joint;
}

// --- 17: 切る順の位置(自分より前に来るつなぎ目を数える。鍵が等しければ塊の対の小さい方が前)---
// 群 = (自分の 256 本, 比べる相手の 256 本) の組。数は整数の原子の足し算で g_groupScan[j] に足す(足す順で値が変わらない)
groupshared float gs_keys[GROUP_SIZE];
groupshared uint gs_pairs[GROUP_SIZE];

[numthreads(GROUP_SIZE, 1, 1)] void RankCountPass(uint3 group : SV_GroupID, uint gi : SV_GroupIndex) {
    const uint jointCount = min(g_counters[C_JOINTS], (uint)JOINT_CAPACITY);
    if (group.x * GROUP_SIZE >= jointCount || group.y * GROUP_SIZE >= jointCount)
        return;  // 群の全部が列の外

    const uint other = group.y * GROUP_SIZE + gi;
    if (other < jointCount) {
        gs_keys[gi] = g_joints[other].cutKey;
        gs_pairs[gi] = PairKey(g_joints[other].chunkA, g_joints[other].chunkB);
    }
    GroupMemoryBarrierWithGroupSync();

    const uint j = group.x * GROUP_SIZE + gi;
    if (j >= jointCount)
        return;

    const float myKey = g_joints[j].cutKey;
    const uint myPair = PairKey(g_joints[j].chunkA, g_joints[j].chunkB);
    const uint count = min((uint)GROUP_SIZE, jointCount - group.y * GROUP_SIZE);
    uint rank = 0;
    for (uint s = 0; s < count; ++s) {
        const float key = gs_keys[s];
        if (key < myKey || (key == myKey && gs_pairs[s] < myPair))
            rank += 1;
    }
    if (rank != 0)
        InterlockedAdd(g_groupScan[j], rank);
}

// --- 18: 近い順に G × 面積 × (1 − 傷み) を払える所まで切り、払えなかった 1 つに傷み(1 群・前からの和)---
groupshared uint gs_stop;
groupshared uint gs_cut;

[numthreads(SCAN_SIZE, 1, 1)] void CutPass(uint gi : SV_GroupIndex) {
    const Params p = g_params[0];
    const uint jointCount = min(g_counters[C_JOINTS], (uint)JOINT_CAPACITY);
    if (gi == 0) {
        gs_stop = 0;
        gs_cut = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    // 順の位置からつなぎ目の列を作る(1 群なので、壁の後に同じ群のスレッドが読める)
    for (uint j0 = gi; j0 < jointCount; j0 += SCAN_SIZE)
        g_order[g_groupScan[j0]] = j0;
    DeviceMemoryBarrierWithGroupSync();

    const float budget = p.energyJ;
    float carry = 0;
    for (uint base = 0; base < jointCount; base += SCAN_SIZE) {
        const uint i = base + gi;
        const uint j = i < jointCount ? g_order[i] : NO_INDEX;
        bool live = false;
        float fullCost = 0;
        float damage = 0;
        if (j != NO_INDEX) {
            live = (g_joints[j].flags & FLAG_CUT) == 0;  // 前の衝撃で切れたままのものは払わない
            fullCost = p.fractureG * g_joints[j].area;
            damage = g_joints[j].damage;
        }
        const float cost = live ? fullCost * (1.0f - damage) : 0.0f;
        float exclusive = 0;
        float total = 0;
        const float inclusive = GroupInclusiveScanF(cost, gi, exclusive, total);
        const float before = carry + exclusive;
        const float after = carry + inclusive;
        if (live) {
            if (after <= budget) {
                g_joints[j].flags |= FLAG_CUT;
                InterlockedAdd(gs_cut, 1u);
            } else if (before <= budget) {
                g_joints[j].damage = min(1.0f, damage + (budget - before) / fullCost);
                gs_stop = 1;
            }
        }
        carry += total;
        GroupMemoryBarrierWithGroupSync();
        if (gs_stop != 0)
            break;
    }

    if (gi == 0) {
        g_counters[C_JOINTS_CUT] = gs_cut;
        g_counters[C_ENERGY_USED] = asuint(gs_stop != 0 ? budget : carry);
    }
}
