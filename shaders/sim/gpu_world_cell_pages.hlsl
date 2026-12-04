// gpu_world_cell_pages.hlsl — 新しい世界(GpuWorld)がティックの初めにセルのページの器の段を回す時の、器の段の前後の段(T-1565・ADR-0607。
// 呼ぶ側は sim/gpu_world_cell_pages.cpp)。器の段そのものは sim/cell_page_store.hlsl(同じルート署名で呼ぶ)。
// 1 ティックの初め(単位 1 の刻みの前)の順:
//   CpsPushFlowQuiet → 器の段(8 つのパス)→ GwCellCoarsenControl(1 スレッド)→ GwCellPageClearRequests
//   - GwCellCoarsenControl: 器の段が断った数(疎なフィールドの CPS_H_SHORTAGE の増え)とセルのページの断った数(CC_W_PAGE_SHORTAGE。
//     ページの表の段が原子的に足す)を足して「取れない要求」とし、⑤ の制御を 1 回回す(common/cell_coarsen.hlsli。眠らせている時は計器だけ)。
//     計器をこのティックの要約(GW_SUMMARY_COARSEN_*)へ書く。CPU の参照は sim/cell_coarsen.cpp の CellCoarsenControl::Step。
//   - GwCellPageClearRequests: 要求の語を 0 に戻す(次のティックの要求は、法則の段がこの後に OR で書く)。
// ルート署名: u0 見出し + 密な並び・u1 置き場の束・u2 要求・u3 前置和の作業(ここまで cell_page_store.hlsl と同じ)・u4 制御・u5 このティックの要約。
// 浮動小数点は使わない(シミュのコード)。
#include "common/cell_coarsen.hlsli"
#include "common/cell_page_store.hlsli"
#include "common/gpu_world.hlsli"

cbuffer GwCellPageConstants : register(b0) {
    uint32_t poolPages;
    uint32_t fillSeed;  // cell_page_store.hlsl の CpsFill の種(ここでは使わない。並びを合わせるため)
    uint32_t tickLow;   // このティックの下 32 bit
    uint32_t padding;
};

RWStructuredBuffer<uint32_t> side : register(u0);
RWStructuredBuffer<uint32_t> bundle : register(u1);
RWStructuredBuffer<uint32_t> requests : register(u2);
RWStructuredBuffer<uint32_t> scan : register(u3);
RWStructuredBuffer<uint32_t> control : register(u4);
RWStructuredBuffer<uint32_t> summary : register(u5);  // このティックの要約(GW_SUMMARY_WORDS 語)

uint32_t StoreHeaderWord(uint32_t field, uint32_t word) {
    return bundle[bundle[CpsBundleStartAddress(field)] + word];
}

CcControlState LoadControlState() {
    CcControlState state;
    state.steps = (int32_t)control[CC_W_STEPS];
    state.hold = (int32_t)control[CC_W_HOLD];
    state.lastChange = (int32_t)control[CC_W_LAST_CHANGE];
    state.lastRestore = (int32_t)control[CC_W_LAST_RESTORE];
    state.lastCoarsen = (int32_t)control[CC_W_LAST_COARSEN];
    state.shortageTicks = control[CC_W_SHORTAGE_TICKS];
    state.lastShortage = (int32_t)control[CC_W_LAST_SHORTAGE];
    state.coarsenEvents = control[CC_W_COARSEN_EVENTS];
    state.restoreEvents = control[CC_W_RESTORE_EVENTS];
    state.oscillations = control[CC_W_OSCILLATIONS];
    state.cannot = control[CC_W_CANNOT];
    return state;
}

void StoreControlState(CcControlState state) {
    control[CC_W_STEPS] = (uint32_t)state.steps;
    control[CC_W_HOLD] = (uint32_t)state.hold;
    control[CC_W_LAST_CHANGE] = (uint32_t)state.lastChange;
    control[CC_W_LAST_RESTORE] = (uint32_t)state.lastRestore;
    control[CC_W_LAST_COARSEN] = (uint32_t)state.lastCoarsen;
    control[CC_W_SHORTAGE_TICKS] = state.shortageTicks;
    control[CC_W_LAST_SHORTAGE] = (uint32_t)state.lastShortage;
    control[CC_W_COARSEN_EVENTS] = state.coarsenEvents;
    control[CC_W_RESTORE_EVENTS] = state.restoreEvents;
    control[CC_W_OSCILLATIONS] = state.oscillations;
    control[CC_W_CANNOT] = state.cannot;
}

CcControlRules LoadControlRules() {
    CcControlRules rules;
    rules.holdTicks = (int32_t)control[CC_S_HOLD];
    rules.holdMaxTicks = (int32_t)control[CC_S_HOLD_MAX];
    rules.calmTicks = (int32_t)control[CC_S_CALM];
    rules.oscillationWindow = (int32_t)control[CC_S_OSCILLATION];
    rules.maxSteps = (int32_t)control[CC_S_MAX_STEPS];
    return rules;
}

// ⑤ の制御を回す(眠らせていない時だけ)。戻り値は CC_CHANGE_*
uint32_t RunControl(uint32_t shortage, bool fieldsFit) {
    CcControlState state = LoadControlState();
    const int32_t coarsenable = CcCoarsenableBoundary((int32_t)control[CC_W_RADIUS], (int32_t)control[CC_W_RADIUS + 1u],
                                                      (int32_t)control[CC_W_RADIUS + 2u]);
    const uint32_t top = state.steps > 0 ? control[CC_W_STACK + (uint32_t)state.steps - 1u] : 0u;
    const bool pagesFit = CcRestoreFits(control[CC_W_USED_PAGES] + control[CC_W_PREDICT + top], poolPages,
                                        control[CC_S_RESTORE_NUMERATOR], control[CC_S_RESTORE_DENOMINATOR]);
    const uint32_t change = CcControlDecide(state, LoadControlRules(), (int32_t)tickLow, shortage > 0u, coarsenable,
                                            pagesFit && fieldsFit);
    if (change == CC_CHANGE_COARSEN) {
        const uint32_t boundary = (uint32_t)coarsenable;
        control[CC_W_RADIUS + boundary] -= (uint32_t)CcBoundaryStepPages(boundary);
        control[CC_W_STACK + (uint32_t)state.steps - 1u] = boundary;
    } else if (change == CC_CHANGE_RESTORE) {
        control[CC_W_RADIUS + top] += (uint32_t)CcBoundaryStepPages(top);
    }

    StoreControlState(state);
    return change;
}

[numthreads(1, 1, 1)] void GwCellCoarsenControl() {
    // --- 取れない要求 = 疎なフィールドの断った数の増え + セルのページの断った数 ---
    uint32_t fieldShortage = 0u;
    bool fieldsFit = true;
    for (uint32_t field = 0u; field < CPS_FIELD_COUNT; ++field) {
        fieldShortage += StoreHeaderWord(field, CPS_H_SHORTAGE);
        const uint32_t used = StoreHeaderWord(field, CPS_H_TOP) - StoreHeaderWord(field, CPS_H_FREE_COUNT);
        fieldsFit = fieldsFit && CcRestoreFits(used, StoreHeaderWord(field, CPS_H_CAPACITY),
                                               control[CC_S_RESTORE_NUMERATOR], control[CC_S_RESTORE_DENOMINATOR]);
    }

    const uint32_t shortage = (fieldShortage - control[CC_W_FIELD_SHORTAGE_SEEN]) + control[CC_W_PAGE_SHORTAGE];
    control[CC_W_FIELD_SHORTAGE_SEEN] = fieldShortage;
    control[CC_W_PAGE_SHORTAGE] = 0u;
    control[CC_W_SHORTAGE] = shortage;
    control[CC_W_SHORTAGE_TOTAL] += shortage;

    // --- ⑤ の制御 → 計器を要約へ ---
    const uint32_t change = control[CC_S_ENABLED] != 0u ? RunControl(shortage, fieldsFit) : CC_CHANGE_NONE;
    control[CC_W_CHANGE] = change;
    summary[GW_SUMMARY_COARSEN_STEPS] = control[CC_W_STEPS];
    summary[GW_SUMMARY_PAGE_SHORTAGE] = shortage;
    summary[GW_SUMMARY_COARSEN_CHANGE] = change;
}

    [numthreads(64, 1, 1)] void GwCellPageClearRequests(uint32_t3 thread : SV_DispatchThreadID) {
    if (thread.x < poolPages)
        requests[thread.x] = 0u;
}
