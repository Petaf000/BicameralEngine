// cell_page_store.cpp — セルのページの器の CPU の参照(T-1539・ADR-0593)。並びと段の決まりは cell_page_store.h・
// shaders/common/cell_page_store.hlsli。GPU の段(shaders/sim/cell_page_store.hlsl)は同じ順で同じ像を書き換える。
#include "sim/cell_page_store.h"

#include <algorithm>

namespace bicameral::sim {

    using namespace cell_page;

    CellPageStore::CellPageStore(const CellPageStoreSizes& sizes) : m_poolPages(sizes.poolPages) {
        m_side.assign(uint64_t{m_poolPages} * CP_SIDE_WORDS, 0);

        // 置き場の束: [N][始まり × N][置き場 × N]
        m_bundle.assign(CpsBundleHeadWords(CPS_FIELD_COUNT), 0);
        m_bundle[0] = CPS_FIELD_COUNT;
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
            const uint32_t capacity = sizes.fieldCapacity[field];
            const uint32_t pageWords = CpsFieldPageWords(field);
            const auto start = static_cast<uint32_t>(m_bundle.size());
            m_bundle[CpsBundleStartAddress(field)] = start;
            m_bundle.resize(m_bundle.size() + CpsStoreWords(m_poolPages, capacity, pageWords), 0);

            uint32_t* store = m_bundle.data() + start;
            store[CPS_H_POOL_PAGES] = m_poolPages;
            store[CPS_H_CAPACITY] = capacity;
            store[CPS_H_PAGE_WORDS] = pageWords;
            std::fill_n(store + CpsPageOfAddress(0), m_poolPages, CPS_NO_PAGE);
        }
    }

    // --- 置き場の頭 ---
    uint32_t CellPageStore::StoreStart(uint32_t field) const {
        return m_bundle[CpsBundleStartAddress(field)];
    }

    uint32_t CellPageStore::StoreHeader(uint32_t field, uint32_t word) const {
        return m_bundle[StoreStart(field) + word];
    }

    void CellPageStore::SetStoreHeader(uint32_t field, uint32_t word, uint32_t value) {
        m_bundle[StoreStart(field) + word] = value;
    }

    uint32_t CellPageStore::HeaderWord(uint32_t field, uint32_t word) const {
        return StoreHeader(field, word);
    }

    // --- 読む・書く ---
    uint32_t CellPageStore::FieldPage(uint32_t field, uint32_t cellPage) const {
        return m_bundle[StoreStart(field) + CpsPageOfAddress(cellPage)];
    }

    uint32_t CellPageStore::FieldWord(uint32_t field, uint32_t cellPage, uint32_t word) const {
        const uint32_t page = FieldPage(field, cellPage);
        if (page == CPS_NO_PAGE)
            return 0;

        const uint32_t address = CpsDataAddress(m_poolPages, StoreHeader(field, CPS_H_CAPACITY),
                                                StoreHeader(field, CPS_H_PAGE_WORDS), page, word);
        return m_bundle[StoreStart(field) + address];
    }

    bool CellPageStore::SetFieldWord(uint32_t field, uint32_t cellPage, uint32_t word, uint32_t value) {
        const uint32_t page = FieldPage(field, cellPage);
        if (page == CPS_NO_PAGE)
            return false;

        const uint32_t address = CpsDataAddress(m_poolPages, StoreHeader(field, CPS_H_CAPACITY),
                                                StoreHeader(field, CPS_H_PAGE_WORDS), page, word);
        m_bundle[StoreStart(field) + address] = value;
        return true;
    }

    uint32_t CellPageStore::SideWord(uint32_t cellPage, uint32_t word) const {
        return m_side[CpSideWord(cellPage, word)];
    }

    void CellPageStore::SetSideWord(uint32_t cellPage, uint32_t word, uint32_t value) {
        m_side[CpSideWord(cellPage, word)] = value;
    }

    // --- 1 つの段 ---
    void CellPageStore::ReleaseField(uint32_t field, uint32_t cellPage) {
        const uint32_t page = FieldPage(field, cellPage);
        if (page == CPS_NO_PAGE)
            return;

        const uint32_t start = StoreStart(field);
        const uint32_t freeCount = StoreHeader(field, CPS_H_FREE_COUNT);
        m_bundle[start + CpsFreeAddress(m_poolPages, freeCount)] = page;
        m_bundle[start + CpsPageOfAddress(cellPage)] = CPS_NO_PAGE;
        SetStoreHeader(field, CPS_H_FREE_COUNT, freeCount + 1);
        SetStoreHeader(field, CPS_H_RELEASED, StoreHeader(field, CPS_H_RELEASED) + 1);
    }

    void CellPageStore::TakeField(uint32_t field, uint32_t cellPage) {
        if (FieldPage(field, cellPage) != CPS_NO_PAGE)
            return;

        const uint32_t capacity = StoreHeader(field, CPS_H_CAPACITY);
        const uint32_t freeCount = StoreHeader(field, CPS_H_FREE_COUNT);
        const uint32_t top = StoreHeader(field, CPS_H_TOP);
        if (CpsTakeRoom(capacity, freeCount, top) == 0) {
            SetStoreHeader(field, CPS_H_SHORTAGE, StoreHeader(field, CPS_H_SHORTAGE) + 1);
            return;
        }

        const uint32_t start = StoreStart(field);
        uint32_t page = 0;
        if (freeCount > 0) {
            page = m_bundle[start + CpsFreeAddress(m_poolPages, freeCount - 1)];
            SetStoreHeader(field, CPS_H_FREE_COUNT, freeCount - 1);
        } else {
            page = top;
            SetStoreHeader(field, CPS_H_TOP, top + 1);
        }

        // 新しく取ったページは全部 0 にしてから渡す
        const uint32_t pageWords = StoreHeader(field, CPS_H_PAGE_WORDS);
        const uint32_t first = start + CpsDataAddress(m_poolPages, capacity, pageWords, page, 0);
        std::fill_n(m_bundle.begin() + first, pageWords, 0u);
        m_bundle[start + CpsPageOfAddress(cellPage)] = page;
        SetStoreHeader(field, CPS_H_TAKEN, StoreHeader(field, CPS_H_TAKEN) + 1);
    }

    void CellPageStore::ClearSide(uint32_t cellPage, uint32_t flags) {
        const auto first = m_side.begin() + CpSideWord(cellPage, 0);
        std::fill(first, first + CP_SIDE_WORDS, 0u);
        m_side[CpSideWord(cellPage, CP_H_FLAGS)] = flags;
    }

    void CellPageStore::Step(std::span<const uint32_t> requests) {
        const auto pages = static_cast<uint32_t>(std::min<size_t>(requests.size(), m_poolPages));

        // 1. 返す
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
            for (uint32_t cellPage = 0; cellPage < pages; ++cellPage) {
                const uint32_t request = requests[cellPage];
                const bool release = ((request >> (CPS_REQUEST_RELEASE_SHIFT + field)) & 1u) != 0;
                if (release || (request & CPS_REQUEST_FREE_PAGE) != 0)
                    ReleaseField(field, cellPage);
            }
        }

        // 2. 見出しと密な並び
        for (uint32_t cellPage = 0; cellPage < pages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            if ((request & CPS_REQUEST_FREE_PAGE) != 0)
                ClearSide(cellPage, 0);
            else if ((request & CPS_REQUEST_USE_PAGE) != 0)
                ClearSide(cellPage, CP_FLAG_IN_USE);
        }

        // 3. 取る(ページを返す要求と一緒なら取らない)
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
            for (uint32_t cellPage = 0; cellPage < pages; ++cellPage) {
                const uint32_t request = requests[cellPage];
                const bool take = ((request >> (CPS_REQUEST_TAKE_SHIFT + field)) & 1u) != 0;
                if (take && (request & CPS_REQUEST_FREE_PAGE) == 0)
                    TakeField(field, cellPage);
            }
        }
    }

    // --- セーブポイント: [密な並び][フィールドごと: 頭 + pageOf + 空きのスタック + 使った高さまでのページ] ---
    // --- 押す物質の流れ(D-741・T-1561。GPU は cell_page_store.hlsl の CpsPushFlowQuiet)---
    bool CellPageStore::PushFlowMoving(uint32_t cellPage) const {
        if (FieldPage(CPS_FIELD_PUSH_FLOW, cellPage) == CPS_NO_PAGE)
            return false;

        for (uint32_t cell = 0; cell < CP_PAGE_CELLS; ++cell) {
            const uint32_t first = FieldWord(CPS_FIELD_PUSH_FLOW, cellPage, CpsPushFlowWord(cell, 0));
            const uint32_t second = FieldWord(CPS_FIELD_PUSH_FLOW, cellPage, CpsPushFlowWord(cell, 1));
            if (CpsPushFlowSpeedBits(first, second) != 0)
                return true;
        }

        return false;
    }

    void CellPageStore::AddPushFlowReleases(std::span<uint32_t> requests) const {
        for (uint32_t cellPage = 0; cellPage < m_poolPages; ++cellPage) {
            const bool asleep = (SideWord(cellPage, CP_H_FLAGS) & CP_FLAG_ASLEEP) != 0;
            if (asleep || FieldPage(CPS_FIELD_PUSH_FLOW, cellPage) == CPS_NO_PAGE || PushFlowMoving(cellPage))
                continue;

            requests[cellPage] |= 1u << (CPS_REQUEST_RELEASE_SHIFT + CPS_FIELD_PUSH_FLOW);
        }
    }

    std::vector<uint32_t> CellPageStore::SavePoint() const {
        std::vector<uint32_t> saved = m_side;
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
            const uint32_t start = StoreStart(field);
            const uint32_t capacity = StoreHeader(field, CPS_H_CAPACITY);
            const uint32_t pageWords = StoreHeader(field, CPS_H_PAGE_WORDS);
            const uint32_t used = CpsDataAddress(m_poolPages, capacity, pageWords, StoreHeader(field, CPS_H_TOP), 0);
            saved.insert(saved.end(), m_bundle.begin() + start, m_bundle.begin() + start + used);
        }

        return saved;
    }

    bool CellPageStore::Restore(std::span<const uint32_t> saved) {
        if (saved.size() < m_side.size())
            return false;

        size_t cursor = m_side.size();
        std::vector<uint32_t> bundle = m_bundle;
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
            const uint32_t start = StoreStart(field);
            const uint32_t capacity = StoreHeader(field, CPS_H_CAPACITY);
            const uint32_t pageWords = StoreHeader(field, CPS_H_PAGE_WORDS);
            if (cursor + CPS_HEADER_WORDS > saved.size())
                return false;

            const uint32_t top = saved[cursor + CPS_H_TOP];
            const bool same = saved[cursor + CPS_H_POOL_PAGES] == m_poolPages &&
                              saved[cursor + CPS_H_CAPACITY] == capacity &&
                              saved[cursor + CPS_H_PAGE_WORDS] == pageWords && top <= capacity;
            const uint32_t used = CpsDataAddress(m_poolPages, capacity, pageWords, top, 0);
            if (!same || cursor + used > saved.size())
                return false;

            const uint32_t whole = CpsStoreWords(m_poolPages, capacity, pageWords);
            std::fill_n(bundle.begin() + start, whole, 0u);
            std::copy_n(saved.begin() + static_cast<std::ptrdiff_t>(cursor), used, bundle.begin() + start);
            cursor += used;
        }

        if (cursor != saved.size())
            return false;

        std::copy_n(saved.begin(), m_side.size(), m_side.begin());
        m_bundle = std::move(bundle);
        return true;
    }

    bool CellPageStore::LoadImages(std::span<const uint32_t> side, std::span<const uint32_t> bundle) {
        if (side.size() != m_side.size() || bundle.size() != m_bundle.size())
            return false;

        std::copy(side.begin(), side.end(), m_side.begin());
        std::copy(bundle.begin(), bundle.end(), m_bundle.begin());
        return true;
    }

}  // namespace bicameral::sim
