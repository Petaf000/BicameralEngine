// cell_coarsen.hlsl — C-6「器が尽きたら粗く」(design-cells §5.4・§6.1・D-725・D-468)の GPU の捨てる試作(T-1489)。
// ページのプール(上限つき・空きはリングのキュー)・同心の輪(レベル 0〜3 のスロット)・粗くする / 細かくする・⑤ の制御を、
// すべて GPU で回す(CPU は 1 ティックのパスを並べるだけで、状態を読まない)。CPU のモデル(tests/cell_coarsen_order.h)と同じ並び。
// 呼ぶ順と場面は tests/gpu_cell_coarsen_bench.cpp。
//
// 1 ティックのパス:
//   出来事   CcEventMark(雲に触れる葉を一覧へ)→ CcArgs → CcEventMeasure(足す量・ページの要求)→ CcScanLocal → CcGrant → CcEventApply
//   ページ   CcPage(1 グループ = 1 ページ: 軸ごとの拡散 → 一様なら畳む / 畳まないなら戻した時に増えるページを数える)
//   制御     CcControl(1 スレッド: 取れない要求があれば 1 段粗く・HOLD が経って予測が 85 % 以下なら 1 段戻す)
//   木       レベル 1〜3 に CcCoarsenMark → CcScanLocal → CcGrant → CcCoarsenApply、レベル 3〜1 に CcRefine*(同じ形)
//   終わり   CcTickEnd(使用・段数を記録)
// ページの要求はスキャン(要求の数の前置和)で順位を決め、パスの初めの空きの数までを番号の順に配る(原子的な順に頼らない)。
// 返すページはキューの尾へ原子的に足す(番号の並びは変わるが、結果はページの番号によらない)。
// 計測専用なので shaders/bench/ に置く(シミュの共通部分には足さない)。

RWByteAddressBuffer slots : register(u0);   // スロット 16 B: 状態(0 外・1 葉・2 内側)・ページ・一様の値・出来事の足す量
RWByteAddressBuffer pool : register(u1);    // ページ × 512 セル(u32)
RWByteAddressBuffer owners : register(u2);  // ページ → スロット
RWByteAddressBuffer freeQueue : register(u3);   // 空きのページのリング(頭と尾は state の S_HEAD・S_TAIL)
RWByteAddressBuffer state : register(u4);       // 制御・計器・帳簿(S_*)・ティックごとの記録
RWByteAddressBuffer scan : register(u5);        // 要求 [0, SLOT_COUNT)・順位・グループの和・グループの始まり
RWByteAddressBuffer candidates : register(u6);  // そのパスで扱うスロットの一覧
RWByteAddressBuffer dispatchArgs : register(u7);
StructuredBuffer<uint4> clouds : register(t0);  // 雲 x | z << 16・y・半径・振幅(1/4 m)

cbuffer CcConstants : register(b0) {
    uint tick;
    uint cloudFirst;
    uint cloudCount;
    uint capacity;
    uint passLevel;     // 粗くする / 細かくする のレベル
    uint elementBase;   // スキャンの要素 0 のスロット
    uint elementCount;  // スキャンの要素の数
    uint padding;
};

#define PAGE_CELLS 512
#define SLOT_COUNT 84240
#define NO_PAGE 0xFFFFFFFFu
#define FOLD_EPS 64
#define SCAN_GROUP 1024
#define SCAN_GROUPS_MAX 128
#define MAX_STEPS 16

#define STATE_OUTSIDE 0
#define STATE_LEAF 1
#define STATE_INTERIOR 2

// --- state の語(tests/gpu_cell_coarsen_bench.cpp と同じ)---
#define S_HEAD 0
#define S_TAIL 1
#define S_LEDGER 2    // 2 語(下・上)
#define S_INJECTED 4  // 2 語
#define S_SHORT_TICK 6
#define S_SHORT_TOTAL 7
#define S_SHORT_TICKS 8
#define S_LAST_SHORT 9
#define S_RADIUS 10  // 3 語
#define S_STEPS 13
#define S_STACK 14  // 16 語
#define S_LAST_CHANGE 30
#define S_LAST_RESTORE 31
#define S_LAST_COARSEN 32
#define S_HOLD 33
#define S_COARSEN_EVENTS 34
#define S_RESTORE_EVENTS 35
#define S_OSCILLATIONS 36
#define S_CANNOT 37
#define S_PEAK_USED 38
#define S_PEAK_STEPS 39
#define S_PREDICT 40  // 3 語(符号つき)
#define S_GRANT_BASE 43
#define S_GRANTED 44
#define S_CANDIDATES 45
#define S_COARSENED 46
#define S_REFINED 47
#define S_CHANGE 48
#define S_TRACE 64  // ティックごとに 2 語(使用・段数 | 変更 << 8)
#define STATE_WORDS (S_TRACE + 2 * 1800)

#define SCAN_RANK SLOT_COUNT
#define SCAN_GROUP_SUM (2 * SLOT_COUNT)
#define SCAN_GROUP_OFFSET (2 * SLOT_COUNT + SCAN_GROUPS_MAX)

// --- 制御の定数(T-1488 と同じ)---
#define HOLD_TICKS 120
#define HOLD_MAX 1920
#define CALM_TICKS 600
#define OSCILLATION_WINDOW 300

// ------------------------------------------------------------------------------------------------
// --- 部品 ---
// ------------------------------------------------------------------------------------------------

uint LoadState(uint word) {
    return state.Load(word * 4);
}

void StoreState(uint word, uint value) {
    state.Store(word * 4, value);
}

// 64bit の足し算を 32bit の 2 語に(下の桁上がりを手で回す。順によらず厳密)
void AddWide(uint word, uint64_t value) {
    const uint low = (uint)value;
    const uint high = (uint)(value >> 32);
    uint before;
    state.InterlockedAdd(word * 4, low, before);
    const uint carry = before + low < before ? 1u : 0u;
    if (high + carry != 0)
        state.InterlockedAdd(word * 4 + 4, high + carry);
}

uint SlotOffset(uint level) {
    return level == 0 ? 0u : (level == 1 ? 73728u : (level == 2 ? 82944u : 84096u));
}

uint LevelOf(uint slot) {
    return slot >= 84096u ? 3u : (slot >= 82944u ? 2u : (slot >= 73728u ? 1u : 0u));
}

uint Weight(uint level) {
    return 1u << (3 * level);
}

int3 SizeOf(uint level) {
    return int3((int)96 >> level, (int)8 >> level, (int)96 >> level);
}

int3 CoordOf(uint level, uint local) {
    const int3 size = SizeOf(level);
    const int i = (int)local;
    return int3(i % size.x, (i / size.x) % size.y, i / (size.x * size.y));
}

uint SlotOf(uint level, int3 coord) {
    const int3 size = SizeOf(level);
    return SlotOffset(level) + (uint)((coord.z * size.y + coord.y) * size.x + coord.x);
}

uint ChildSlot(uint level, int3 coord, uint octant) {
    return SlotOf(level - 1, coord * 2 + int3(octant & 1, (octant >> 1) & 1, octant >> 2));
}

// 体からブロックまでのチェビシェフの距離(レベル 0 のページの数)
int AxisGap(int body, int lo, int hi) {
    return body < lo ? lo - body : (body >= hi ? body - hi + 1 : 0);
}

int Distance(uint level, int3 coord) {
    const int3 lo = coord << level;
    const int3 hi = (coord + 1) << level;
    return max(AxisGap(48, lo.x, hi.x), max(AxisGap(1, lo.y, hi.y), AxisGap(48, lo.z, hi.z)));
}

int Radius(uint boundary) {
    return (int)LoadState(S_RADIUS + boundary);
}

bool Wants(uint level, int3 coord) {
    return level > 0 && Distance(level, coord) < Radius(level - 1);
}

uint SlotState(uint slot) {
    return slots.Load(slot * 16);
}

uint SlotPage(uint slot) {
    return slots.Load(slot * 16 + 4);
}

uint SlotUniform(uint slot) {
    return slots.Load(slot * 16 + 8);
}

void StoreSlot(uint slot, uint slotState, uint page, uint uniformValue) {
    slots.Store3(slot * 16, uint3(slotState, page, uniformValue));
}

uint3 CellOf(uint cell) {
    return uint3(cell & 7, (cell >> 3) & 7, cell >> 6);
}

uint Octant(uint3 c) {
    return (c.x >> 2) | ((c.y >> 2) << 1) | ((c.z >> 2) << 2);
}

// --- 雲(tests/cell_coarsen_order.h の CloudTarget・CloudTouches と同じ式)---
int3 CloudCenter(uint4 cloud) {
    return int3((int)(cloud.x & 0xFFFFu), (int)cloud.y, (int)(cloud.x >> 16));
}

uint CloudTarget(uint4 cloud, int3 p) {
    const int3 d = p - CloudCenter(cloud);
    const uint d2 = (uint)(d.x * d.x + d.y * d.y + d.z * d.z);
    const uint r2 = cloud.z * cloud.z;
    if (d2 >= r2)
        return 0;

    return cloud.w * (r2 - d2) / r2;
}

bool CloudTouches(uint4 cloud, uint level, int3 coord) {
    const int3 c = CloudCenter(cloud);
    const int3 lo = coord << (level + 4);
    const int3 hi = (coord + 1) << (level + 4);
    const int3 d = c - clamp(c, lo, hi);
    return (uint)(d.x * d.x + d.y * d.y + d.z * d.z) < cloud.z * cloud.z;
}

// 雲を全部まとめた目標から、このセルに足す量
uint CloudAdd(uint level, int3 coord, uint cell, uint now) {
    const uint3 c = CellOf(cell);
    const int3 p = (coord * 8 + (int3)c) * ((int)2 << level) + ((int)1 << level);
    uint target = 0;
    for (uint k = 0; k < cloudCount; ++k)
        target = max(target, CloudTarget(clouds[cloudFirst + k], p));
    return target > now ? target - now : 0;
}

// --- ページのプール ---
uint Rank(uint element) {
    return scan.Load((SCAN_RANK + element) * 4) + scan.Load((SCAN_GROUP_OFFSET + element / SCAN_GROUP) * 4);
}

// 順位 rank の要求が配られたページ(配られなければ NO_PAGE)
uint GrantedPage(uint rank) {
    if (rank >= LoadState(S_GRANTED))
        return NO_PAGE;

    return freeQueue.Load(((LoadState(S_GRANT_BASE) + rank) % capacity) * 4);
}

void ReleasePage(uint page) {
    uint index;
    state.InterlockedAdd(S_TAIL * 4, 1, index);
    freeQueue.Store((index % capacity) * 4, page);
    owners.Store(page * 4, NO_PAGE);
}

void AppendCandidate(uint slot) {
    uint index;
    state.InterlockedAdd(S_CANDIDATES * 4, 1, index);
    candidates.Store(index * 4, slot);
}

// 拡散の 1 面の流れ(差 ÷ 8 を近い方へ。反対向きで符号だけ変わる)
int Flow(int gap) {
    return gap >= 0 ? (gap + 4) / 8 : -((4 - gap) / 8);
}

groupshared uint gsCells[PAGE_CELLS];
groupshared uint gsLow;
groupshared uint gsHigh;
groupshared uint gsSum;
groupshared uint gsRemainder;
groupshared uint gsOctantLow[8];
groupshared uint gsOctantHigh[8];
groupshared uint gsOctantSum[8];
groupshared uint gsChildPage[8];
groupshared uint gsChildUniform[8];
groupshared uint gsScan[64];

void ResetGroupStats(uint index) {
    if (index == 0) {
        gsLow = 0xFFFFFFFFu;
        gsHigh = 0;
        gsSum = 0;
        gsRemainder = 0;
    }
    if (index < 8) {
        gsOctantLow[index] = 0xFFFFFFFFu;
        gsOctantHigh[index] = 0;
        gsOctantSum[index] = 0;
    }
}

void AddGroupStats(uint index, uint value) {
    uint ignored;
    InterlockedMin(gsLow, value, ignored);
    InterlockedMax(gsHigh, value, ignored);
    InterlockedAdd(gsSum, value, ignored);
    const uint octant = Octant(CellOf(index));
    InterlockedMin(gsOctantLow[octant], value, ignored);
    InterlockedMax(gsOctantHigh[octant], value, ignored);
    InterlockedAdd(gsOctantSum[octant], value, ignored);
}

uint OctantsOver() {
    uint over = 0;
    for (uint o = 0; o < 8; ++o)
        over += gsOctantHigh[o] - gsOctantLow[o] > FOLD_EPS ? 1u : 0u;
    return over;
}

// ------------------------------------------------------------------------------------------------
// --- 初め ---
// ------------------------------------------------------------------------------------------------

uint InitialState(uint word) {
    if (word == S_TAIL)
        return capacity;
    if (word == S_RADIUS)
        return 4;
    if (word == S_RADIUS + 1)
        return 16;
    if (word == S_RADIUS + 2)
        return 40;
    if (word == S_LAST_SHORT || word == S_LAST_RESTORE)
        return 0xFFFFFFFFu;  // −1
    if (word == S_LAST_CHANGE || word == S_LAST_COARSEN)
        return (uint)(-1000000);
    if (word == S_HOLD)
        return HOLD_TICKS;
    return 0;
}

[numthreads(64, 1, 1)] void CcInit(uint3 thread : SV_DispatchThreadID) {
    const uint i = thread.x;
    if (i < SLOT_COUNT)
        slots.Store4(i * 16, uint4(i >= 84096u ? STATE_LEAF : STATE_OUTSIDE, NO_PAGE, 0, 0));
    if (i < capacity) {
        freeQueue.Store(i * 4, i);
        owners.Store(i * 4, NO_PAGE);
    }
    if (i < STATE_WORDS)
        StoreState(i, InitialState(i));
}

    // ------------------------------------------------------------------------------------------------
    // --- スキャン(要求の数の前置和)と配る ---
    // ------------------------------------------------------------------------------------------------

    // 1 グループ = 1024 要素(256 スレッド × 4)。グループの中の順位とグループの和
    [numthreads(256, 1, 1)] void CcScanLocal(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint base = group.x * SCAN_GROUP + index * 4;
    uint values[4];
    uint sum = 0;
    [unroll] for (uint k = 0; k < 4; ++k) {
        values[k] = base + k < elementCount ? scan.Load((base + k) * 4) : 0;
        sum += values[k];
    }

    const uint lanes = WaveGetLaneCount();
    const uint wave = index / lanes;
    const uint prefix = WavePrefixSum(sum);
    if (WaveGetLaneIndex() == lanes - 1)
        gsScan[wave] = prefix + sum;
    GroupMemoryBarrierWithGroupSync();

    if (index == 0) {
        uint running = 0;
        for (uint w = 0; w < (256 + lanes - 1) / lanes; ++w) {
            const uint total = gsScan[w];
            gsScan[w] = running;
            running += total;
        }
        scan.Store((SCAN_GROUP_SUM + group.x) * 4, running);
    }
    GroupMemoryBarrierWithGroupSync();

    uint rank = gsScan[wave] + prefix;
    [unroll] for (uint j = 0; j < 4; ++j) {
        if (base + j < elementCount)
            scan.Store((SCAN_RANK + base + j) * 4, rank);
        rank += values[j];
    }
}

// グループの始まり・要求の合計 → パスの初めの空きの数まで配る。取れなかった数を数え、一覧の数を間接の引数へ
[numthreads(1, 1, 1)] void CcGrant() {
    const uint groups = (elementCount + SCAN_GROUP - 1) / SCAN_GROUP;
    uint requests = 0;
    for (uint g = 0; g < groups; ++g) {
        scan.Store((SCAN_GROUP_OFFSET + g) * 4, requests);
        requests += scan.Load((SCAN_GROUP_SUM + g) * 4);
    }

    const uint head = LoadState(S_HEAD);
    const uint available = LoadState(S_TAIL) - head;
    const uint granted = min(requests, available);
    StoreState(S_GRANT_BASE, head);
    StoreState(S_GRANTED, granted);
    StoreState(S_HEAD, head + granted);
    StoreState(S_SHORT_TICK, LoadState(S_SHORT_TICK) + requests - granted);
    StoreState(S_SHORT_TOTAL, LoadState(S_SHORT_TOTAL) + requests - granted);

    dispatchArgs.Store3(0, uint3(LoadState(S_CANDIDATES), 1, 1));
    StoreState(S_CANDIDATES, 0);
}

    [numthreads(1, 1, 1)] void CcArgs() {
    dispatchArgs.Store3(0, uint3(LoadState(S_CANDIDATES), 1, 1));
}

// ------------------------------------------------------------------------------------------------
// --- 出来事(煙の雲)---
// ------------------------------------------------------------------------------------------------

[numthreads(64, 1, 1)] void CcEventMark(uint3 thread : SV_DispatchThreadID) {
    const uint slot = thread.x;
    if (slot >= SLOT_COUNT)
        return;

    scan.Store(slot * 4, 0);
    if (SlotState(slot) != STATE_LEAF)
        return;

    const uint level = LevelOf(slot);
    const int3 coord = CoordOf(level, slot - SlotOffset(level));
    for (uint k = 0; k < cloudCount; ++k) {
        if (CloudTouches(clouds[cloudFirst + k], level, coord)) {
            AppendCandidate(slot);
            return;
        }
    }
}

    // 足す量の和を数え、一様のブロックならページを要求する
    [numthreads(PAGE_CELLS, 1, 1)] void CcEventMeasure(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint slot = candidates.Load(group.x * 4);
    const uint level = LevelOf(slot);
    const int3 coord = CoordOf(level, slot - SlotOffset(level));
    const uint page = SlotPage(slot);
    ResetGroupStats(index);
    GroupMemoryBarrierWithGroupSync();

    const uint now = page == NO_PAGE ? SlotUniform(slot) : pool.Load((page * PAGE_CELLS + index) * 4);
    uint ignored;
    InterlockedAdd(gsSum, CloudAdd(level, coord, index, now), ignored);
    GroupMemoryBarrierWithGroupSync();

    if (index != 0)
        return;

    const uint total = gsSum;
    slots.Store(slot * 16 + 12, total);
    if (total == 0)
        return;

    AddWide(S_INJECTED, (uint64_t)total * Weight(level));
    if (page == NO_PAGE)
        scan.Store(slot * 4, 1);
}

[numthreads(PAGE_CELLS, 1, 1)] void CcEventApply(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint slot = candidates.Load(group.x * 4);
    const uint level = LevelOf(slot);
    const int3 coord = CoordOf(level, slot - SlotOffset(level));
    const uint page = SlotPage(slot);
    const uint uniformValue = SlotUniform(slot);
    const uint total = slots.Load(slot * 16 + 12);
    GroupMemoryBarrierWithGroupSync();  // スロットを全員が読んでから 0 番が書く
    if (total == 0)
        return;

    if (page != NO_PAGE) {
        const uint address = (page * PAGE_CELLS + index) * 4;
        const uint now = pool.Load(address);
        pool.Store(address, now + CloudAdd(level, coord, index, now));
        return;
    }

    const uint granted = GrantedPage(Rank(slot));
    if (granted != NO_PAGE) {
        pool.Store((granted * PAGE_CELLS + index) * 4, uniformValue + CloudAdd(level, coord, index, uniformValue));
        if (index == 0) {
            slots.Store(slot * 16 + 4, granted);
            owners.Store(granted * 4, slot);
        }
        return;
    }

    // 取れない: 一様のまま平均を足す(量は厳密・形は失う)
    if (index == 0) {
        slots.Store(slot * 16 + 8, uniformValue + total / PAGE_CELLS);
        AddWide(S_LEDGER, (uint64_t)(total % PAGE_CELLS) * Weight(level));
    }
}

    // ------------------------------------------------------------------------------------------------
    // --- ページ: 拡散 → 畳む / 戻した時に増えるページを数える ---
    // ------------------------------------------------------------------------------------------------

    [numthreads(PAGE_CELLS, 1, 1)] void CcPage(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint page = group.x;
    const uint slot = owners.Load(page * 4);
    if (slot == NO_PAGE)
        return;

    const uint address = (page * PAGE_CELLS + index) * 4;
    int value = (int)pool.Load(address);
    gsCells[index] = (uint)value;
    ResetGroupStats(index);
    GroupMemoryBarrierWithGroupSync();

    // 軸ごとに 2 面を同時に(1 軸なら出る量 ≤ 値 で負にならない)
    const uint3 c = CellOf(index);
    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const uint stride = axis == 0 ? 1u : (axis == 1 ? 8u : 64u);
        const uint along = axis == 0 ? c.x : (axis == 1 ? c.y : c.z);
        int change = 0;
        if (along > 0)
            change -= Flow(value - (int)gsCells[index - stride]);
        if (along < 7)
            change -= Flow(value - (int)gsCells[index + stride]);
        GroupMemoryBarrierWithGroupSync();
        value += change;
        gsCells[index] = (uint)value;
        GroupMemoryBarrierWithGroupSync();
    }
    pool.Store(address, (uint)value);
    AddGroupStats(index, (uint)value);
    GroupMemoryBarrierWithGroupSync();

    if (index != 0)
        return;

    const uint level = LevelOf(slot);
    if (gsHigh - gsLow <= FOLD_EPS) {
        slots.Store2(slot * 16 + 4, uint2(NO_PAGE, gsSum / PAGE_CELLS));
        AddWide(S_LEDGER, (uint64_t)(gsSum % PAGE_CELLS) * Weight(level));
        ReleasePage(page);
        return;
    }
    if (level == 0)
        return;

    const uint boundary = level - 1;
    if (Distance(level, CoordOf(level, slot - SlotOffset(level))) < Radius(boundary) + ((int)2 << boundary))
        state.InterlockedAdd((S_PREDICT + boundary) * 4, OctantsOver() - 1);
}

// ------------------------------------------------------------------------------------------------
// --- ⑤ の制御(1 スレッド。tests/cell_coarsen_order.h の Control と同じ)---
// ------------------------------------------------------------------------------------------------

int CoarsenableBoundary() {
    for (int b = 2; b >= 0; --b) {
        const int inner = b == 0 ? 0 : Radius((uint)(b - 1));
        if (Radius((uint)b) - ((int)2 << b) >= inner + ((int)2 << b))
            return b;
    }
    return -1;
}

[numthreads(1, 1, 1)] void CcControl() {
    const int now = (int)tick;
    const bool shortage = LoadState(S_SHORT_TICK) > 0;
    StoreState(S_SHORT_TICK, 0);

    int steps = (int)LoadState(S_STEPS);
    int hold = (int)LoadState(S_HOLD);
    int lastCoarsen = (int)LoadState(S_LAST_COARSEN);
    uint change = 0;
    if (shortage) {
        StoreState(S_SHORT_TICKS, LoadState(S_SHORT_TICKS) + 1);
        StoreState(S_LAST_SHORT, (uint)now);
        const int b = CoarsenableBoundary();
        if (b < 0 || steps >= MAX_STEPS) {
            StoreState(S_CANNOT, LoadState(S_CANNOT) + 1);
        } else {
            StoreState((uint)(S_RADIUS + b), (uint)(Radius((uint)b) - ((int)2 << b)));
            StoreState((uint)(S_STACK + steps), (uint)b);
            ++steps;
            StoreState(S_COARSEN_EVENTS, LoadState(S_COARSEN_EVENTS) + 1);
            const int lastRestore = (int)LoadState(S_LAST_RESTORE);
            if (lastRestore >= 0 && now - lastRestore <= OSCILLATION_WINDOW) {
                StoreState(S_OSCILLATIONS, LoadState(S_OSCILLATIONS) + 1);
                hold = min(hold * 2, HOLD_MAX);
            }
            lastCoarsen = now;
            StoreState(S_LAST_CHANGE, (uint)now);
            change = 1;
        }
    } else if (steps > 0 && now - (int)LoadState(S_LAST_CHANGE) >= hold) {
        const int b = (int)LoadState((uint)(S_STACK + steps - 1));
        const int used = (int)capacity - (int)(LoadState(S_TAIL) - LoadState(S_HEAD));
        const int predicted = used + (int)LoadState((uint)(S_PREDICT + b));
        if (predicted * 20 <= (int)capacity * 17) {
            StoreState((uint)(S_RADIUS + b), (uint)(Radius((uint)b) + ((int)2 << b)));
            --steps;
            StoreState(S_RESTORE_EVENTS, LoadState(S_RESTORE_EVENTS) + 1);
            StoreState(S_LAST_RESTORE, (uint)now);
            StoreState(S_LAST_CHANGE, (uint)now);
            change = 2;
        }
    }

    if (now - lastCoarsen >= CALM_TICKS)
        hold = HOLD_TICKS;
    StoreState(S_STEPS, (uint)steps);
    StoreState(S_HOLD, (uint)hold);
    StoreState(S_LAST_COARSEN, (uint)lastCoarsen);
    StoreState(S_CHANGE, change);
}

    // ------------------------------------------------------------------------------------------------
    // --- 粗くする(レベル passLevel の内側のブロック → 葉)---
    // ------------------------------------------------------------------------------------------------

    [numthreads(64, 1, 1)] void CcCoarsenMark(uint3 thread : SV_DispatchThreadID) {
    const uint local = thread.x;
    if (local >= elementCount)
        return;

    scan.Store(local * 4, 0);
    const uint slot = elementBase + local;
    const int3 coord = CoordOf(passLevel, local);
    if (SlotState(slot) != STATE_INTERIOR || Wants(passLevel, coord))
        return;

    AppendCandidate(slot);
    uint low = 0xFFFFFFFFu;
    uint high = 0;
    for (uint o = 0; o < 8; ++o) {
        const uint child = ChildSlot(passLevel, coord, o);
        if (SlotPage(child) != NO_PAGE)
            return;  // 子のページを親に使う(要求しない)

        low = min(low, SlotUniform(child));
        high = max(high, SlotUniform(child));
    }
    if (high - low > FOLD_EPS)
        scan.Store(local * 4, 1);
}

[numthreads(PAGE_CELLS, 1, 1)] void CcCoarsenApply(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint level = passLevel;
    const uint slot = candidates.Load(group.x * 4);
    const uint local = slot - elementBase;
    const int3 coord = CoordOf(level, local);
    if (index < 8) {
        const uint child = ChildSlot(level, coord, index);
        gsChildPage[index] = SlotPage(child);
        gsChildUniform[index] = SlotUniform(child);
    }
    ResetGroupStats(index);
    GroupMemoryBarrierWithGroupSync();

    // 親のセル = 子の 2³ の和 ÷ 8(余りは帳簿)
    const uint3 c = CellOf(index);
    const uint octant = Octant(c);
    const uint childPage = gsChildPage[octant];
    uint sum = 0;
    for (uint k = 0; k < 8; ++k) {
        const uint3 cc = (c & 3) * 2 + uint3(k & 1, (k >> 1) & 1, k >> 2);
        const uint cell = (cc.z * 8 + cc.y) * 8 + cc.x;
        sum += childPage == NO_PAGE ? gsChildUniform[octant] : pool.Load((childPage * PAGE_CELLS + cell) * 4);
    }
    const uint value = sum / 8;
    uint ignored;
    InterlockedAdd(gsRemainder, sum % 8, ignored);
    AddGroupStats(index, value);
    GroupMemoryBarrierWithGroupSync();  // 子のページを全員が読み終えてから書く

    uint reuse = NO_PAGE;
    for (uint o = 0; o < 8; ++o) {
        if (reuse == NO_PAGE)
            reuse = gsChildPage[o];
    }
    uint page = NO_PAGE;
    if (gsHigh - gsLow > FOLD_EPS)
        page = reuse != NO_PAGE ? reuse : GrantedPage(Rank(local));
    if (page != NO_PAGE)
        pool.Store((page * PAGE_CELLS + index) * 4, value);

    if (index != 0)
        return;

    AddWide(S_LEDGER, (uint64_t)gsRemainder * Weight(level - 1));
    for (uint j = 0; j < 8; ++j) {
        if (gsChildPage[j] != NO_PAGE && gsChildPage[j] != page)
            ReleasePage(gsChildPage[j]);
        StoreSlot(ChildSlot(level, coord, j), STATE_OUTSIDE, NO_PAGE, 0);
    }
    if (page != NO_PAGE) {
        StoreSlot(slot, STATE_LEAF, page, 0);
        owners.Store(page * 4, slot);
    } else {
        StoreSlot(slot, STATE_LEAF, NO_PAGE, gsSum / PAGE_CELLS);
        AddWide(S_LEDGER, (uint64_t)(gsSum % PAGE_CELLS) * Weight(level));
    }
    state.InterlockedAdd(S_COARSENED * 4, 1);
}

    // ------------------------------------------------------------------------------------------------
    // --- 細かくする(レベル passLevel の葉 → 子 8 つ)---
    // ------------------------------------------------------------------------------------------------

    [numthreads(64, 1, 1)] void CcRefineMark(uint3 thread : SV_DispatchThreadID) {
    const uint local = thread.x;
    if (local >= elementCount)
        return;

    scan.Store(local * 4, 0);
    const uint slot = elementBase + local;
    const int3 coord = CoordOf(passLevel, local);
    if (SlotState(slot) != STATE_LEAF || !Wants(passLevel, coord))
        return;

    AppendCandidate(slot);
    const uint page = SlotPage(slot);
    if (page == NO_PAGE)
        return;

    // ばらつく八分の一の数 − 1(最初の子は親のページを使う)
    uint over = 0;
    for (uint o = 0; o < 8; ++o) {
        uint low = 0xFFFFFFFFu;
        uint high = 0;
        for (uint i = 0; i < 64; ++i) {
            const uint3 p = uint3((o & 1) * 4 + (i & 3), ((o >> 1) & 1) * 4 + ((i >> 2) & 3), (o >> 2) * 4 + (i >> 4));
            const uint value = pool.Load((page * PAGE_CELLS + (p.z * 8 + p.y) * 8 + p.x) * 4);
            low = min(low, value);
            high = max(high, value);
        }
        over += high - low > FOLD_EPS ? 1u : 0u;
    }
    if (over > 1)
        scan.Store(local * 4, over - 1);
}

[numthreads(PAGE_CELLS, 1, 1)] void CcRefineApply(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint level = passLevel;
    const uint slot = candidates.Load(group.x * 4);
    const uint local = slot - elementBase;
    const int3 coord = CoordOf(level, local);
    const uint parentPage = SlotPage(slot);
    const uint parentUniform = SlotUniform(slot);
    ResetGroupStats(index);
    if (parentPage != NO_PAGE)
        gsCells[index] = pool.Load((parentPage * PAGE_CELLS + index) * 4);
    GroupMemoryBarrierWithGroupSync();

    if (parentPage != NO_PAGE)
        AddGroupStats(index, gsCells[index]);
    GroupMemoryBarrierWithGroupSync();  // 親のページを全員が読み終えてから書く

    // 子ごとのページ: ばらつく八分の一の順に 親のページ → 配られたページ(取れなければ一様)
    uint pages[8];
    uint used = 0;
    const uint baseRank = parentPage != NO_PAGE ? Rank(local) : 0;
    for (uint o = 0; o < 8; ++o) {
        pages[o] = NO_PAGE;
        if (parentPage == NO_PAGE || gsOctantHigh[o] - gsOctantLow[o] <= FOLD_EPS)
            continue;

        pages[o] = used == 0 ? parentPage : GrantedPage(baseRank + used - 1);
        ++used;
    }

    const uint3 c = CellOf(index);
    for (uint j = 0; j < 8; ++j) {
        if (pages[j] == NO_PAGE)
            continue;

        const uint3 p = uint3(j & 1, (j >> 1) & 1, j >> 2) * 4 + c / 2;
        pool.Store((pages[j] * PAGE_CELLS + index) * 4, gsCells[(p.z * 8 + p.y) * 8 + p.x]);
    }

    if (index != 0)
        return;

    for (uint k = 0; k < 8; ++k) {
        const uint child = ChildSlot(level, coord, k);
        if (pages[k] != NO_PAGE) {
            StoreSlot(child, STATE_LEAF, pages[k], 0);
            owners.Store(pages[k] * 4, child);
        } else if (parentPage == NO_PAGE) {
            StoreSlot(child, STATE_LEAF, NO_PAGE, parentUniform);
        } else {
            StoreSlot(child, STATE_LEAF, NO_PAGE, gsOctantSum[k] / 64);
            AddWide(S_LEDGER, (uint64_t)(8 * (gsOctantSum[k] % 64)) * Weight(level - 1));
        }
    }
    if (parentPage != NO_PAGE && used == 0)
        ReleasePage(parentPage);
    StoreSlot(slot, STATE_INTERIOR, NO_PAGE, 0);
    state.InterlockedAdd(S_REFINED * 4, 1);
}

    // ------------------------------------------------------------------------------------------------
    // --- 終わり ---
    // ------------------------------------------------------------------------------------------------

    [numthreads(1, 1, 1)] void CcTickEnd() {
    const uint used = capacity - (LoadState(S_TAIL) - LoadState(S_HEAD));
    const uint steps = LoadState(S_STEPS);
    StoreState(S_PEAK_USED, max(LoadState(S_PEAK_USED), used));
    StoreState(S_PEAK_STEPS, max(LoadState(S_PEAK_STEPS), steps));
    StoreState(S_TRACE + 2 * tick, used);
    StoreState(S_TRACE + 2 * tick + 1, steps | (LoadState(S_CHANGE) << 8));
    for (uint b = 0; b < 3; ++b)
        StoreState(S_PREDICT + b, 0);
}
