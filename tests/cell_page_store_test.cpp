// cell_page_store_test.cpp — セルのページの器の CPU の試験(T-1539・ADR-0593・sim/cell_page_store.h)。確かめること:
//   1. 並びの大きさ: 見出し + 密な並び = 620 B / ページ・境目の端数のページ 8 KB・− 側の境目の面の速さのページ 768 B
//   2. 取る順: セルのページの番号の順に、空きのスタックの上から・無ければ使った高さから。容量が尽きたら断って数える
//   3. 同じ段で返したフィールドのページは同じ段の取るで使える・新しく取ったページは 0 から
//   4. ページを返す = 全部のフィールドを返し見出しと密な並びを 0 に / 使い始める = 見出しが使っている印
//   5. スリープしたページは、ほかのページの要求をいくら当てても中身が変わらない
//   6. セーブポイント: 像に戻すと同じ・大きさの違う器には戻さない
//   7. 乱数の要求を 500 段: pageOf が重ならない・使っている数 = 高さ − 空きの数 = 持っているセルのページの数
//   8. 並べて回す形(GPU の前置和のパスと同じ page_scan.hlsli の式。T-1540)が 1 スレッドの段と乱数の 300 段でビット単位で同じ
//   9. 押す物質の流れ(D-741・T-1561): 4 KB / ページ・止まったページだけに返す要求を足す(印は見ない・−0 のビットは動いている扱い・
//      スリープしたページは見ない)・返したページを取り直すと 0 から
#include <algorithm>
#include <cstdint>
#include <format>
#include <span>
#include <string_view>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "sim/cell_page_store.h"

using namespace bicameral;
using namespace bicameral::cell_page;
using sim::CellPageStore;
using sim::CellPageStoreSizes;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Sim, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    constexpr uint32_t FRACTION = CPS_FIELD_BOUNDARY_FRACTION;
    constexpr uint32_t SPEED = CPS_FIELD_MINUS_FACE_SPEED;

    uint32_t Take(uint32_t field) {
        return 1u << (CPS_REQUEST_TAKE_SHIFT + field);
    }

    uint32_t Release(uint32_t field) {
        return 1u << (CPS_REQUEST_RELEASE_SHIFT + field);
    }

    constexpr uint32_t PUSH_FLOW = CPS_FIELD_PUSH_FLOW;

    CellPageStore MakeStore(uint32_t pages, uint32_t fractionCapacity, uint32_t speedCapacity,
                            uint32_t pushFlowCapacity = 4) {
        CellPageStoreSizes sizes;
        sizes.poolPages = pages;
        sizes.fieldCapacity[FRACTION] = fractionCapacity;
        sizes.fieldCapacity[SPEED] = speedCapacity;
        sizes.fieldCapacity[PUSH_FLOW] = pushFlowCapacity;
        return CellPageStore(sizes);
    }

    void CheckSizes() {
        Expect(CP_SIDE_WORDS * 4 == 620, "見出し + 密な並び = 620 B(p' の基準 1 語を含む。D-768)");
        Expect(CP_HEADER_WORDS * 4 == 32, "見出し = 32 B");
        Expect(CpsFieldPageWords(FRACTION) * 4 == 8192, "境目の端数のページ = 8 KB(512 セル × 8 枠 × u16)");
        Expect(CpsFieldPageWords(SPEED) * 4 == 768, "− 側の境目の面の速さのページ = 768 B");
        Expect(CpsFieldPageWords(PUSH_FLOW) * 4 == 4096,
               "押す物質の流れのページ = 4 KB(512 セル × (16 bit × 3 + 印 u16))");
        Expect(CpDepositWord(1, 5, CP_FACE_LIQUID_HEAT) < CpSideWord(2, 0), "預かりの最後の語がページの中");
        Expect(CpSlotMapWord(0, 7) == CpSideWord(0, CP_SIDE_GAS_PRESSURE_BASE - 1), "枠の対応が p' の基準の前の語");
        Expect(CpSideWord(0, CP_SIDE_GAS_PRESSURE_BASE) == CpSideWord(0, CP_SIDE_WORDS - 1),
               "p' の基準がページの最後の語(D-768)");
    }

    void CheckTakeOrder() {
        CellPageStore store = MakeStore(8, 3, 8);
        std::vector<uint32_t> requests(8, 0);
        for (const uint32_t page : {1u, 3u, 5u, 7u})
            requests[page] = Take(FRACTION);
        store.Step(requests);
        Expect(store.FieldPage(FRACTION, 1) == 0 && store.FieldPage(FRACTION, 3) == 1 &&
                   store.FieldPage(FRACTION, 5) == 2 && store.FieldPage(FRACTION, 7) == CPS_NO_PAGE,
               "番号の順に 0・1・2、4 つ目は容量が尽きて断る");
        Expect(store.HeaderWord(FRACTION, CPS_H_SHORTAGE) == 1, "断った要求を数える");

        // 書いてから返し、同じ段で別のページが取る → 同じ番号・中身は 0
        Expect(store.SetFieldWord(FRACTION, 3, 10, 1234), "持っているページに書ける");
        std::ranges::fill(requests, 0u);
        requests[3] = Release(FRACTION);
        requests[6] = Take(FRACTION);
        store.Step(requests);
        Expect(store.FieldPage(FRACTION, 6) == 1 && store.FieldPage(FRACTION, 3) == CPS_NO_PAGE,
               "同じ段で返したページを取る");
        Expect(store.FieldWord(FRACTION, 6, 10) == 0, "新しく取ったページは 0 から");
        Expect(!store.SetFieldWord(FRACTION, 3, 10, 1), "持っていないページには書けない");

        // 返した順にスタックへ積み、上から取る: 1 と 5 を返す → 取る順に 2(5 の)、0(1 の)
        std::ranges::fill(requests, 0u);
        requests[1] = Release(FRACTION);
        requests[5] = Release(FRACTION);
        store.Step(requests);
        std::ranges::fill(requests, 0u);
        requests[0] = Take(FRACTION);
        requests[2] = Take(FRACTION);
        store.Step(requests);
        Expect(store.FieldPage(FRACTION, 0) == 2 && store.FieldPage(FRACTION, 2) == 0, "空きのスタックの上から取る");
    }

    void CheckPageRequests() {
        CellPageStore store = MakeStore(4, 4, 4);
        std::vector<uint32_t> requests(4, CPS_REQUEST_USE_PAGE | Take(FRACTION) | Take(SPEED));
        store.Step(requests);
        Expect(store.SideWord(2, CP_H_FLAGS) == CP_FLAG_IN_USE, "使い始めると見出しに使っている印");
        store.SetSideWord(2, CpDepositWord(0, 3, CP_FACE_HEAT) - CpSideWord(0, 0), 77);

        std::ranges::fill(requests, 0u);
        requests[2] = CPS_REQUEST_FREE_PAGE | Take(FRACTION);
        store.Step(requests);
        Expect(store.FieldPage(FRACTION, 2) == CPS_NO_PAGE && store.FieldPage(SPEED, 2) == CPS_NO_PAGE,
               "ページを返すと全部のフィールドを返す(一緒の取るは当てない)");
        bool cleared = true;
        for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
            cleared = cleared && store.SideWord(2, word) == 0;
        Expect(cleared, "ページを返すと見出しと密な並びが 0");
        Expect(store.HeaderWord(FRACTION, CPS_H_FREE_COUNT) == 1 && store.HeaderWord(SPEED, CPS_H_FREE_COUNT) == 1,
               "返したページは空きのスタックへ");
    }

    void CheckAsleep() {
        CellPageStore store = MakeStore(6, 6, 6);
        store.Step(std::vector<uint32_t>(6, CPS_REQUEST_USE_PAGE | Take(FRACTION) | Take(SPEED)));
        store.SetSideWord(4, CP_H_FLAGS, CP_FLAG_IN_USE | CP_FLAG_ASLEEP);
        store.SetSideWord(4, CP_SIDE_FROZEN + 2, 99);
        store.SetFieldWord(FRACTION, 4, 100, 5);
        store.SetFieldWord(SPEED, 4, 7, 6);
        const uint32_t fractionPage = store.FieldPage(FRACTION, 4);

        // ほかのページを何度も返して取る
        for (uint32_t round = 0; round < 10; ++round) {
            std::vector<uint32_t> requests(6, 0);
            for (uint32_t page = 0; page < 6; ++page) {
                if (page != 4)
                    requests[page] = (round % 2 == 0) ? (Release(FRACTION) | Release(SPEED))
                                                      : (Take(FRACTION) | Take(SPEED));
            }
            store.Step(requests);
        }

        Expect(store.FieldPage(FRACTION, 4) == fractionPage && store.FieldWord(FRACTION, 4, 100) == 5 &&
                   store.FieldWord(SPEED, 4, 7) == 6 && store.SideWord(4, CP_SIDE_FROZEN + 2) == 99,
               "スリープしたページの見出し・密な並び・フィールドはそのまま");
    }

    // 乱数の要求(決まった種)
    struct Random {
        uint64_t state = 0x1234567890ABCDEFull;
        uint32_t Next() {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>(state >> 33);
        }
    };

    std::vector<uint32_t> RandomRequests(Random& random, uint32_t pages) {
        std::vector<uint32_t> requests(pages, 0);
        for (uint32_t page = 0; page < pages; ++page) {
            const uint32_t roll = random.Next() % 100;
            if (roll < 3)
                requests[page] = CPS_REQUEST_FREE_PAGE;
            else if (roll < 6)
                requests[page] = CPS_REQUEST_USE_PAGE;
            else if (roll < 30)
                requests[page] = Take(random.Next() % CPS_FIELD_COUNT);
            else if (roll < 50)
                requests[page] = Release(random.Next() % CPS_FIELD_COUNT);
        }

        return requests;
    }

    void CheckRandom() {
        CellPageStore store = MakeStore(40, 12, 25);
        Random random;
        bool consistent = true;
        for (uint32_t step = 0; step < 500; ++step) {
            store.Step(RandomRequests(random, 40));
            for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
                std::vector<bool> seen(store.HeaderWord(field, CPS_H_CAPACITY), false);
                uint32_t held = 0;
                for (uint32_t page = 0; page < 40; ++page) {
                    const uint32_t fieldPage = store.FieldPage(field, page);
                    if (fieldPage == CPS_NO_PAGE)
                        continue;

                    consistent = consistent && fieldPage < seen.size() && !seen[fieldPage];
                    if (fieldPage < seen.size())
                        seen[fieldPage] = true;
                    ++held;
                }

                const uint32_t used = store.HeaderWord(field, CPS_H_TOP) - store.HeaderWord(field, CPS_H_FREE_COUNT);
                consistent = consistent && used == held;
            }
        }

        Expect(consistent, "500 段: フィールドのページが重ならない・使っている数 = 持っているページの数");
        Expect(store.HeaderWord(FRACTION, CPS_H_SHORTAGE) > 0,
               "容量の小さいフィールドで断った要求がある(場面の確かめ)");

        // セーブポイント
        const std::vector<uint32_t> saved = store.SavePoint();
        CellPageStore restored = MakeStore(40, 12, 25);
        Expect(restored.Restore(saved), "セーブポイントに戻せる");
        Expect(restored.SideImage() == store.SideImage() && restored.BundleImage() == store.BundleImage(),
               "戻した像が同じ");
        CellPageStore other = MakeStore(40, 13, 25);
        Expect(!other.Restore(saved), "容量の違う器には戻さない");
        Expect(saved.size() < store.SideImage().size() + store.BundleImage().size(),
               std::format("セーブポイントは使った高さまで({} 語 < 像 {} 語)", saved.size(),
                           store.SideImage().size() + store.BundleImage().size()));

        // 戻した器と元の器に同じ要求を当てて同じ
        Random again = random;
        for (uint32_t step = 0; step < 50; ++step) {
            const std::vector<uint32_t> requests = RandomRequests(again, 40);
            store.Step(requests);
            restored.Step(requests);
        }
        Expect(restored.BundleImage() == store.BundleImage() && restored.SideImage() == store.SideImage(),
               "戻した器も同じ要求で同じ像");
    }

    // --- 並べて回す形(T-1540・ADR-0601)の CPU の写し: GPU の 8 つのパスと同じ式(page_scan.hlsli)で 1 つの段を当てる ---
    // 順位はページの番号の順の数え上げ(GPU は前置和)。1 スレッドで順に回す CellPageStore::Step と像がビット単位で同じことを確かめる
    struct RankImage {
        uint32_t poolPages = 0;
        std::vector<uint32_t> side;
        std::vector<uint32_t> bundle;
    };

    void ReleaseByRank(RankImage& image, uint32_t field, std::span<const uint32_t> requests) {
        const uint32_t start = image.bundle[CpsBundleStartAddress(field)];
        uint32_t* store = image.bundle.data() + start;
        const uint32_t freeCount = store[CPS_H_FREE_COUNT];
        uint32_t rank = 0;
        for (uint32_t cellPage = 0; cellPage < image.poolPages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            const bool release = ((request >> (CPS_REQUEST_RELEASE_SHIFT + field)) & 1u) != 0 ||
                                 (request & CPS_REQUEST_FREE_PAGE) != 0;
            uint32_t& pageOf = store[CpsPageOfAddress(cellPage)];
            if (!release || pageOf == CPS_NO_PAGE)
                continue;

            store[CpsFreeAddress(image.poolPages, PsStackPushPosition(rank, freeCount))] = pageOf;
            pageOf = CPS_NO_PAGE;
            ++rank;
        }

        store[CPS_H_FREE_COUNT] = freeCount + rank;
        store[CPS_H_RELEASED] += rank;
    }

    void TakeByRank(RankImage& image, uint32_t field, std::span<const uint32_t> requests) {
        const uint32_t start = image.bundle[CpsBundleStartAddress(field)];
        uint32_t* store = image.bundle.data() + start;
        std::vector<uint32_t> wanted;
        for (uint32_t cellPage = 0; cellPage < image.poolPages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            const bool take = ((request >> (CPS_REQUEST_TAKE_SHIFT + field)) & 1u) != 0 &&
                              (request & CPS_REQUEST_FREE_PAGE) == 0;
            if (take && store[CpsPageOfAddress(cellPage)] == CPS_NO_PAGE)
                wanted.push_back(cellPage);
        }

        const uint32_t capacity = store[CPS_H_CAPACITY];
        const uint32_t pageWords = store[CPS_H_PAGE_WORDS];
        const uint32_t freeCount = store[CPS_H_FREE_COUNT];
        const uint32_t top = store[CPS_H_TOP];
        const auto requested = static_cast<uint32_t>(wanted.size());
        const uint32_t granted = PsGranted(requested, CpsTakeRoom(capacity, freeCount, top));
        for (uint32_t rank = 0; rank < granted; ++rank) {
            const uint32_t page = PsStackFromFree(rank, freeCount)
                                      ? store[CpsFreeAddress(image.poolPages, PsStackFreePosition(rank, freeCount))]
                                      : PsStackNewPage(rank, freeCount, top);
            std::fill_n(store + CpsDataAddress(image.poolPages, capacity, pageWords, page, 0), pageWords, 0u);
            store[CpsPageOfAddress(wanted[rank])] = page;
        }

        store[CPS_H_FREE_COUNT] = PsStackFreeAfter(granted, freeCount);
        store[CPS_H_TOP] = PsStackTopAfter(granted, freeCount, top);
        store[CPS_H_TAKEN] += granted;
        store[CPS_H_SHORTAGE] += requested - granted;
    }

    void StepByRank(RankImage& image, std::span<const uint32_t> requests) {
        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field)
            ReleaseByRank(image, field, requests);

        for (uint32_t cellPage = 0; cellPage < image.poolPages; ++cellPage) {
            const uint32_t request = requests[cellPage];
            const bool freePage = (request & CPS_REQUEST_FREE_PAGE) != 0;
            if (!freePage && (request & CPS_REQUEST_USE_PAGE) == 0)
                continue;

            const auto first = image.side.begin() + CpSideWord(cellPage, 0);
            std::fill(first, first + CP_SIDE_WORDS, 0u);
            image.side[CpSideWord(cellPage, CP_H_FLAGS)] = freePage ? 0u : CP_FLAG_IN_USE;
        }

        for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field)
            TakeByRank(image, field, requests);
    }

    // 書く段の代わり: 持っているフィールドのページの語を、段の番号で決まる値にする(取ったページが 0 から、を比べに効かせる)
    void FillBoth(CellPageStore& store, RankImage& image, uint32_t step) {
        for (uint32_t cellPage = 0; cellPage < store.PoolPages(); ++cellPage) {
            for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
                const uint32_t start = image.bundle[CpsBundleStartAddress(field)];
                const uint32_t* header = image.bundle.data() + start;
                const uint32_t page = header[CpsPageOfAddress(cellPage)];
                const uint32_t value = CpsFillValue(step, cellPage, 3, field);
                if (!store.SetFieldWord(field, cellPage, 3, value) || page == CPS_NO_PAGE)
                    continue;

                image.bundle[start + CpsDataAddress(image.poolPages, header[CPS_H_CAPACITY], header[CPS_H_PAGE_WORDS],
                                                    page, 3)] = value;
            }
        }
    }

    void CheckRankForm() {
        const uint32_t pools[] = {40, 2500};
        for (const uint32_t pool : pools) {
            CellPageStore store = MakeStore(pool, pool / 4, pool / 2);
            RankImage image{.poolPages = pool, .side = store.SideImage(), .bundle = store.BundleImage()};
            Random random;
            bool same = true;
            for (uint32_t step = 0; step < 300; ++step) {
                const std::vector<uint32_t> requests = RandomRequests(random, pool);
                store.Step(requests);
                StepByRank(image, requests);
                FillBoth(store, image, step);
                same = same && store.SideImage() == image.side && store.BundleImage() == image.bundle;
            }

            Expect(same,
                   std::format("並べて回す形の式(page_scan.hlsli)が 1 スレッドの段と 300 段ビット単位で同じ(プール {})",
                               pool));
            Expect(store.HeaderWord(FRACTION, CPS_H_SHORTAGE) > 0,
                   std::format("プール {}: 断った要求がある(場面の確かめ)", pool));
        }
    }

}  // namespace

namespace {

    // 押す物質の流れ: 止まったページだけ返す(D-741)
    void CheckPushFlowQuiet() {
        CellPageStore store = MakeStore(7, 0, 0, 8);
        std::vector<uint32_t> requests(7, CPS_REQUEST_USE_PAGE | Take(PUSH_FLOW));
        requests[6] = CPS_REQUEST_USE_PAGE;  // 6 番は持たない
        store.Step(requests);

        const uint32_t lastCell = CP_PAGE_CELLS - 1;
        for (uint32_t page = 0; page < 6; ++page)
            store.SetFieldWord(PUSH_FLOW, page, CpsPushFlowWord(7, 1), 0xABCD0000u);  // 印だけ(速さ 0)
        store.SetFieldWord(PUSH_FLOW, 1, CpsPushFlowWord(lastCell, 1), 0xABCD0001u);  // 1: 最後のセルの z だけ動く
        store.SetFieldWord(PUSH_FLOW, 2, CpsPushFlowWord(0, 0), 0x00010000u);         // 2: 最初のセルの y だけ動く
        store.SetFieldWord(PUSH_FLOW, 3, CpsPushFlowWord(5, 0), 0x00008000u);         // 3: −0 のビット = 動いている扱い
        store.SetFieldWord(PUSH_FLOW, 4, CpsPushFlowWord(9, 0), 0x00000001u);         // 4: スリープ(動いているが見ない)
        store.SetSideWord(4, CP_H_FLAGS, CP_FLAG_IN_USE | CP_FLAG_ASLEEP);
        store.SetSideWord(5, CP_H_FLAGS, CP_FLAG_IN_USE | CP_FLAG_ASLEEP);  // 5: スリープ(止まっているが見ない)

        std::vector<uint32_t> releases(7, 0);
        store.AddPushFlowReleases(releases);
        const uint32_t release = Release(PUSH_FLOW);
        Expect(releases == std::vector<uint32_t>{release, 0, 0, 0, 0, 0, 0},
               "止まった 0 番だけに返す要求(印は見ない・−0 は動いている・スリープしたページと持たないページは見ない)");
        Expect(
            store.PushFlowMoving(1) && store.PushFlowMoving(2) && !store.PushFlowMoving(0) && !store.PushFlowMoving(6),
            "PushFlowMoving が速さのビットだけで決まる");

        store.Step(releases);
        Expect(store.FieldPage(PUSH_FLOW, 0) == CPS_NO_PAGE && store.HeaderWord(PUSH_FLOW, CPS_H_RELEASED) == 1,
               "止まったページを返した");

        std::vector<uint32_t> again(7, 0);
        again[0] = Take(PUSH_FLOW);
        store.Step(again);
        Expect(
            store.FieldPage(PUSH_FLOW, 0) != CPS_NO_PAGE && store.FieldWord(PUSH_FLOW, 0, CpsPushFlowWord(7, 1)) == 0,
            "取り直したページは 0 から(前の印を残さない)");
    }

}  // namespace

int main() {
    CheckSizes();
    CheckPushFlowQuiet();
    CheckTakeOrder();
    CheckPageRequests();
    CheckAsleep();
    CheckRandom();
    CheckRankForm();
    if (failureCount == 0)
        Log(Channel::Sim, Level::Info, "cell_page_store: OK");

    SingletonFinalizer::Finalize();
    return failureCount == 0 ? 0 : 1;
}
