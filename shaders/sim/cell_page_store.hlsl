// cell_page_store.hlsl — セルのページの器の段(T-1539・ADR-0593。並びは common/cell_page_store.hlsli・CPU の参照は sim/cell_page_store.cpp)。
// 1 つの段の要求(セルのページごとの語)を当てる = 返す → 見出しと密な並びを 0 に / 使い始める → 取る。CPU の参照は 1 スレッドでページの番号の順に回す。
// GPU は前置和の共通の部品(common/page_scan.hlsli。T-1540・ADR-0601)で順位を決めて並べて回す(像は CPU とビット単位で同じ)。
// 段を並べる順(group.y / thread.y = フィールド。間に UAV のバリア。呼ぶ側の例は tests/gpu_cell_page_store_test.cpp の RecordStep):
//   CpsReleaseScan (PsGroupCount(poolPages), N) → CpsReleaseGrant (1, N) → CpsReleaseApply (⌈poolPages / 64⌉, N) + CpsSide (⌈poolPages / 64⌉, 1)
//   → CpsTakeScan (PsGroupCount(poolPages), N) → CpsTakeGrant (1, N) → CpsTakeApply (⌈poolPages / 64⌉, N) + CpsTakeClear (CPS_CLEAR_GROUPS, N)
//   「+」の 2 つは別の所を書くのでバリアなしで続けてよい。N = CPS_FIELD_COUNT。
// CpsPushFlowQuiet(poolPages, 1): 押す物質の流れ(D-741・T-1561)が止まったページに返す要求を足す。器の段の前に 1 回(要求の語に OR するだけ)。
// CpsFill: 試験の書く段。使っていてスリープしていないページの密な並びと、持っているフィールドのページに、決まった値を書く
//          (スリープしたページは書かない = 器はスリープしたページの中身を持ち続ける、を確かめる)。
// 浮動小数点は使わない(シミュのコード)。
#include "common/cell_page_store.hlsli"

cbuffer CpsConstants : register(b0) {
    uint32_t poolPages;
    uint32_t fillSeed;  // CpsFill の値の種(ティックごとに変える)
};

RWStructuredBuffer<uint32_t> side : register(u0);      // 見出し + 密な並び(CP_SIDE_WORDS × poolPages)
RWStructuredBuffer<uint32_t> bundle : register(u1);    // 疎なフィールドの置き場の束
RWStructuredBuffer<uint32_t> requests : register(u2);  // 要求の語 × poolPages(CPS_REQUEST_*)
RWStructuredBuffer<uint32_t> scan : register(u3);      // 前置和の作業(CpsScanWords(poolPages)。段の中だけ)

#define CPS_APPLY_THREADS 64

// --- 置き場の頭 ---
uint32_t StoreStart(uint32_t field) {
    return bundle[CpsBundleStartAddress(field)];
}

uint32_t StoreHeader(uint32_t start, uint32_t word) {
    return bundle[start + word];
}

void ClearSide(uint32_t cellPage, uint32_t flags) {
    for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
        side[CpSideWord(cellPage, word)] = 0u;

    side[CpSideWord(cellPage, CP_H_FLAGS)] = flags;
}

// ------------------------------------------------------------------------------------------------
// --- 1 つの段を並べて回す(T-1540。順と場面は上の表。どの段もセルのページの番号の順の順位で決まる = 1 スレッドで順に回した像と同じ)---
// ------------------------------------------------------------------------------------------------

bool ReleaseWanted(uint32_t start, uint32_t field, uint32_t cellPage) {
    const uint32_t request = requests[cellPage];
    const bool release = ((request >> (CPS_REQUEST_RELEASE_SHIFT + field)) & 1u) != 0u ||
                         (request & CPS_REQUEST_FREE_PAGE) != 0u;
    return release && bundle[start + CpsPageOfAddress(cellPage)] != CPS_NO_PAGE;
}

// ページを返す要求と一緒なら取らない。返す段の後の pageOf を読む(同じ段で返したフィールドは取り直せる)
bool TakeWanted(uint32_t start, uint32_t field, uint32_t cellPage) {
    const uint32_t request = requests[cellPage];
    const bool take = ((request >> (CPS_REQUEST_TAKE_SHIFT + field)) & 1u) != 0u &&
                      (request & CPS_REQUEST_FREE_PAGE) == 0u;
    return take && bundle[start + CpsPageOfAddress(cellPage)] == CPS_NO_PAGE;
}

uint32_t WantedCount(bool take, uint32_t start, uint32_t field, uint32_t cellPage) {
    if (cellPage >= poolPages)
        return 0u;
    if (take)
        return TakeWanted(start, field, cellPage) ? 1u : 0u;

    return ReleaseWanted(start, field, cellPage) ? 1u : 0u;
}

// グループの中の順位とグループの和(1 グループ = PS_GROUP_ITEMS ページ・group.y = フィールド)
void ScanWanted(uint32_t group, uint32_t field, uint32_t index, bool take) {
    const uint32_t start = StoreStart(field);
    const uint32_t first = group * PS_GROUP_ITEMS + index * PS_THREAD_ITEMS;
    uint32_t counts[PS_THREAD_ITEMS];
    uint32_t sum = 0u;
    FX_UNROLL for (uint32_t k = 0u; k < PS_THREAD_ITEMS; ++k) {
        counts[k] = WantedCount(take, start, field, first + k);
        sum += counts[k];
    }

    uint32_t groupTotal = 0u;
    uint32_t rank = PsGroupExclusive(index, sum, groupTotal);
    if (index == 0u)
        scan[CpsScanGroupSumAddress(poolPages, field, group)] = groupTotal;

    FX_UNROLL for (uint32_t j = 0u; j < PS_THREAD_ITEMS; ++j) {
        if (first + j < poolPages)
            scan[CpsScanRankAddress(poolPages, field, first + j)] = rank;
        rank += counts[j];
    }
}

// グループの和を順に足してグループの始まりを置く(1 スレッド)。返り値 = 要求の合計
uint32_t PlaceGroupStarts(uint32_t field) {
    uint32_t total = 0u;
    for (uint32_t group = 0u; group < PsGroupCount(poolPages); ++group) {
        scan[CpsScanGroupStartAddress(poolPages, field, group)] = total;
        total += scan[CpsScanGroupSumAddress(poolPages, field, group)];
    }

    scan[CpsScanHeadAddress(poolPages, field, CPS_SCAN_REQUESTS)] = total;
    return total;
}

// セルのページの順位(ページの番号の順に何番目の要求か)
uint32_t RankOf(uint32_t field, uint32_t cellPage) {
    return scan[CpsScanGroupStartAddress(poolPages, field, cellPage / PS_GROUP_ITEMS)] +
           scan[CpsScanRankAddress(poolPages, field, cellPage)];
}

uint32_t ScanHead(uint32_t field, uint32_t word) {
    return scan[CpsScanHeadAddress(poolPages, field, word)];
}

// --- 1. 返す ---
[numthreads(PS_GROUP_THREADS, 1, 1)] void CpsReleaseScan(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    ScanWanted(group.x, group.y, index, false);
}

    [numthreads(1, 1, 1)] void CpsReleaseGrant(uint3 group : SV_GroupID) {
    const uint32_t field = group.y;
    const uint32_t start = StoreStart(field);
    const uint32_t released = PlaceGroupStarts(field);
    const uint32_t freeCount = StoreHeader(start, CPS_H_FREE_COUNT);
    scan[CpsScanHeadAddress(poolPages, field, CPS_SCAN_FREE)] = freeCount;
    bundle[start + CPS_H_FREE_COUNT] = freeCount + released;
    bundle[start + CPS_H_RELEASED] = StoreHeader(start, CPS_H_RELEASED) + released;
}

// 返すフィールドのページを、返す前の空きの数の上に順位の順に積む
[numthreads(CPS_APPLY_THREADS, 1, 1)] void CpsReleaseApply(uint3 thread : SV_DispatchThreadID) {
    const uint32_t cellPage = thread.x;
    const uint32_t field = thread.y;
    const uint32_t start = StoreStart(field);
    if (cellPage >= poolPages || !ReleaseWanted(start, field, cellPage))
        return;

    const uint32_t position = PsStackPushPosition(RankOf(field, cellPage), ScanHead(field, CPS_SCAN_FREE));
    bundle[start + CpsFreeAddress(poolPages, position)] = bundle[start + CpsPageOfAddress(cellPage)];
    bundle[start + CpsPageOfAddress(cellPage)] = CPS_NO_PAGE;
}

    // --- 2. 見出しと密な並び(返す段・取る段と別のバッファなので、返す段の当てると同じ所で回してよい)---
    [numthreads(CPS_APPLY_THREADS, 1, 1)] void CpsSide(uint3 thread : SV_DispatchThreadID) {
    const uint32_t cellPage = thread.x;
    if (cellPage >= poolPages)
        return;

    const uint32_t request = requests[cellPage];
    if ((request & CPS_REQUEST_FREE_PAGE) != 0u)
        ClearSide(cellPage, 0u);
    else if ((request & CPS_REQUEST_USE_PAGE) != 0u)
        ClearSide(cellPage, CP_FLAG_IN_USE);
}

// --- 3. 取る ---
[numthreads(PS_GROUP_THREADS, 1, 1)] void CpsTakeScan(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    ScanWanted(group.x, group.y, index, true);
}

    // 配る数 = 要求の合計と取れる数(容量 − 使っている数)の小さい方。断った数を数える(D-468)
    [numthreads(1, 1, 1)] void CpsTakeGrant(uint3 group : SV_GroupID) {
    const uint32_t field = group.y;
    const uint32_t start = StoreStart(field);
    const uint32_t requested = PlaceGroupStarts(field);
    const uint32_t capacity = StoreHeader(start, CPS_H_CAPACITY);
    const uint32_t freeCount = StoreHeader(start, CPS_H_FREE_COUNT);
    const uint32_t top = StoreHeader(start, CPS_H_TOP);
    const uint32_t granted = PsGranted(requested, CpsTakeRoom(capacity, freeCount, top));

    scan[CpsScanHeadAddress(poolPages, field, CPS_SCAN_FREE)] = freeCount;
    scan[CpsScanHeadAddress(poolPages, field, CPS_SCAN_TOP)] = top;
    scan[CpsScanHeadAddress(poolPages, field, CPS_SCAN_GRANTED)] = granted;
    bundle[start + CPS_H_FREE_COUNT] = PsStackFreeAfter(granted, freeCount);
    bundle[start + CPS_H_TOP] = PsStackTopAfter(granted, freeCount, top);
    bundle[start + CPS_H_TAKEN] = StoreHeader(start, CPS_H_TAKEN) + granted;
    bundle[start + CPS_H_SHORTAGE] = StoreHeader(start, CPS_H_SHORTAGE) + (requested - granted);
}

// 順位 rank に配るフィールドのページ(空きのスタックの上から → 無ければ高さから)
uint32_t GrantedPage(uint32_t start, uint32_t field, uint32_t rank) {
    const uint32_t freeCount = ScanHead(field, CPS_SCAN_FREE);
    if (PsStackFromFree(rank, freeCount))
        return bundle[start + CpsFreeAddress(poolPages, PsStackFreePosition(rank, freeCount))];

    return PsStackNewPage(rank, freeCount, ScanHead(field, CPS_SCAN_TOP));
}

[numthreads(CPS_APPLY_THREADS, 1, 1)] void CpsTakeApply(uint3 thread : SV_DispatchThreadID) {
    const uint32_t cellPage = thread.x;
    const uint32_t field = thread.y;
    const uint32_t start = StoreStart(field);
    if (cellPage >= poolPages || !TakeWanted(start, field, cellPage))
        return;

    const uint32_t rank = RankOf(field, cellPage);
    if (rank >= ScanHead(field, CPS_SCAN_GRANTED))
        return;

    bundle[start + CpsPageOfAddress(cellPage)] = GrantedPage(start, field, rank);
}

    // 配ったページを全部 0 にする(CpsTakeApply と同じ所で回してよい: こちらは pageOf を読まず、どちらも空きのスタックを書かない)
    [numthreads(CPS_APPLY_THREADS, 1, 1)] void CpsTakeClear(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint32_t field = group.y;
    const uint32_t start = StoreStart(field);
    const uint32_t granted = ScanHead(field, CPS_SCAN_GRANTED);
    const uint32_t capacity = StoreHeader(start, CPS_H_CAPACITY);
    const uint32_t pageWords = StoreHeader(start, CPS_H_PAGE_WORDS);
    for (uint32_t rank = group.x; rank < granted; rank += CPS_CLEAR_GROUPS) {
        const uint32_t page = GrantedPage(start, field, rank);
        const uint32_t first = start + CpsDataAddress(poolPages, capacity, pageWords, page, 0u);
        for (uint32_t word = thread.x; word < pageWords; word += CPS_APPLY_THREADS)
            bundle[first + word] = 0u;
    }
}

// --- 試験の書く段(1 グループ = 1 セルのページ・64 スレッド)---
#define CPS_FILL_THREADS 64

[numthreads(CPS_FILL_THREADS, 1, 1)] void CpsFill(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint32_t cellPage = group.x;
    const uint32_t flags = side[CpSideWord(cellPage, CP_H_FLAGS)];
    if ((flags & CP_FLAG_IN_USE) == 0u || (flags & CP_FLAG_ASLEEP) != 0u)
        return;

    // 見出しの後ろ(F0・預かり・枠の対応)
    for (uint32_t word = CP_HEADER_WORDS + thread.x; word < CP_SIDE_WORDS; word += CPS_FILL_THREADS)
        side[CpSideWord(cellPage, word)] = CpsFillValue(fillSeed, cellPage, word, 0xFFu);

    for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
        const uint32_t start = StoreStart(field);
        const uint32_t page = bundle[start + CpsPageOfAddress(cellPage)];
        if (page == CPS_NO_PAGE)
            continue;

        const uint32_t capacity = StoreHeader(start, CPS_H_CAPACITY);
        const uint32_t pageWords = StoreHeader(start, CPS_H_PAGE_WORDS);
        const uint32_t first = start + CpsDataAddress(poolPages, capacity, pageWords, page, 0u);
        for (uint32_t word = thread.x; word < pageWords; word += CPS_FILL_THREADS)
            bundle[first + word] = CpsFillFieldValue(fillSeed, cellPage, word, field);
    }
}

// --- 押す物質の流れが止まったページに返す要求を足す(1 グループ = 1 セルのページ・64 スレッド。D-741・T-1561)---
// 速さのビット(CpsPushFlowSpeedBits)がページの全部のセルで 0 なら返す。スリープしたページは見ない(common/cell_page_store.hlsli の「押す物質の流れ」)
#define CPS_QUIET_THREADS 64

groupshared uint32_t cpsPushFlowMoving;

[numthreads(CPS_QUIET_THREADS, 1, 1)] void CpsPushFlowQuiet(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint32_t cellPage = group.x;
    const uint32_t start = StoreStart(CPS_FIELD_PUSH_FLOW);
    const uint32_t page = bundle[start + CpsPageOfAddress(cellPage)];
    const bool asleep = (side[CpSideWord(cellPage, CP_H_FLAGS)] & CP_FLAG_ASLEEP) != 0u;
    const bool active = page != CPS_NO_PAGE && !asleep;  // バリアはグループの全部のスレッドが通る(早く返さない)

    if (thread.x == 0u)
        cpsPushFlowMoving = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint32_t moving = 0u;
    if (active) {
        const uint32_t capacity = StoreHeader(start, CPS_H_CAPACITY);
        const uint32_t pageWords = CpsFieldPageWords(CPS_FIELD_PUSH_FLOW);
        const uint32_t first = start + CpsDataAddress(poolPages, capacity, pageWords, page, 0u);
        for (uint32_t cell = thread.x; cell < CP_PAGE_CELLS; cell += CPS_QUIET_THREADS) {
            const uint32_t word = first + CpsPushFlowWord(cell, 0u);
            moving |= CpsPushFlowSpeedBits(bundle[word], bundle[word + 1u]);
        }
    }

    if (moving != 0u)
        InterlockedOr(cpsPushFlowMoving, 1u);
    GroupMemoryBarrierWithGroupSync();

    if (active && thread.x == 0u && cpsPushFlowMoving == 0u)
        InterlockedOr(requests[cellPage], 1u << (CPS_REQUEST_RELEASE_SHIFT + CPS_FIELD_PUSH_FLOW));
}
