// cell_coarsen.cpp — C-6 の世界の制御の CPU の参照(T-1565・ADR-0607)。並びと式は shaders/common/cell_coarsen.hlsli・
// GPU の段は shaders/sim/gpu_world_cell_pages.hlsl の GwCellCoarsenControl(同じ順で同じ像を書き換える)。
#include "sim/cell_coarsen.h"

#include "sim/cell_page_store.h"

namespace bicameral::sim {

    using namespace cell_coarsen;

    namespace {

        int32_t AsTick(uint32_t word) {
            return static_cast<int32_t>(word);
        }
        uint32_t AsWord(int32_t value) {
            return static_cast<uint32_t>(value);
        }

        CcControlState LoadState(const std::vector<uint32_t>& words) {
            return {.steps = AsTick(words[CC_W_STEPS]),
                    .hold = AsTick(words[CC_W_HOLD]),
                    .lastChange = AsTick(words[CC_W_LAST_CHANGE]),
                    .lastRestore = AsTick(words[CC_W_LAST_RESTORE]),
                    .lastCoarsen = AsTick(words[CC_W_LAST_COARSEN]),
                    .shortageTicks = words[CC_W_SHORTAGE_TICKS],
                    .lastShortage = AsTick(words[CC_W_LAST_SHORTAGE]),
                    .coarsenEvents = words[CC_W_COARSEN_EVENTS],
                    .restoreEvents = words[CC_W_RESTORE_EVENTS],
                    .oscillations = words[CC_W_OSCILLATIONS],
                    .cannot = words[CC_W_CANNOT]};
        }

        void StoreState(std::vector<uint32_t>& words, const CcControlState& state) {
            words[CC_W_STEPS] = AsWord(state.steps);
            words[CC_W_HOLD] = AsWord(state.hold);
            words[CC_W_LAST_CHANGE] = AsWord(state.lastChange);
            words[CC_W_LAST_RESTORE] = AsWord(state.lastRestore);
            words[CC_W_LAST_COARSEN] = AsWord(state.lastCoarsen);
            words[CC_W_SHORTAGE_TICKS] = state.shortageTicks;
            words[CC_W_LAST_SHORTAGE] = AsWord(state.lastShortage);
            words[CC_W_COARSEN_EVENTS] = state.coarsenEvents;
            words[CC_W_RESTORE_EVENTS] = state.restoreEvents;
            words[CC_W_OSCILLATIONS] = state.oscillations;
            words[CC_W_CANNOT] = state.cannot;
        }

        CcControlRules LoadRules(const std::vector<uint32_t>& words) {
            return {.holdTicks = AsTick(words[CC_S_HOLD]),
                    .holdMaxTicks = AsTick(words[CC_S_HOLD_MAX]),
                    .calmTicks = AsTick(words[CC_S_CALM]),
                    .oscillationWindow = AsTick(words[CC_S_OSCILLATION]),
                    .maxSteps = AsTick(words[CC_S_MAX_STEPS])};
        }

    }  // namespace

    std::vector<uint32_t> MakeCellCoarsenImage(const CellCoarsenSettings& settings) {
        constexpr uint32_t TICK_LIMIT = 0x40000000u;  // 符号つきのティックの引き算が溢れない大きさ
        const bool fits = settings.maxSteps <= CC_STACK_MAX && settings.holdMaxTicks < TICK_LIMIT &&
                          settings.holdTicks <= settings.holdMaxTicks && settings.calmTicks < TICK_LIMIT &&
                          settings.oscillationWindowTicks < TICK_LIMIT && settings.restoreDenominator > 0 &&
                          settings.restoreNumerator <= settings.restoreDenominator &&
                          settings.restoreDenominator <= 1024;
        if (!fits)
            return {};

        std::vector<uint32_t> words(CC_WORDS, 0);
        words[CC_S_ENABLED] = settings.enabled ? 1u : 0u;
        words[CC_S_HOLD] = settings.holdTicks;
        words[CC_S_HOLD_MAX] = settings.holdMaxTicks;
        words[CC_S_CALM] = settings.calmTicks;
        words[CC_S_OSCILLATION] = settings.oscillationWindowTicks;
        words[CC_S_MAX_STEPS] = settings.maxSteps;
        words[CC_S_RESTORE_NUMERATOR] = settings.restoreNumerator;
        words[CC_S_RESTORE_DENOMINATOR] = settings.restoreDenominator;

        // 状態の初め: 粗くした段 0・HOLD は初め・まだ戻していない / 取れなかったことが無い
        words[CC_W_HOLD] = settings.holdTicks;
        words[CC_W_LAST_RESTORE] = AsWord(-1);
        words[CC_W_LAST_SHORTAGE] = AsWord(-1);
        for (uint32_t boundary = 0; boundary < CC_BOUNDARIES; ++boundary) {
            if (settings.initialRadiusPages[boundary] >= TICK_LIMIT)
                return {};

            words[CC_W_RADIUS + boundary] = settings.initialRadiusPages[boundary];
        }

        return words;
    }

    CellCoarsenControl::CellCoarsenControl(const CellCoarsenSettings& settings)
        : m_words(MakeCellCoarsenImage(settings)) {}

    // --- 1 ティック(GwCellCoarsenControl と同じ順)---
    CellCoarsenTick CellCoarsenControl::Step(uint64_t tick, const CellPageStore& store) {
        std::vector<uint32_t>& w = m_words;

        // --- 取れない要求 = 疎なフィールドの断った数の増え + セルのページの断った数 ---
        uint32_t fieldShortage = 0;
        bool fieldsFit = true;
        for (uint32_t field = 0; field < cell_page::CPS_FIELD_COUNT; ++field) {
            fieldShortage += store.HeaderWord(field, cell_page::CPS_H_SHORTAGE);
            const uint32_t used = store.HeaderWord(field, cell_page::CPS_H_TOP) -
                                  store.HeaderWord(field, cell_page::CPS_H_FREE_COUNT);
            fieldsFit = fieldsFit && CcRestoreFits(used, store.HeaderWord(field, cell_page::CPS_H_CAPACITY),
                                                   w[CC_S_RESTORE_NUMERATOR], w[CC_S_RESTORE_DENOMINATOR]);
        }

        const uint32_t shortage = (fieldShortage - w[CC_W_FIELD_SHORTAGE_SEEN]) + w[CC_W_PAGE_SHORTAGE];
        w[CC_W_FIELD_SHORTAGE_SEEN] = fieldShortage;
        w[CC_W_PAGE_SHORTAGE] = 0;
        w[CC_W_SHORTAGE] = shortage;
        w[CC_W_SHORTAGE_TOTAL] += shortage;

        // --- ⑤ の制御(眠らせている時は回さない)---
        uint32_t change = CC_CHANGE_NONE;
        if (w[CC_S_ENABLED] != 0) {
            CcControlState state = LoadState(w);
            const int32_t coarsenable = CcCoarsenableBoundary(AsTick(w[CC_W_RADIUS]), AsTick(w[CC_W_RADIUS + 1]),
                                                              AsTick(w[CC_W_RADIUS + 2]));
            const uint32_t top = state.steps > 0 ? w[CC_W_STACK + AsWord(state.steps) - 1] : 0;
            const bool pagesFit = CcRestoreFits(w[CC_W_USED_PAGES] + w[CC_W_PREDICT + top], store.PoolPages(),
                                                w[CC_S_RESTORE_NUMERATOR], w[CC_S_RESTORE_DENOMINATOR]);
            change = CcControlDecide(state, LoadRules(w), static_cast<int32_t>(static_cast<uint32_t>(tick)),
                                     shortage > 0, coarsenable, pagesFit && fieldsFit);
            if (change == CC_CHANGE_COARSEN) {
                const auto boundary = AsWord(coarsenable);
                w[CC_W_RADIUS + boundary] -= AsWord(CcBoundaryStepPages(boundary));
                w[CC_W_STACK + AsWord(state.steps) - 1] = boundary;
            } else if (change == CC_CHANGE_RESTORE) {
                w[CC_W_RADIUS + top] += AsWord(CcBoundaryStepPages(top));
            }

            StoreState(w, state);
        }

        w[CC_W_CHANGE] = change;
        return {.steps = w[CC_W_STEPS], .shortage = shortage, .change = change};
    }

}  // namespace bicameral::sim
