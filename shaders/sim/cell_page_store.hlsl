// cell_page_store.hlsl — セルのページの器の段(T-1539・ADR-0593。並びは common/cell_page_store.hlsli・CPU の参照は sim/cell_page_store.cpp)。
//   CpsStep: 1 つの段の要求(セルのページごとの語)を当てる = 返す → 見出しと密な並びを 0 に / 使い始める → 取る(どれもセルのページの番号の順)。
//            1 スレッドで順に回す(番号が決まった順で決まる・CPU と同じ)。多くのページを並べて回す形は前置和の共通の部品(T-1540)で置き換える。
//   CpsFill: 試験の書く段。使っていてスリープしていないページの密な並びと、持っているフィールドのページに、決まった値を書く
//            (スリープしたページは書かない = 器はスリープしたページの中身を持ち続ける、を確かめる)。
// 浮動小数点は使わない(シミュのコード)。
#include "common/cell_page_store.hlsli"

cbuffer CpsConstants : register(b0) {
    uint32_t poolPages;
    uint32_t fillSeed;  // CpsFill の値の種(ティックごとに変える)
};

RWStructuredBuffer<uint32_t> side : register(u0);      // 見出し + 密な並び(CP_SIDE_WORDS × poolPages)
RWStructuredBuffer<uint32_t> bundle : register(u1);    // 疎なフィールドの置き場の束
RWStructuredBuffer<uint32_t> requests : register(u2);  // 要求の語 × poolPages(CPS_REQUEST_*)

// --- 置き場の頭 ---
uint32_t StoreStart(uint32_t field) {
    return bundle[CpsBundleStartAddress(field)];
}

uint32_t StoreHeader(uint32_t start, uint32_t word) {
    return bundle[start + word];
}

void ReleaseField(uint32_t start, uint32_t cellPage) {
    const uint32_t page = bundle[start + CpsPageOfAddress(cellPage)];
    if (page == CPS_NO_PAGE)
        return;

    const uint32_t freeCount = StoreHeader(start, CPS_H_FREE_COUNT);
    bundle[start + CpsFreeAddress(poolPages, freeCount)] = page;
    bundle[start + CpsPageOfAddress(cellPage)] = CPS_NO_PAGE;
    bundle[start + CPS_H_FREE_COUNT] = freeCount + 1u;
    bundle[start + CPS_H_RELEASED] = StoreHeader(start, CPS_H_RELEASED) + 1u;
}

void TakeField(uint32_t start, uint32_t cellPage) {
    if (bundle[start + CpsPageOfAddress(cellPage)] != CPS_NO_PAGE)
        return;

    const uint32_t capacity = StoreHeader(start, CPS_H_CAPACITY);
    const uint32_t freeCount = StoreHeader(start, CPS_H_FREE_COUNT);
    const uint32_t top = StoreHeader(start, CPS_H_TOP);
    if (CpsTakeRoom(capacity, freeCount, top) == 0u) {
        bundle[start + CPS_H_SHORTAGE] = StoreHeader(start, CPS_H_SHORTAGE) + 1u;
        return;
    }

    uint32_t page = top;
    if (freeCount > 0u) {
        page = bundle[start + CpsFreeAddress(poolPages, freeCount - 1u)];
        bundle[start + CPS_H_FREE_COUNT] = freeCount - 1u;
    } else {
        bundle[start + CPS_H_TOP] = top + 1u;
    }

    // 新しく取ったページは全部 0 にしてから渡す
    const uint32_t pageWords = StoreHeader(start, CPS_H_PAGE_WORDS);
    const uint32_t first = start + CpsDataAddress(poolPages, capacity, pageWords, page, 0u);
    for (uint32_t word = 0; word < pageWords; ++word)
        bundle[first + word] = 0u;

    bundle[start + CpsPageOfAddress(cellPage)] = page;
    bundle[start + CPS_H_TAKEN] = StoreHeader(start, CPS_H_TAKEN) + 1u;
}

void ClearSide(uint32_t cellPage, uint32_t flags) {
    for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
        side[CpSideWord(cellPage, word)] = 0u;

    side[CpSideWord(cellPage, CP_H_FLAGS)] = flags;
}

[numthreads(1, 1, 1)] void CpsStep() {
    // 1. 返す
    for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
        const uint32_t start = StoreStart(field);
        for (uint32_t cellPage = 0; cellPage < poolPages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            const bool release = ((request >> (CPS_REQUEST_RELEASE_SHIFT + field)) & 1u) != 0u;
            if (release || (request & CPS_REQUEST_FREE_PAGE) != 0u)
                ReleaseField(start, cellPage);
        }
    }

    // 2. 見出しと密な並び
    for (uint32_t cellPage = 0; cellPage < poolPages; ++cellPage) {
        const uint32_t request = requests[cellPage];
        if ((request & CPS_REQUEST_FREE_PAGE) != 0u)
            ClearSide(cellPage, 0u);
        else if ((request & CPS_REQUEST_USE_PAGE) != 0u)
            ClearSide(cellPage, CP_FLAG_IN_USE);
    }

    // 3. 取る(ページを返す要求と一緒なら取らない)
    for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
        const uint32_t start = StoreStart(field);
        for (uint32_t cellPage = 0; cellPage < poolPages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            const bool take = ((request >> (CPS_REQUEST_TAKE_SHIFT + field)) & 1u) != 0u;
            if (take && (request & CPS_REQUEST_FREE_PAGE) == 0u)
                TakeField(start, cellPage);
        }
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
            bundle[first + word] = CpsFillValue(fillSeed, cellPage, word, field);
    }
}
