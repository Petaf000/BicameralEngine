#pragma once
// cell_page_store.h — 新しいセルのページの器の CPU の参照(T-1539・ADR-0593): ページの見出しと見出しの隣の密な並び
// (F0・預かり・枠の対応)と、疎なフィールドの置き場(pageOf・空きのスタック・フィールドのページ)。
// 並びは shaders/common/cell_page_store.hlsli と同じ uint32 の像をそのまま持つ(GPU に写して同じ段を回し、読み戻してビット単位で比べる)。
// 1 つの段(Step)は、セルのページごとの要求の語(CPS_REQUEST_*)を受けて、決まった順で返す・使い始める・取る を当てる:
//   1. 返す(フィールドを返す・ページを返す)をセルのページの番号の順に 2. ページの見出しと密な並びを 0 に / 使い始める 3. 取るをセルのページの番号の順に
// 中身の式(液体・スリープ)は持たない。スリープしたページ(CP_FLAG_ASLEEP)の中身は器が変えない(返す要求が来るまで持つ)。
#include <cstdint>
#include <span>
#include <vector>

#include "common/cell_page_store.hlsli"

namespace bicameral::sim {

    struct CellPageStoreSizes {
        uint32_t poolPages = 0;                                          // セルのページのプールの大きさ
        uint32_t fieldCapacity[cell_page::CPS_FIELD_COUNT] = {0, 0, 0};  // 疎なフィールドごとのページの容量
    };

    class CellPageStore {
    public:
        explicit CellPageStore(const CellPageStoreSizes& sizes);

        // --- 1 つの段(要求の語 × poolPages)---
        void Step(std::span<const uint32_t> requests);

        // --- 押す物質の流れ(D-741・T-1561): 止まった(速さが全部 0 の)ページに返す要求を足す。スリープしたページは見ない ---
        // GPU の CpsPushFlowQuiet と同じ。器の段(Step)の前に呼ぶ
        void AddPushFlowReleases(std::span<uint32_t> requests) const;
        [[nodiscard]] bool PushFlowMoving(uint32_t cellPage) const;  // 持っていなければ false

        // --- 読む ---
        [[nodiscard]] uint32_t PoolPages() const { return m_poolPages; }
        [[nodiscard]] uint32_t FieldPage(uint32_t field, uint32_t cellPage) const;                 // CPS_NO_PAGE = 無い
        [[nodiscard]] uint32_t FieldWord(uint32_t field, uint32_t cellPage, uint32_t word) const;  // 無ければ 0
        [[nodiscard]] uint32_t SideWord(uint32_t cellPage, uint32_t word) const;
        [[nodiscard]] uint32_t HeaderWord(uint32_t field, uint32_t word) const;

        // --- 書く(中身を書く段の代わり。試験・CPU の使い手)---
        void SetSideWord(uint32_t cellPage, uint32_t word, uint32_t value);
        bool SetFieldWord(uint32_t field, uint32_t cellPage, uint32_t word, uint32_t value);  // 持っていなければ false

        // --- 像(GPU に写す・読み戻す・セーブポイント)---
        [[nodiscard]] const std::vector<uint32_t>& SideImage() const { return m_side; }
        [[nodiscard]] const std::vector<uint32_t>& BundleImage() const { return m_bundle; }
        // セーブポイント: 見出しと密な並び(全部のページ)+ 置き場の束(使った高さまで)。Restore は同じ大きさの器にだけ戻す
        [[nodiscard]] std::vector<uint32_t> SavePoint() const;
        bool Restore(std::span<const uint32_t> saved);
        bool LoadImages(std::span<const uint32_t> side, std::span<const uint32_t> bundle);

    private:
        [[nodiscard]] uint32_t StoreStart(uint32_t field) const;
        [[nodiscard]] uint32_t StoreHeader(uint32_t field, uint32_t word) const;
        void SetStoreHeader(uint32_t field, uint32_t word, uint32_t value);
        void ReleaseField(uint32_t field, uint32_t cellPage);
        void TakeField(uint32_t field, uint32_t cellPage);
        void ClearSide(uint32_t cellPage, uint32_t flags);

        uint32_t m_poolPages = 0;
        std::vector<uint32_t> m_side;    // CP_SIDE_WORDS × poolPages
        std::vector<uint32_t> m_bundle;  // [N][始まり × N][置き場 × N]
    };

}  // namespace bicameral::sim
