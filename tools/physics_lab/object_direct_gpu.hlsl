// object_direct_gpu.hlsl — 物ごとの直接の解き(T-1425・O-2c の捨てる試作)を GPU の Compute で。1 物 = 1 スレッドグループ。
// 式は shaders/common/physics_object_ldlt.hlsli(CPU の手本 object_fixed.cpp と共通。同じ入力からビット単位で同じ値になる)。
// 段取り(消す順・ブロック・寄与・段)は CPU が作って g_schedule に置く(object_fixed.cpp の ObjectPlan::Schedule)。
// 段ごとに: ① 目標のブロックを A − Σ L W ᵀ で引き寄せる(36 語をスレッドに分ける)→ ② 対角の 6×6 を分解(列ごと)
//           → ③ 下のブロックの行を W・L に(行ごと)。段の間はグループの同期。
// 素直な形(最小の次数の順)は段 = 塊の数、段の順(奇数・偶数の縮約)は段 ≈ log₂ 塊の数。同じカーネルで、段取りだけが違う。
// 語はデバイスのメモリ(1 物の語は塊 32 で約 20 KB・塊 256 で約 0.7 MB。groupshared に入らない)。
// tools の中なので shaders/common に足さない(fixed.hlsli は読むだけ)。
// T-1444: 物ごとにスケジュールが違ってよい。物の表 g_objects(スケジュールの始まり・語の始まり・グループのレベル数)から引く。
// 1 グループに物を詰める時は、同期の回数をグループの中で揃える(グループのレベル数 = 詰めた物の最大。CPU が並べて入れる)。
#include "common/physics_object_ldlt.hlsli"

RWStructuredBuffer<int64_t> g_words : register(u0);  // 1 物ぶんの語 × 物の数(object_fixed.h の並び)
RWStructuredBuffer<uint> g_schedule : register(u1);  // スケジュール(物ごとに続けて置く。同じ形の物は同じ所を指す)
RWStructuredBuffer<uint> g_objects : register(u2);   // 物ごとに 4 語: スケジュール・語の始まり・分解と代入のレベル数

cbuffer Constants : register(b0) {
    uint g_scheduleLength;  // スケジュールの語の数(groupshared へ写す形だけ。全部の物が始まり 0 の時だけ使える)
    uint g_objectCount;     // 物の数(グループに物を詰める時、余りの物を走らせない)
};

// 形の違い(T-1437。CMake が -D で渡す。既定は T-1425 の v2):
//   THREADS: グループのスレッドの数
//   SCHEDULE_IN_GROUPSHARED: 1 = 段取りを groupshared(30 KB)へ写す(v2)/ 0 = デバイスのメモリから読む(全部の物で同じなのでキャッシュに乗る)
//   DIAG_LANES: 1 = 対角の 6×6 の分解を 1 列 6 スレッド(行ごと)に割る(右から消す形・和は 128bit のまま足すので結果は同じ)
#ifndef THREADS
#define THREADS 64
#endif
#ifndef SCHEDULE_IN_GROUPSHARED
#define SCHEDULE_IN_GROUPSHARED 1
#endif
#ifndef DIAG_LANES
#define DIAG_LANES 0
#endif
//   OBJECT_LANES: 1 物のスレッドの数(既定 = THREADS。小さくすると 1 グループに THREADS / OBJECT_LANES 個の物を詰める)
#ifndef OBJECT_LANES
#define OBJECT_LANES THREADS
#endif
#define OBJECTS_PER_GROUP (THREADS / OBJECT_LANES)

static const uint SCHEDULE_CAPACITY = 7680;  // 30 KB。段取りはグループの始めに groupshared へ写す(依る読み出しの待ちを減らす)
#if SCHEDULE_IN_GROUPSHARED
groupshared uint gs_schedule[SCHEDULE_CAPACITY];
#define SCHEDULE_WORD(i) gs_schedule[i]
#else
#define SCHEDULE_WORD(i) g_schedule[i]
#endif

void LoadSchedule(uint thread) {
#if SCHEDULE_IN_GROUPSHARED
    for (uint i = thread; i < g_scheduleLength; i += THREADS)
        gs_schedule[i] = g_schedule[i];

    GroupMemoryBarrierWithGroupSync();
#endif
}

// 段取りの表の番号(object_fixed.cpp の Schedule と同じ)
static const uint S_BLOCK_ROW = 4;
static const uint S_CONTRIBUTION_START = 5;
static const uint S_CONTRIBUTIONS = 6;
static const uint S_LOWER_START = 7;
static const uint S_LOWER_LIST = 8;
static const uint S_ROW_START = 9;
static const uint S_ROW_LIST = 10;
static const uint S_LEVEL_COLUMN_START = 11;
static const uint S_LEVEL_COLUMNS = 12;
static const uint S_LEVEL_BLOCK_START = 13;
static const uint S_LEVEL_BLOCKS = 14;
static const uint S_BLOCK_COLUMN = 15;

uint Table(uint base, uint table, uint index) {
    return SCHEDULE_WORD(base + SCHEDULE_WORD(base + table) + index);
}

struct Layout {
    uint s;            // スケジュールの始まり
    uint groupLevels;  // グループの中で揃えるレベル数(詰めた物の最大)
    uint n;
    uint blocks;
    uint levels;
    uint a;  // 語の始まり(この物)
    uint l;
    uint w;
    uint d;
    uint rhs;
    uint z;
    uint x;
};

Layout MakeLayout(uint object, uint levelsSlot) {
    Layout layout;
    const uint entry = min(object, g_objectCount - 1) * 4;  // 余りの物は最後の物を指す(同じグループでレベル数も同じ)
    layout.s = g_objects[entry];
    layout.groupLevels = g_objects[entry + levelsSlot];
    layout.n = SCHEDULE_WORD(layout.s);
    layout.blocks = SCHEDULE_WORD(layout.s + 1);
    layout.levels = SCHEDULE_WORD(layout.s + 2);
    layout.a = g_objects[entry + 1];
    layout.l = layout.a + layout.blocks * 36;
    layout.w = layout.a + layout.blocks * 72;
    layout.d = layout.a + layout.blocks * 108;
    layout.rhs = layout.d + layout.n * 12;
    layout.z = layout.d + layout.n * 18;
    layout.x = layout.d + layout.n * 24;
    return layout;
}

ObjDiagonalFactor LoadFactor(Layout layout, uint column) {
    ObjDiagonalFactor factor;
    [unroll] for (uint e = 0; e < 36; ++e)
        factor.lower.v[e] = g_words[layout.l + column * 36 + e];

    [unroll] for (uint t = 0; t < 6; ++t) {
        factor.pivots.v[t] = g_words[layout.d + column * 12 + t];
        factor.reciprocals.v[t] = g_words[layout.d + column * 12 + 6 + t];
    }

    return factor;
}

#if DIAG_LANES
// --- 対角の分解を 1 列 6 スレッド(行 i ごと)に割る(T-1437)---
// 右から消す形: 段 p で行 p が D_p と逆数を作り、行 i > p が scaled(i, p)・L(i, p) を作って、自分の行の 128bit の和へ
// L(i, p) × scaled(j, p)(p < j ≤ i)を足す。和は厳密(足す順に依らない)なので、ObjFactorDiagonal(左から引き寄せる形)と
// ビット単位で同じ値になる。1 スレッドの持つ語は 6 × 4 で済む(1 スレッドで 6×6 を解くと 36 × 3 語を持ち、並ぶグループが減る)
static const uint DIAG_COLUMNS = OBJECT_LANES / 6;  // 1 物で 1 回に分解する列の数
groupshared int64_t gs_scaled[OBJECTS_PER_GROUP * DIAG_COLUMNS * 36];  // [物][列][p][i] = scaled(i, p)(i > p)・[p][p] = D_p
groupshared int64_t gs_reciprocal[OBJECTS_PER_GROUP * DIAG_COLUMNS * 6];

// グループの物の列の数の最大(同期の回数を揃える。1 グループ 1 物なら自分の数。T-1444)
#if OBJECTS_PER_GROUP > 1
groupshared uint gs_groupColumns;
#endif
uint GroupMaxColumns(uint columnCount, uint thread, uint lane) {
#if OBJECTS_PER_GROUP > 1
    if (thread == 0)
        gs_groupColumns = 0;

    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
        InterlockedMax(gs_groupColumns, columnCount);

    GroupMemoryBarrierWithGroupSync();
    const uint value = gs_groupColumns;
    GroupMemoryBarrierWithGroupSync();
    return value;
#else
    return columnCount;
#endif
}

// groupColumns(グループの中の最大)で回す回数を揃える。objectActive が偽の物は書かない
void FactorDiagonalLanes(Layout layout, uint columnBegin, uint columnCount, uint groupColumns, uint lane, uint slot,
                         bool objectActive) {
    const uint chunks = (groupColumns + DIAG_COLUMNS - 1) / DIAG_COLUMNS;
    const uint local = lane / 6;
    const uint i = lane % 6;
    const uint slotColumn = slot * DIAG_COLUMNS + local;
    const uint base = slotColumn * 36;
    for (uint chunk = 0; chunk < chunks; ++chunk) {
        const uint a = chunk * DIAG_COLUMNS + local;
        const bool active = objectActive && local < DIAG_COLUMNS && a < columnCount;
        const uint k = active ? Table(layout.s, S_LEVEL_COLUMNS, columnBegin + a) : 0;
        int64_t s[6];
        FxU128 sum[6];
        int64_t lower[6];
        [unroll] for (uint j = 0; j < 6; ++j) {
            s[j] = active && j <= i ? g_words[layout.w + k * 36 + i * 6 + j] : 0;
            sum[j] = ObjWideZero();
            lower[j] = 0;
        }

        int64_t pivot = 0;
        int64_t reciprocal = 0;
        [unroll] for (uint p = 0; p < 6; ++p) {
            // 段 p: 行 p は D_p、行 i > p は scaled(i, p) を出す
            const int64_t value = ObjSubtractSum(s[p], sum[p]);
            if (active && i == p) {
                if (value > (s[p] >> OBJ_PIVOT_FLOOR_SHIFT)) {
                    pivot = value;
                    reciprocal = ObjReciprocal(value);
                }

                gs_scaled[base + p * 6 + p] = pivot;
                gs_reciprocal[slotColumn * 6 + p] = reciprocal;
            }

            if (active && i > p)
                gs_scaled[base + p * 6 + i] = value;

            GroupMemoryBarrierWithGroupSync();

            // L(i, p) と、行 i の残りの和
            if (active && i > p) {
                const int64_t l = ObjDividePivot(value, gs_scaled[base + p * 6 + p], gs_reciprocal[slotColumn * 6 + p],
                                                 OBJ_FACTOR_SHIFT);
                lower[p] = l;
                [unroll] for (uint j = 0; j < 6; ++j) {
                    if (j > p && j <= i)
                        sum[j] = ObjWideMulAdd(sum[j], l, gs_scaled[base + p * 6 + j]);
                }
            }
        }

        if (active) {
            [unroll] for (uint j = 0; j < 6; ++j)
                g_words[layout.l + k * 36 + i * 6 + j] = lower[j];

            g_words[layout.d + k * 12 + i] = pivot;
            g_words[layout.d + k * 12 + 6 + i] = reciprocal;
        }

        GroupMemoryBarrierWithGroupSync();
    }
}
#endif

[numthreads(THREADS, 1, 1)]
void FactorPass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    if (group.x * OBJECTS_PER_GROUP >= g_objectCount)
        return;

    const uint slot = thread / OBJECT_LANES;
    const uint lane = thread % OBJECT_LANES;
    const uint object = group.x * OBJECTS_PER_GROUP + slot;
    const bool objectActive = object < g_objectCount;
    LoadSchedule(thread);
    const Layout layout = MakeLayout(object, 2);
    for (uint level = 0; level < layout.groupLevels; ++level) {
        // レベル数の少ない物は、自分のレベルが尽きたら空のレベルで同期だけ合わせる(T-1444)
        const bool levelActive = objectActive && level < layout.levels;
        const uint columnBegin = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level) : 0;
        const uint columnCount = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level + 1) - columnBegin : 0;
        const uint blockBegin = levelActive ? Table(layout.s, S_LEVEL_BLOCK_START, level) : 0;
        const uint blockCount = levelActive ? Table(layout.s, S_LEVEL_BLOCK_START, level + 1) - blockBegin : 0;

        // ① 引き寄せ(目標 = 段の列の対角 + 下のブロック)。結果は W の置き場へ
        for (uint e = lane; objectActive && e < (columnCount + blockCount) * 36; e += OBJECT_LANES) {
            const uint target = e / 36;
            const uint entry = e % 36;
            const uint block = target < columnCount ? Table(layout.s, S_LEVEL_COLUMNS, columnBegin + target)
                                                    : Table(layout.s, S_LEVEL_BLOCKS, blockBegin + target - columnCount);
            const uint r = entry / 6;
            const uint c = entry % 6;
            FxU128 sum = ObjWideZero();
            const uint pairEnd = Table(layout.s, S_CONTRIBUTION_START, block + 1);
            for (uint p = Table(layout.s, S_CONTRIBUTION_START, block); p < pairEnd; ++p) {
                const uint left = Table(layout.s, S_CONTRIBUTIONS, 2 * p);
                const uint right = Table(layout.s, S_CONTRIBUTIONS, 2 * p + 1);
                [unroll] for (uint t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, g_words[layout.l + left * 36 + r * 6 + t],
                                        g_words[layout.w + right * 36 + c * 6 + t]);
            }

            g_words[layout.w + block * 36 + entry] = ObjSubtractSum(g_words[layout.a + block * 36 + entry], sum);
        }

        DeviceMemoryBarrierWithGroupSync();

        // ② 対角の分解
#if DIAG_LANES
        FactorDiagonalLanes(layout, columnBegin, columnCount, GroupMaxColumns(columnCount, thread, lane), lane, slot,
                            objectActive);
#else
        for (uint a = lane; objectActive && a < columnCount; a += OBJECT_LANES) {
            const uint k = Table(layout.s, S_LEVEL_COLUMNS, columnBegin + a);
            ObjBlock s;
            [unroll] for (uint e = 0; e < 36; ++e)
                s.v[e] = g_words[layout.w + k * 36 + e];

            const ObjDiagonalFactor factor = ObjFactorDiagonal(s);
            [unroll] for (uint z = 0; z < 36; ++z)
                g_words[layout.l + k * 36 + z] = factor.lower.v[z];

            [unroll] for (uint t = 0; t < 6; ++t) {
                g_words[layout.d + k * 12 + t] = factor.pivots.v[t];
                g_words[layout.d + k * 12 + 6 + t] = factor.reciprocals.v[t];
            }
        }
#endif

        DeviceMemoryBarrierWithGroupSync();

        // ③ 下のブロックの行: W = S L̃⁻ᵀ・L = W D⁻¹
        for (uint e = lane; objectActive && e < blockCount * 6; e += OBJECT_LANES) {
            const uint block = Table(layout.s, S_LEVEL_BLOCKS, blockBegin + e / 6);
            const uint r = e % 6;
            const ObjDiagonalFactor factor = LoadFactor(layout, Table(layout.s, S_BLOCK_COLUMN, block));
            ObjRow s;
            [unroll] for (uint t = 0; t < 6; ++t)
                s.v[t] = g_words[layout.w + block * 36 + r * 6 + t];

            const ObjRow w = ObjSolveRowW(factor, s);
            const ObjRow l = ObjLowerFromW(factor, w);
            [unroll] for (uint u = 0; u < 6; ++u) {
                g_words[layout.w + block * 36 + r * 6 + u] = w.v[u];
                g_words[layout.l + block * 36 + r * 6 + u] = l.v[u];
            }
        }

        DeviceMemoryBarrierWithGroupSync();
    }
}

// --- T-1522: 1 ティックの測りの組み立ての代わり(値は変えない。時間だけ)---
// 書き戻す値は前と同じ(物の数が 0xFFFFFFFF の時だけ和が入る = コンパイラに計算を消させない)
int64_t KeepOnly(int64_t value, int64_t computed) {
    return value + (g_objectCount == 0xFFFFFFFFu ? computed : 0);
}

// 右辺の組み立ての代わり: 列 k ごとに、対角のブロック(接触の項の代わり。36 語 ≒ 接触 4 点 × 3 行 × 3 語)と、
// 行・列のブロック(物の中のジョイントの J f の代わり)を今の X に掛けて和を取る
void BuildRhs(Layout layout, uint lane) {
    for (uint k = lane; k < layout.n; k += OBJECT_LANES) {
        const uint rowEnd = Table(layout.s, S_ROW_START, k + 1);
        const uint lowerEnd = Table(layout.s, S_LOWER_START, k + 1);
        [unroll] for (uint r = 0; r < 6; ++r) {
            FxU128 sum = ObjWideZero();
            [unroll] for (uint t = 0; t < 6; ++t)
                sum = ObjWideMulAdd(sum, g_words[layout.a + k * 36 + r * 6 + t], g_words[layout.x + k * 6 + t]);

            for (uint p = Table(layout.s, S_ROW_START, k); p < rowEnd; ++p) {
                const uint block = Table(layout.s, S_ROW_LIST, p);
                const uint m = Table(layout.s, S_BLOCK_COLUMN, block);
                [unroll] for (uint t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, g_words[layout.a + block * 36 + r * 6 + t], g_words[layout.x + m * 6 + t]);
            }

            for (uint q = Table(layout.s, S_LOWER_START, k); q < lowerEnd; ++q) {
                const uint block = Table(layout.s, S_LOWER_LIST, q);
                const uint i = Table(layout.s, S_BLOCK_ROW, block);
                [unroll] for (uint t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, g_words[layout.a + block * 36 + t * 6 + r], g_words[layout.x + i * 6 + t]);
            }

            const uint index = layout.rhs + k * 6 + r;
            g_words[index] = KeepOnly(g_words[index], ObjSubtractSum(0, sum));
        }
    }
}

// 前と後ろの代入(右辺 → X)。列ごとに 1 スレッド。withRhs なら同じパスの頭で右辺を組み立てる(T-1522 の案 2)
void SolveObjects(uint3 group, uint thread, bool withRhs) {
    const uint slot = thread / OBJECT_LANES;
    const uint lane = thread % OBJECT_LANES;
    const uint object = group.x * OBJECTS_PER_GROUP + slot;
    const bool objectActive = object < g_objectCount;
    LoadSchedule(thread);
    const Layout layout = MakeLayout(object, 3);
    if (withRhs) {
        if (objectActive)
            BuildRhs(layout, lane);

        DeviceMemoryBarrierWithGroupSync();
    }

    for (uint level = 0; level < layout.groupLevels; ++level) {
        const bool levelActive = objectActive && level < layout.levels;
        const uint columnBegin = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level) : 0;
        const uint columnEnd = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level + 1) : 0;
        for (uint a = columnBegin + lane; a < columnEnd; a += OBJECT_LANES) {
            const uint k = Table(layout.s, S_LEVEL_COLUMNS, a);
            ObjRow c;
            const uint rowEnd = Table(layout.s, S_ROW_START, k + 1);
            [unroll] for (uint r = 0; r < 6; ++r) {
                FxU128 sum = ObjWideZero();
                for (uint p = Table(layout.s, S_ROW_START, k); p < rowEnd; ++p) {
                    const uint block = Table(layout.s, S_ROW_LIST, p);
                    const uint m = Table(layout.s, S_BLOCK_COLUMN, block);
                    [unroll] for (uint t = 0; t < 6; ++t)
                        sum = ObjWideMulAdd(sum, g_words[layout.l + block * 36 + r * 6 + t],
                                            g_words[layout.z + m * 6 + t]);
                }

                c.v[r] = ObjSubtractSum(g_words[layout.rhs + k * 6 + r], sum);
            }

            const ObjForward forward = ObjForwardDiagonal(LoadFactor(layout, k), c);
            [unroll] for (uint t = 0; t < 6; ++t) {
                g_words[layout.z + k * 6 + t] = forward.z.v[t];
                g_words[layout.x + k * 6 + t] = forward.y.v[t];
            }
        }

        DeviceMemoryBarrierWithGroupSync();
    }

    for (uint back = 0; back < layout.groupLevels; ++back) {
        const uint level = layout.groupLevels - 1 - back;
        const bool levelActive = objectActive && level < layout.levels;
        const uint columnBegin = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level) : 0;
        const uint columnEnd = levelActive ? Table(layout.s, S_LEVEL_COLUMN_START, level + 1) : 0;
        for (uint a = columnBegin + lane; a < columnEnd; a += OBJECT_LANES) {
            const uint k = Table(layout.s, S_LEVEL_COLUMNS, a);
            ObjRow c;
            const uint lowerEnd = Table(layout.s, S_LOWER_START, k + 1);
            [unroll] for (uint t = 0; t < 6; ++t) {
                FxU128 sum = ObjWideZero();
                for (uint p = Table(layout.s, S_LOWER_START, k); p < lowerEnd; ++p) {
                    const uint block = Table(layout.s, S_LOWER_LIST, p);
                    const uint i = Table(layout.s, S_BLOCK_ROW, block);
                    [unroll] for (uint r = 0; r < 6; ++r)
                        sum = ObjWideMulAdd(sum, g_words[layout.l + block * 36 + r * 6 + t],
                                            g_words[layout.x + i * 6 + r]);
                }

                c.v[t] = ObjSubtractSum(g_words[layout.x + k * 6 + t], sum);
            }

            const ObjRow x = ObjBackwardDiagonal(LoadFactor(layout, k), c);
            [unroll] for (uint u = 0; u < 6; ++u)
                g_words[layout.x + k * 6 + u] = x.v[u];
        }

        DeviceMemoryBarrierWithGroupSync();
    }
}

[numthreads(THREADS, 1, 1)]
void SolvePass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    if (group.x * OBJECTS_PER_GROUP >= g_objectCount)
        return;

    SolveObjects(group, thread, false);
}

// 右辺の組み立て + 代入を 1 つのパスで(T-1522 の案 2)
[numthreads(THREADS, 1, 1)]
void SolveFusedPass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    if (group.x * OBJECTS_PER_GROUP >= g_objectCount)
        return;

    SolveObjects(group, thread, true);
}

// 右辺の組み立てだけ(案 2 と比べる元)
[numthreads(THREADS, 1, 1)]
void RhsPass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    if (group.x * OBJECTS_PER_GROUP >= g_objectCount)
        return;

    LoadSchedule(thread);
    const uint object = group.x * OBJECTS_PER_GROUP + thread / OBJECT_LANES;
    if (object < g_objectCount)
        BuildRhs(MakeLayout(object, 3), thread % OBJECT_LANES);
}

// 左辺の組み立ての代わり: ブロックごとに 36 語を読んで、2 乗の和を取って書き戻す(k J Jᵀ の積の数と同じ程度)
[numthreads(THREADS, 1, 1)]
void LhsPass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    if (group.x * OBJECTS_PER_GROUP >= g_objectCount)
        return;

    LoadSchedule(thread);
    const uint object = group.x * OBJECTS_PER_GROUP + thread / OBJECT_LANES;
    if (object >= g_objectCount)
        return;

    const Layout layout = MakeLayout(object, 3);
    for (uint block = thread % OBJECT_LANES; block < layout.blocks; block += OBJECT_LANES) {
        FxU128 sum = ObjWideZero();
        [unroll] for (uint e = 0; e < 36; ++e)
            sum = ObjWideMulAdd(sum, g_words[layout.a + block * 36 + e], g_words[layout.a + block * 36 + e]);

        const uint index = layout.a + block * 36;
        g_words[index] = KeepOnly(g_words[index], ObjSubtractSum(0, sum));
    }
}
