// cell_coarsen.hlsli — C-6「器が尽きたらその場所のセルを粗くする」(D-725)の共通の部品(T-1565・ADR-0607)。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。使い手: 新しい世界(shaders/sim/gpu_world_cell_pages.hlsl・CPU の参照
// sim/cell_coarsen.cpp)・C-6 の試作(shaders/bench/cell_coarsen.hlsl・tests/cell_coarsen_order.h)。
//   1. ⑤ の制御 CcControlDecide(T-1488・T-1489 の試作の制御をそのまま共通にした): ページが取れなかったティックの次に、体から遠い輪の境を
//      1 段縮める(粗くする)。HOLD が経ち、戻した後の予測が上限の 85 % 以下なら 1 段戻す。戻してから窓の内にまた粗くした(行き来)ごとに
//      HOLD を倍にし、粗くしない時間が続けば元に戻す。輪の形(どの境を縮められるか・戻した時に増えるページの予測)は呼ぶ側が渡す
//      (試作の木と世界の輪で形が違うため)。
//   2. 輪の境(CcCoarsenableBoundary): 境 b = レベル b+1 のブロックを、体からの距離(ページの数)< radius[b] なら細かくする。
//      1 段 = レベル b+1 のブロック 1 つの幅(2^(b+1) ページ)。帯の幅がブロック 1 つを下回る所は縮めない(輪を飛ばさない = 2:1)。
//   3. 世界の制御の並び(CC_S_* = 作り手が決める値・CC_W_* = 状態と計器。GpuWorld が持つバッファ。セーブポイントに入る。E-4)。
//   4. 粗くする時の気体・温度の割り切れない余り(D-742・CcDivideKeyed): 決まった鍵の乱数で切り上げるかを決める
//      (平均で合う・同じ機械で同じ結果)。液体・押す物質は帳簿なので使わない(余りは帳簿へ。T-1488 の量の規則)。
// 浮動小数点は使わない(シミュのコード)。
#ifndef BICAMERAL_CELL_COARSEN_HLSLI
#define BICAMERAL_CELL_COARSEN_HLSLI

#include "fixed.hlsli"

#ifdef __cplusplus
#define CC_NAMESPACE_BEGIN              \
    namespace bicameral::cell_coarsen { \
        using namespace ::bicameral::fx;
#define CC_NAMESPACE_END }
#define CC_INOUT(type) type&
#else
#define CC_NAMESPACE_BEGIN
#define CC_NAMESPACE_END
#define CC_INOUT(type) inout type
#endif

CC_NAMESPACE_BEGIN

FX_CONST uint32_t CC_BOUNDARIES = 3;  // 輪の境の数(レベル 0〜3 の 4 段の輪)
FX_CONST uint32_t CC_STACK_MAX = 16;  // 粗くした段の積み重ねの上限

// --- 制御が 1 ティックに何をしたか(計器)---
FX_CONST uint32_t CC_CHANGE_NONE = 0;
FX_CONST uint32_t CC_CHANGE_COARSEN = 1;  // 1 段粗くした
FX_CONST uint32_t CC_CHANGE_RESTORE = 2;  // 1 段戻した
FX_CONST uint32_t CC_CHANGE_CANNOT = 3;   // 取れなかったが、もう粗くできない(一番粗い形か段の上限)

// --- 制御の状態(語の並びから読み書きする。整数の符号つきのティック)---
struct CcControlState {
    int32_t steps;        // 粗くした段の数(積み重ねの高さ)
    int32_t hold;         // 戻すまでの最短(ティック。行き来で倍になる)
    int32_t lastChange;   // 最後に粗くした / 戻したティック
    int32_t lastRestore;  // 最後に戻したティック(−1 = まだ無い)
    int32_t lastCoarsen;  // 最後に粗くしたティック

    // --- 計器(累計)---
    uint32_t shortageTicks;  // 取れない要求のあったティックの数
    int32_t lastShortage;    // 最後に取れなかったティック(−1 = まだ無い)
    uint32_t coarsenEvents;
    uint32_t restoreEvents;
    uint32_t oscillations;  // 行き来の回数
    uint32_t cannot;        // 取れなかったがもう粗くできなかった回数
};

// --- 作り手が決める制御の値(ティック)---
struct CcControlRules {
    int32_t holdTicks;          // 戻すまでの最短の初め(試作 120 = 2 s)
    int32_t holdMaxTicks;       // 行き来で倍にする上限(試作 1920 = 32 s)
    int32_t calmTicks;          // 粗くしない時間がこれだけ続けば HOLD を初めに戻す(試作 600 = 10 s)
    int32_t oscillationWindow;  // 戻してからこの内にまた粗くしたら行き来(試作 300 = 5 s)
    int32_t maxSteps;           // 粗くする段の上限(≤ CC_STACK_MAX)
};

// 境 b を 1 段縮める / 戻す幅(レベル 0 のページの数)= レベル b+1 のブロック 1 つ
FX_FN int32_t CcBoundaryStepPages(uint32_t boundary) {
    return (int32_t)(2u << boundary);
}

// 縮められる境(体から遠い順)。縮めた後も帯の幅がレベル b+1 のブロック 1 つ以上。無ければ −1
FX_FN int32_t CcCoarsenableBoundary(int32_t radius0, int32_t radius1, int32_t radius2) {
    if (radius2 - CcBoundaryStepPages(2u) >= radius1 + CcBoundaryStepPages(2u))
        return 2;
    if (radius1 - CcBoundaryStepPages(1u) >= radius0 + CcBoundaryStepPages(1u))
        return 1;
    if (radius0 - CcBoundaryStepPages(0u) >= CcBoundaryStepPages(0u))
        return 0;

    return -1;
}

// 戻した後の使用の予測が上限の numerator / denominator 以下か(試作は 17 / 20 = 85 %)
FX_FN bool CcRestoreFits(uint32_t predictedUsed, uint32_t capacity, uint32_t numerator, uint32_t denominator) {
    return predictedUsed * denominator <= capacity * numerator;
}

// ⑤ の制御の 1 ティック。shortage = このティックに取れない要求があった・coarsenable = 縮められる境(−1 = 無い)・
// restoreFits = 積み重ねの一番上の境を戻した後の予測が上限の内か(呼ぶ側が輪の形から)。
// 状態を進めて CC_CHANGE_* を返す。粗くした時は呼ぶ側が radius[coarsenable] を縮めて積み重ねの steps − 1 番に coarsenable を置き、
// 戻した時は積み重ねの steps 番(戻す前の一番上)の境の radius を広げる
FX_FN uint32_t CcControlDecide(CC_INOUT(CcControlState) state, FX_IN(CcControlRules) rules, int32_t now, bool shortage,
                               int32_t coarsenable, bool restoreFits) {
    uint32_t change = CC_CHANGE_NONE;
    if (shortage) {
        state.shortageTicks += 1u;
        state.lastShortage = now;
        if (coarsenable < 0 || state.steps >= rules.maxSteps) {
            state.cannot += 1u;
            change = CC_CHANGE_CANNOT;
        } else {
            state.steps += 1;
            state.coarsenEvents += 1u;
            if (state.lastRestore >= 0 && now - state.lastRestore <= rules.oscillationWindow) {
                state.oscillations += 1u;
                state.hold = state.hold * 2 < rules.holdMaxTicks ? state.hold * 2 : rules.holdMaxTicks;
            }

            state.lastCoarsen = now;
            state.lastChange = now;
            change = CC_CHANGE_COARSEN;
        }
    } else if (state.steps > 0 && now - state.lastChange >= state.hold && restoreFits) {
        state.steps -= 1;
        state.restoreEvents += 1u;
        state.lastRestore = now;
        state.lastChange = now;
        change = CC_CHANGE_RESTORE;
    }

    if (now - state.lastCoarsen >= rules.calmTicks)
        state.hold = rules.holdTicks;

    return change;
}

// ------------------------------------------------------------------------------------------------
// --- 世界の制御の並び(GpuWorld の 1 本のバッファ・CPU の参照 CellCoarsenControl の像。E-4)---
// ------------------------------------------------------------------------------------------------
// 作り手が決める値(作る時に CPU が書く。変わらない)
FX_CONST uint32_t CC_S_ENABLED = 0;  // 0 = 眠らせる(計器だけ数え、粗くしない)
FX_CONST uint32_t CC_S_HOLD = 1;
FX_CONST uint32_t CC_S_HOLD_MAX = 2;
FX_CONST uint32_t CC_S_CALM = 3;
FX_CONST uint32_t CC_S_OSCILLATION = 4;
FX_CONST uint32_t CC_S_MAX_STEPS = 5;
FX_CONST uint32_t CC_S_RESTORE_NUMERATOR = 6;
FX_CONST uint32_t CC_S_RESTORE_DENOMINATOR = 7;

// 状態(CcControlState の並び)
FX_CONST uint32_t CC_W_STEPS = 8;
FX_CONST uint32_t CC_W_HOLD = 9;
FX_CONST uint32_t CC_W_LAST_CHANGE = 10;
FX_CONST uint32_t CC_W_LAST_RESTORE = 11;
FX_CONST uint32_t CC_W_LAST_COARSEN = 12;
FX_CONST uint32_t CC_W_SHORTAGE_TICKS = 13;
FX_CONST uint32_t CC_W_LAST_SHORTAGE = 14;
FX_CONST uint32_t CC_W_COARSEN_EVENTS = 15;
FX_CONST uint32_t CC_W_RESTORE_EVENTS = 16;
FX_CONST uint32_t CC_W_OSCILLATIONS = 17;
FX_CONST uint32_t CC_W_CANNOT = 18;

// 1 ティックの計器と、ほかの段とのインターフェース
FX_CONST uint32_t CC_W_CHANGE = 19;               // このティックの CC_CHANGE_*
FX_CONST uint32_t CC_W_SHORTAGE = 20;             // このティックに断った要求の数(疎なフィールド + セルのページ)
FX_CONST uint32_t CC_W_SHORTAGE_TOTAL = 21;       // 断った要求の数の累計
FX_CONST uint32_t CC_W_FIELD_SHORTAGE_SEEN = 22;  // 前のティックまでに見た疎なフィールドの断った数(CPS_H_SHORTAGE の和)
// セルのページが取れなかった数: ページの表の段(液体・スリープ = T-1534・T-1535)が原子的に足す。制御が読んで 0 に戻す
FX_CONST uint32_t CC_W_PAGE_SHORTAGE = 23;
// 使っているセルのページの数: ページの表の段が書く(戻した後の予測に使う。書く段が無い間は 0)
FX_CONST uint32_t CC_W_USED_PAGES = 24;
FX_CONST uint32_t CC_W_RADIUS = 26;  // 輪の境の半径 × CC_BOUNDARIES(レベル 0 のページの数・チェビシェフ)
FX_CONST uint32_t
    CC_W_PREDICT = 29;              // 境 b を戻すと増えるページの予測 × CC_BOUNDARIES(ページの表の段が書く。無い間は 0)
FX_CONST uint32_t CC_W_STACK = 32;  // 粗くした境の積み重ね × CC_STACK_MAX
FX_CONST uint32_t CC_WORDS = CC_W_STACK + CC_STACK_MAX;  // 48 語 = 192 B

// ------------------------------------------------------------------------------------------------
// --- 粗くする時の割り切れない余り(D-742)---
// ------------------------------------------------------------------------------------------------
// 鍵の混ぜ方(32 bit の最後の混ぜ。下の bit まで散る)
FX_FN uint32_t CcKeyHash(uint32_t key) {
    uint32_t h = key;
    h ^= h >> 16u;
    h *= 0x7FEB352Du;
    h ^= h >> 15u;
    h *= 0x846CA68Bu;
    h ^= h >> 16u;
    return h;
}

// 粗くする時の鍵: ティック・場所(粗い側のセルの通し番号)・何の量か(物質の枠・温度)
FX_FN uint32_t CcCoarsenKey(uint32_t tickLow, uint32_t place, uint32_t channel) {
    return CcKeyHash(tickLow * 0x9E3779B1u ^ CcKeyHash(place ^ (channel * 0x85EBCA77u)));
}

// sum ÷ 2^shift の整数: 余り r(0 ≤ r < 2^shift)の時、鍵の乱数の下 shift bit が r より小さければ切り上げる
// (切り上げの確率 = r / 2^shift = 平均で合う)。shift = 3(子 8 つ → 親)・9(512 セル → 一様)
FX_FN uint32_t CcDivideKeyed(uint32_t sum, uint32_t shift, uint32_t key) {
    const uint32_t mask = (1u << shift) - 1u;
    const uint32_t remainder = sum & mask;
    const uint32_t up = (CcKeyHash(key) & mask) < remainder ? 1u : 0u;
    return (sum >> shift) + up;
}

CC_NAMESPACE_END

#endif  // BICAMERAL_CELL_COARSEN_HLSLI
