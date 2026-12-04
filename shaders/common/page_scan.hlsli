// page_scan.hlsli — ページの要求の前置和(スキャン)と配る の共通の部品(T-1540・design-foundation-gaps C-1・ADR-0601)。
// 多くのページが同じパスで「取る / 返す」を出す時に、原子的な順に頼らずにページの番号の順の順位を決め、
// パスの初めの空きの数までを順位の順に配る。使い手: セルのページの器(shaders/sim/cell_page_store.hlsl)・C-6 の試作(shaders/bench/cell_coarsen.hlsl)。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。C++ 側は配る数と配る先の式だけ(CPU の参照が順に回した結果と同じになることを試験で確かめる)。
//
// 形(1 つの要求の列 = 要素 0 .. count − 1。要素の値 = 要求の数。器の段では 0 か 1):
//   1. グループの中の前置和: 1 グループ = PS_GROUP_THREADS スレッド × PS_THREAD_ITEMS 要素 = PS_GROUP_ITEMS 要素。
//      PsGroupExclusive がスレッドの和の排他的な前置和とグループの和を返す(ウェーブの前置和 + ウェーブごとの和を groupshared で)。
//   2. 配る(1 スレッド): グループの和を順に足してグループの始まりを置き、要求の合計 requests と配れる数 room から PsGranted。
//   3. 当てる: 要素の順位 = グループの始まり + グループの中の順位。順位 < 配った数 なら配る先を
//      スタック(PsStack*: 空きのスタックの上から → 無ければ高さから)かリング(PsRingPosition)で決める。
// 整数の和だけなので、ウェーブの幅やスレッドの走る順によらず結果は同じ(D-709 の同じ機械で同じ結果より強く、機械によらない)。
#ifndef BICAMERAL_PAGE_SCAN_HLSLI
#define BICAMERAL_PAGE_SCAN_HLSLI

#include "fixed.hlsli"

#ifdef __cplusplus
#define PS_NAMESPACE_BEGIN           \
    namespace bicameral::page_scan { \
        using namespace ::bicameral::fx;
#define PS_NAMESPACE_END }
#else
#define PS_NAMESPACE_BEGIN
#define PS_NAMESPACE_END
#endif

PS_NAMESPACE_BEGIN

FX_CONST uint32_t PS_GROUP_THREADS = 256;
FX_CONST uint32_t PS_THREAD_ITEMS = 4;
FX_CONST uint32_t PS_GROUP_ITEMS = PS_GROUP_THREADS * PS_THREAD_ITEMS;  // 1024
FX_CONST uint32_t PS_WAVES_MAX = 64;                                    // ウェーブの幅 4 まで

FX_FN uint32_t PsGroupCount(uint32_t items) {
    return (items + PS_GROUP_ITEMS - 1u) / PS_GROUP_ITEMS;
}

// 配る数 = 要求の合計と配れる数の小さい方(配れなかった数 = requests − 配る数 を呼ぶ側が数える。D-468)
FX_FN uint32_t PsGranted(uint32_t requests, uint32_t room) {
    return requests < room ? requests : room;
}

// --- スタック(空きのスタック + 使った高さ)から配る ---
// 順位 rank(< 配る数)が空きのスタックから取るか。取るなら位置 PsStackFreePosition、取らないなら新しいページ PsStackNewPage
FX_FN bool PsStackFromFree(uint32_t rank, uint32_t freeCount) {
    return rank < freeCount;
}

FX_FN uint32_t PsStackFreePosition(uint32_t rank, uint32_t freeCount) {
    return freeCount - 1u - rank;
}

FX_FN uint32_t PsStackNewPage(uint32_t rank, uint32_t freeCount, uint32_t top) {
    return top + (rank - freeCount);
}

// 配った後の空きの数と使った高さ
FX_FN uint32_t PsStackFreeAfter(uint32_t granted, uint32_t freeCount) {
    return granted < freeCount ? freeCount - granted : 0u;
}

FX_FN uint32_t PsStackTopAfter(uint32_t granted, uint32_t freeCount, uint32_t top) {
    return granted > freeCount ? top + (granted - freeCount) : top;
}

// 返す順位 rank が積まれるスタックの位置(返す前の空きの数 freeCount の上に順位の順に積む)
FX_FN uint32_t PsStackPushPosition(uint32_t rank, uint32_t freeCount) {
    return freeCount + rank;
}

// --- リング(空きのページのキュー。頭 base から配る。C-6)---
FX_FN uint32_t PsRingPosition(uint32_t base, uint32_t rank, uint32_t capacity) {
    return (base + rank) % capacity;
}

PS_NAMESPACE_END

#ifndef __cplusplus
// --- グループの中の前置和(GPU だけ)---
groupshared uint32_t gsPageScanWaves[PS_WAVES_MAX];
groupshared uint32_t gsPageScanTotal;

// グループの全部のスレッドが呼ぶ(中で 2 回同期する)。value = このスレッドの要求の数(PS_THREAD_ITEMS 要素の和)。
// 返り値 = グループの中でこのスレッドより前のスレッドの和(排他的な前置和)。groupTotal = グループの和
uint32_t PsGroupExclusive(uint32_t index, uint32_t value, out uint32_t groupTotal) {
    const uint32_t lanes = WaveGetLaneCount();
    const uint32_t wave = index / lanes;
    const uint32_t prefix = WavePrefixSum(value);
    if (WaveGetLaneIndex() == lanes - 1u)
        gsPageScanWaves[wave] = prefix + value;
    GroupMemoryBarrierWithGroupSync();

    if (index == 0u) {
        uint32_t running = 0u;
        for (uint32_t w = 0u; w < (PS_GROUP_THREADS + lanes - 1u) / lanes; ++w) {
            const uint32_t total = gsPageScanWaves[w];
            gsPageScanWaves[w] = running;
            running += total;
        }
        gsPageScanTotal = running;
    }
    GroupMemoryBarrierWithGroupSync();

    groupTotal = gsPageScanTotal;
    return gsPageScanWaves[wave] + prefix;
}
#endif

#endif  // BICAMERAL_PAGE_SCAN_HLSLI
