// cell_coarsen_control_test.cpp — C-6 の世界の制御と D-742 の丸めの CPU の試験(T-1565・ADR-0607・sim/cell_coarsen.h・common/cell_coarsen.hlsli)。
// 確かめること:
//   1. 世界の値: 並びに入らない値(段の上限 > 16・HOLD > 上限・比の分母 0)は作れない・初めの像の値
//   2. 眠らせた制御: 断った要求は計器で数えるが、粗くしない(段 0・輪は初めのまま)
//   3. 動かした制御: 断ったティックの次に遠い境から 1 段ずつ粗く({4, 16, 40} → {2, 8, 16} の 6 段)→ もう粗くできない を数える →
//      フィールドが埋まっている間は戻さない → 返した後は HOLD ごとに 1 段ずつ戻して初めの輪へ
//   4. 行き来: 戻してから窓の内にまた粗くすると HOLD を倍に(上限まで)・粗くしない時間が続けば初めに
//   5. D-742 の丸め: 結果は ⌊sum / 2^s⌋ か + 1・余り 0 なら厳密・同じ鍵で同じ・多くの鍵で平均が合う(÷ 8・÷ 512)
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string_view>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "sim/cell_coarsen.h"
#include "sim/cell_page_store.h"

using namespace bicameral;
using namespace bicameral::cell_coarsen;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Sim, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    constexpr uint32_t POOL = 16;
    constexpr uint32_t FRACTION = cell_page::CPS_FIELD_BOUNDARY_FRACTION;
    constexpr uint32_t TAKE = 1u << (cell_page::CPS_REQUEST_TAKE_SHIFT + FRACTION);
    constexpr uint32_t RELEASE = 1u << (cell_page::CPS_REQUEST_RELEASE_SHIFT + FRACTION);

    sim::CellPageStoreSizes Sizes() {
        sim::CellPageStoreSizes sizes{.poolPages = POOL};
        sizes.fieldCapacity[FRACTION] = 4;
        return sizes;
    }

    sim::CellCoarsenSettings Settings(bool enabled) {
        return {.enabled = enabled, .holdTicks = 6, .holdMaxTicks = 24, .calmTicks = 40, .oscillationWindowTicks = 20};
    }

    // 1 ティック: 要求を当てて(器の段)制御を回す
    sim::CellCoarsenTick Tick(sim::CellPageStore& store, sim::CellCoarsenControl& control, uint64_t tick,
                              uint32_t request) {
        std::vector<uint32_t> requests(POOL, request);
        store.AddPushFlowReleases(requests);
        store.Step(requests);
        return control.Step(tick, store);
    }

    // --- 1. 世界の値 ---
    void CheckSettings() {
        sim::CellCoarsenSettings tooMany;
        tooMany.maxSteps = CC_STACK_MAX + 1;
        sim::CellCoarsenSettings holdOver;
        holdOver.holdTicks = holdOver.holdMaxTicks + 1;
        sim::CellCoarsenSettings noDenominator;
        noDenominator.restoreDenominator = 0;
        Expect(sim::MakeCellCoarsenImage(tooMany).empty(), "段の上限 17 の値が作れた");
        Expect(sim::MakeCellCoarsenImage(holdOver).empty(), "HOLD が上限を超える値が作れた");
        Expect(sim::MakeCellCoarsenImage(noDenominator).empty(), "比の分母 0 の値が作れた");

        const std::vector<uint32_t> image = sim::MakeCellCoarsenImage({});
        Expect(image.size() == CC_WORDS && image[CC_S_ENABLED] == 0 && image[CC_W_HOLD] == 120 &&
                   image[CC_W_RADIUS] == 4 && image[CC_W_RADIUS + 1] == 16 && image[CC_W_RADIUS + 2] == 40 &&
                   image[CC_W_LAST_RESTORE] == 0xFFFFFFFFu && image[CC_W_STEPS] == 0,
               "既定の値の像が違う(眠らせる・HOLD 120・輪 {4, 16, 40})");
    }

    // --- 2. 眠らせた制御 ---
    void CheckAsleep() {
        sim::CellPageStore store(Sizes());
        sim::CellCoarsenControl control(Settings(false));
        uint32_t shortage = 0;
        for (uint64_t tick = 0; tick < 10; ++tick) {
            const sim::CellCoarsenTick result = Tick(store, control, tick, TAKE);
            Expect(result.steps == 0 && result.change == CC_CHANGE_NONE, "眠らせた制御が粗くした");
            shortage += result.shortage;
        }

        Expect(shortage == 12 * 10 && control.Word(CC_W_SHORTAGE_TOTAL) == shortage,
               std::format("眠らせた制御の断った数 {}(見込み 120)", shortage));
        Expect(control.Word(CC_W_RADIUS + 2) == 40 && control.Word(CC_W_COARSEN_EVENTS) == 0,
               "眠らせた制御が輪を変えた");
    }

    // --- 3. 動かした制御 ---
    void CheckCoarsenAndRestore() {
        sim::CellPageStore store(Sizes());
        sim::CellCoarsenControl control(Settings(true));
        std::vector<uint32_t> steps;
        for (uint64_t tick = 0; tick < 7; ++tick)
            steps.push_back(Tick(store, control, tick, TAKE).steps);

        Expect(steps == std::vector<uint32_t>{1, 2, 3, 4, 5, 6, 6}, "取れない間に 1 段ずつ 6 段まで粗くしていない");
        Expect(
            control.Word(CC_W_RADIUS) == 2 && control.Word(CC_W_RADIUS + 1) == 8 && control.Word(CC_W_RADIUS + 2) == 16,
            "6 段粗くした輪が {2, 8, 16} でない");
        Expect(control.Word(CC_W_CANNOT) == 1, "もう粗くできない を 1 回数えていない");

        // フィールドが埋まっている(4 / 4 > 85 %)間は戻さない
        for (uint64_t tick = 7; tick < 20; ++tick)
            Expect(Tick(store, control, tick, 0).change == CC_CHANGE_NONE, "フィールドが埋まっているのに戻した");

        // 返す → HOLD(6)ごとに 1 段ずつ戻す: 20・26・32・38・44・50
        std::vector<uint64_t> restored;
        for (uint64_t tick = 20; tick < 60; ++tick) {
            if (Tick(store, control, tick, tick == 20 ? RELEASE : 0).change == CC_CHANGE_RESTORE)
                restored.push_back(tick);
        }

        Expect(restored == std::vector<uint64_t>{20, 26, 32, 38, 44, 50}, "返した後に HOLD ごとに戻していない");
        Expect(control.Word(CC_W_STEPS) == 0 && control.Word(CC_W_RADIUS) == 4 && control.Word(CC_W_RADIUS + 1) == 16 &&
                   control.Word(CC_W_RADIUS + 2) == 40,
               "全部戻した輪が初めでない");
    }

    // --- 4. 行き来 ---
    void CheckOscillation() {
        sim::CellPageStore store(Sizes());
        sim::CellCoarsenControl control(Settings(true));
        // 取る → 返す → 戻した直後に取る を 3 回: HOLD は 6 → 12 → 24 → 24(上限)
        uint64_t tick = 0;
        std::vector<uint32_t> holds;
        for (int round = 0; round < 3; ++round) {
            Tick(store, control, tick++, TAKE);
            Tick(store, control, tick++, RELEASE);
            while (control.Word(CC_W_STEPS) > 0)
                Tick(store, control, tick++, 0);
            Tick(store, control, tick++, TAKE);
            holds.push_back(control.Word(CC_W_HOLD));
            Tick(store, control, tick++, RELEASE);
            while (control.Word(CC_W_STEPS) > 0)
                Tick(store, control, tick++, 0);
        }

        Expect(holds == std::vector<uint32_t>{12, 24, 24},
               std::format("行き来の HOLD が倍になっていない({} / {} / {})", holds[0], holds[1], holds[2]));

        // 粗くしない時間が 40 続けば HOLD は初めに
        const uint64_t calmEnd = tick + 40;
        while (tick <= calmEnd)
            Tick(store, control, tick++, 0);
        Expect(control.Word(CC_W_HOLD) == 6, "粗くしない時間が続いても HOLD が初めに戻らない");
    }

    // --- 5. D-742 の丸め ---
    void CheckKeyedDivide() {
        constexpr uint32_t KEYS = 8192;
        for (const uint32_t shift : {3u, 9u}) {
            const uint32_t divisor = 1u << shift;
            for (uint32_t remainder = 0; remainder < divisor; remainder += shift == 3u ? 1u : 37u) {
                const uint32_t sum = (1000u * divisor) + remainder;
                uint32_t ups = 0;
                bool bounded = true;
                for (uint32_t key = 0; key < KEYS; ++key) {
                    const uint32_t value = CcDivideKeyed(sum, shift, CcCoarsenKey(key / 64, key % 64, shift));
                    bounded = bounded && (value == 1000u || value == 1001u) &&
                              value == CcDivideKeyed(sum, shift, CcCoarsenKey(key / 64, key % 64, shift));
                    ups += value - 1000u;
                }

                const int64_t expected = int64_t{KEYS} * remainder / divisor;
                Expect(bounded, std::format("÷ {} の余り {} の丸めが切り捨てか切り上げでない・同じ鍵で違う", divisor,
                                            remainder));
                Expect(remainder != 0 || ups == 0, std::format("÷ {} の余り 0 が厳密でない", divisor));
                Expect(std::llabs(int64_t{ups} - expected) <= KEYS / 32,
                       std::format("÷ {} の余り {} の切り上げ {} 回(見込み {})", divisor, remainder, ups, expected));
            }
        }
    }

}  // namespace

int main() {
    CheckSettings();
    CheckAsleep();
    CheckCoarsenAndRestore();
    CheckOscillation();
    CheckKeyedDivide();
    if (failureCount == 0)
        Log(Channel::Sim, Level::Info, "cell_coarsen_control: OK");

    SingletonFinalizer::Finalize();
    return failureCount == 0 ? 0 : 1;
}
