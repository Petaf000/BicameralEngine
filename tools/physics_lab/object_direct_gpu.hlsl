// object_direct_gpu.hlsl — 物ごとの直接の解き(T-1425・O-2c の捨てる試作)を GPU の Compute で。1 物 = 1 スレッドグループ。
// 式は object_ldlt.hlsli(CPU の手本 object_fixed.cpp と共通。同じ入力からビット単位で同じ値になる)。
// 段取り(消す順・ブロック・寄与・段)は CPU が作って g_schedule に置く(object_fixed.cpp の ObjectPlan::Schedule)。
// 段ごとに: ① 目標のブロックを A − Σ L W ᵀ で引き寄せる(36 語をスレッドに分ける)→ ② 対角の 6×6 を分解(列ごと)
//           → ③ 下のブロックの行を W・L に(行ごと)。段の間はグループの同期。
// 素直な形(最小の次数の順)は段 = 塊の数、段の順(奇数・偶数の縮約)は段 ≈ log₂ 塊の数。同じカーネルで、段取りだけが違う。
// 語はデバイスのメモリ(1 物の語は塊 32 で約 20 KB・塊 256 で約 0.7 MB。groupshared に入らない)。
// tools の中なので shaders/common に足さない(fixed.hlsli は読むだけ)。
#include "object_ldlt.hlsli"

RWStructuredBuffer<int64_t> g_words : register(u0);  // 1 物ぶんの語 × 物の数(object_fixed.h の並び)
RWStructuredBuffer<uint> g_schedule : register(u1);  // 段取り(全部の物で同じ)

cbuffer Constants : register(b0) {
    uint g_scheduleLength;  // 段取りの語の数(SCHEDULE_CAPACITY 以下。超える物は走らせない)
};

static const uint THREADS = 64;
static const uint SCHEDULE_CAPACITY = 7680;  // 30 KB。段取りはグループの始めに groupshared へ写す(依る読み出しの待ちを減らす)
groupshared uint gs_schedule[SCHEDULE_CAPACITY];

void LoadSchedule(uint thread) {
    for (uint i = thread; i < g_scheduleLength; i += THREADS)
        gs_schedule[i] = g_schedule[i];

    GroupMemoryBarrierWithGroupSync();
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

uint Table(uint table, uint index) {
    return gs_schedule[gs_schedule[table] + index];
}

struct Layout {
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

Layout MakeLayout(uint object) {
    Layout layout;
    layout.n = gs_schedule[0];
    layout.blocks = gs_schedule[1];
    layout.levels = gs_schedule[2];
    layout.a = object * gs_schedule[3];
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

[numthreads(THREADS, 1, 1)]
void FactorPass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    LoadSchedule(thread);
    const Layout layout = MakeLayout(group.x);
    for (uint level = 0; level < layout.levels; ++level) {
        const uint columnBegin = Table(S_LEVEL_COLUMN_START, level);
        const uint columnCount = Table(S_LEVEL_COLUMN_START, level + 1) - columnBegin;
        const uint blockBegin = Table(S_LEVEL_BLOCK_START, level);
        const uint blockCount = Table(S_LEVEL_BLOCK_START, level + 1) - blockBegin;

        // ① 引き寄せ(目標 = 段の列の対角 + 下のブロック)。結果は W の置き場へ
        for (uint e = thread; e < (columnCount + blockCount) * 36; e += THREADS) {
            const uint target = e / 36;
            const uint entry = e % 36;
            const uint block = target < columnCount ? Table(S_LEVEL_COLUMNS, columnBegin + target)
                                                    : Table(S_LEVEL_BLOCKS, blockBegin + target - columnCount);
            const uint r = entry / 6;
            const uint c = entry % 6;
            FxU128 sum = ObjWideZero();
            const uint pairEnd = Table(S_CONTRIBUTION_START, block + 1);
            for (uint p = Table(S_CONTRIBUTION_START, block); p < pairEnd; ++p) {
                const uint left = Table(S_CONTRIBUTIONS, 2 * p);
                const uint right = Table(S_CONTRIBUTIONS, 2 * p + 1);
                [unroll] for (uint t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, g_words[layout.l + left * 36 + r * 6 + t],
                                        g_words[layout.w + right * 36 + c * 6 + t]);
            }

            g_words[layout.w + block * 36 + entry] = ObjSubtractSum(g_words[layout.a + block * 36 + entry], sum);
        }

        DeviceMemoryBarrierWithGroupSync();

        // ② 対角の分解
        for (uint a = thread; a < columnCount; a += THREADS) {
            const uint k = Table(S_LEVEL_COLUMNS, columnBegin + a);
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

        DeviceMemoryBarrierWithGroupSync();

        // ③ 下のブロックの行: W = S L̃⁻ᵀ・L = W D⁻¹
        for (uint e = thread; e < blockCount * 6; e += THREADS) {
            const uint block = Table(S_LEVEL_BLOCKS, blockBegin + e / 6);
            const uint r = e % 6;
            const ObjDiagonalFactor factor = LoadFactor(layout, Table(S_BLOCK_COLUMN, block));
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

// 前と後ろの代入(右辺 → X)。列ごとに 1 スレッド
[numthreads(THREADS, 1, 1)]
void SolvePass(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
    LoadSchedule(thread);
    const Layout layout = MakeLayout(group.x);
    for (uint level = 0; level < layout.levels; ++level) {
        const uint columnBegin = Table(S_LEVEL_COLUMN_START, level);
        const uint columnEnd = Table(S_LEVEL_COLUMN_START, level + 1);
        for (uint a = columnBegin + thread; a < columnEnd; a += THREADS) {
            const uint k = Table(S_LEVEL_COLUMNS, a);
            ObjRow c;
            const uint rowEnd = Table(S_ROW_START, k + 1);
            [unroll] for (uint r = 0; r < 6; ++r) {
                FxU128 sum = ObjWideZero();
                for (uint p = Table(S_ROW_START, k); p < rowEnd; ++p) {
                    const uint block = Table(S_ROW_LIST, p);
                    const uint m = Table(S_BLOCK_COLUMN, block);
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

    for (uint back = 0; back < layout.levels; ++back) {
        const uint level = layout.levels - 1 - back;
        const uint columnBegin = Table(S_LEVEL_COLUMN_START, level);
        const uint columnEnd = Table(S_LEVEL_COLUMN_START, level + 1);
        for (uint a = columnBegin + thread; a < columnEnd; a += THREADS) {
            const uint k = Table(S_LEVEL_COLUMNS, a);
            ObjRow c;
            const uint lowerEnd = Table(S_LOWER_START, k + 1);
            [unroll] for (uint t = 0; t < 6; ++t) {
                FxU128 sum = ObjWideZero();
                for (uint p = Table(S_LOWER_START, k); p < lowerEnd; ++p) {
                    const uint block = Table(S_LOWER_LIST, p);
                    const uint i = Table(S_BLOCK_ROW, block);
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
