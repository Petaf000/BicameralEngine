// cell_page_store.hlsli — 新しいセルのページ(8³・48 B の面の SoA)の器のうち、ページの見出しと見出しの隣の密な並び、
// 疎なフィールドの置き場の並び(T-1539・ADR-0593・docs/inbox/design-foundation-gaps.md §3 の 2・3 = 司令塔の一旦の決定)。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。CPU の参照は sim/cell_page_store.h(同じ並びの uint32 の像を書き換える)、
// GPU は shaders/sim/cell_page_store.hlsl(取る・返す・ページを返す を前置和の共通の部品 page_scan.hlsli で並べて回す段。T-1540)。中身の式(液体のコア・スリープ)はここに無い。
//
// ページの見出し + 密な並び(ページのプールの番号 page で引く。ページ 1 つ = CP_SIDE_WORDS 語 = 620 B。スリープしたページも持つ):
//   [見出し 8 語: CP_H_*(C-5 の試作 SL_H_* と同じ意味)]
//   [面の凍った流れ F0 6 面 × 12 語][預かり 6 面 × 12 語][枠の対応 u8 × 8 = 2 語][気体の p' の基準 1 語(D-768・T-1652)]
//   面の 12 語 = 枠 0〜7 の物質の量(i32)・熱(Q8 の 1/16 K)・液体の体積・液体の運ぶ熱・空き(CP_FACE_*)。
//   F0 と預かりの中身(式)は C-5(T-1470・T-1471)のまま、ここは置き場だけ。枠の対応 = 面の 12 語の枠 k がどの物質 ID か(0 = 空き。B-4)。
//
// 疎なフィールドの置き場(フィールド 1 つ = uint32 の並び。ページのプールの大きさ poolPages・フィールドのページの容量 capacity・
// フィールドのページ 1 枚の語の数 pageWords。今の欄の置き場 multires_field_pages.hlsli と同じ形を、64bit の値ではなく語の塊にしたもの):
//   [頭 CPS_HEADER_WORDS 語(CPS_H_*)]
//   [pageOf: セルのページ → フィールドのページ(CPS_NO_PAGE = 無い = 全部 0 と読む)× poolPages]
//   [空きのスタック × capacity(上 = 空きの数 − 1 から取る)]
//   [フィールドのページ × capacity × pageWords]
// 置き場の束(GPU の 1 本のバッファ・CPU の像): [フィールドの数 N][置き場の始まりの語 × N][置き場 × N]。
//
// 取る順(CPU と GPU で同じ。今の欄の置き場の決まり ADR-0500 の 3 (a)・ADR-0532 と同じ): 1 つの段の要求をセルのページの番号の順に並べ、
// k 番目は空きのスタックの上から k 番目(k < 空きの数)、それより後は使った高さ + (k − 空きの数)。取れる数 = 容量 − 使っている数。
// 取れない要求は数えて(CPS_H_SHORTAGE)断る(D-468: 遅れずに断る。ページの取り出しの上限は C-6 が粗くして収める)。
// 返すのはセルのページの番号の順にスタックへ積む。新しく取ったフィールドのページは全部 0 にしてから渡す(返した時の中身を残さない)。
#ifndef BICAMERAL_CELL_PAGE_STORE_HLSLI
#define BICAMERAL_CELL_PAGE_STORE_HLSLI

#include "fixed.hlsli"
#include "page_scan.hlsli"

#ifdef __cplusplus
#define CP_NAMESPACE_BEGIN               \
    namespace bicameral::cell_page {     \
        using namespace ::bicameral::fx; \
        using namespace ::bicameral::page_scan;
#define CP_NAMESPACE_END }
#else
#define CP_NAMESPACE_BEGIN
#define CP_NAMESPACE_END
#endif

CP_NAMESPACE_BEGIN

FX_CONST uint32_t CP_PAGE_CELLS = 512;      // 8³
FX_CONST uint32_t CP_PAGE_FACE_CELLS = 64;  // ページの 1 面のセル(8²)

// --- ページの見出し(語)---
FX_CONST uint32_t CP_H_FLAGS = 0;         // CP_FLAG_*
FX_CONST uint32_t CP_H_QUIET = 1;         // 静かなティックの数
FX_CONST uint32_t CP_H_CHANGE = 2;        // 前の ④ の変わった量の最大
FX_CONST uint32_t CP_H_WAKE = 3;          // ウェイクの要求(原子的な OR)
FX_CONST uint32_t CP_H_SUN = 4;           // 日の熱をどこまで当てたか(D-729)
FX_CONST uint32_t CP_H_FIRST_CHANGE = 5;  // 計器: 最初に変わったティック
FX_CONST uint32_t CP_H_FIRST_WAKE = 6;    // 計器: 最初に起きたティック
FX_CONST uint32_t CP_H_SLEEP_TICK = 7;    // スリープした最初のティック(F0 をまとめて当てる)
FX_CONST uint32_t CP_HEADER_WORDS = 8;    // 32 B

FX_CONST uint32_t CP_FLAG_IN_USE = 1u;  // プールから取られている(器が立てる・返すと 0)
FX_CONST uint32_t CP_FLAG_ASLEEP = 2u;  // スリープ(C-5 が立てる。器は中身を変えない = スリープしたページも全部を持つ)
FX_CONST uint32_t CP_FLAG_JUST_WOKE = 4u;  // 起きたばかり(C-5)
FX_CONST uint32_t CP_FLAG_SUNLIT = 8u;     // 日の当たるセルがある(C-5・T-1471)
FX_CONST uint32_t
    CP_FLAG_WRITTEN = 16u;  // 前のセーブポイントの後に書いた(T-1512 の案 C の置き場。立てるのは当てるパス = 後)
// 時間幅の窓の途中 = このティックにステップしない(T-1622・ADR-0632。隣からはスリープしたページと同じに見える = 凍った隣・預かり)
FX_CONST uint32_t CP_FLAG_WAITING = 32u;

// --- 時間幅と位相(CP_H_FLAGS の上の bit。T-1622・ADR-0632・D-765)---
// ページは時間幅 2^k ティックの窓の終わり((ティック + 位相) mod 2^k = 2^k − 1)のティックに、窓の分だけ進む。
// 位相 = 位相の種 mod 2^k(種はページの位置から使う段が決める)。k の上限・決め方は使う段の値(液体は液体の段)。
// このティックに進む幅(ティック)は窓の決めが書き、各パスが読む(0 = ステップしない)
FX_CONST uint32_t CP_STEP_LOG2_SHIFT = 8;  // k(3 bit)
FX_CONST uint32_t CP_STEP_LOG2_MASK = 7u;
FX_CONST uint32_t CP_STEP_TICKS_SHIFT = 12;  // このティックに進む幅(4 bit。1〜8)
FX_CONST uint32_t CP_STEP_TICKS_MASK = 15u;
FX_CONST uint32_t CP_STEP_PHASE_SHIFT = 16;  // 位相の種(8 bit)
FX_CONST uint32_t CP_STEP_PHASE_MASK = 255u;

// --- ウェイクの要求(CP_H_WAKE の bit。原子的な OR。C-5 の試作 SL_WAKE_* と同じ値。T-1535 2 本目で器へ寄せた)---
FX_CONST uint32_t CP_WAKE_NEIGHBOR = 1u;  // 起きた隣が計算した境の面の速さが凍った値から εu を超えて変わった
FX_CONST uint32_t CP_WAKE_DEPOSIT = 2u;   // 預かりに入った(閾値は C-5 / 液体の起きる段)
FX_CONST uint32_t CP_WAKE_COMMAND = 4u;   // 外からの書き込み(コマンド)
FX_CONST uint32_t CP_WAKE_PERIODIC = 8u;  // 定期の見回り
FX_CONST uint32_t CP_WAKE_FORCED = 16u;   // 起こしたままにする所(試験・計器)
FX_CONST uint32_t CP_WAKE_SUN = 32u;      // 溜めた日の熱が預かりの閾値を超えた(D-729。T-1471)

FX_FN uint32_t CpStepLog2(uint32_t flags) {
    return (flags >> CP_STEP_LOG2_SHIFT) & CP_STEP_LOG2_MASK;
}

FX_FN uint32_t CpStepTicks(uint32_t flags) {
    return (flags >> CP_STEP_TICKS_SHIFT) & CP_STEP_TICKS_MASK;
}

FX_FN uint32_t CpStepPhase(uint32_t flags) {
    return (flags >> CP_STEP_PHASE_SHIFT) & CP_STEP_PHASE_MASK;
}

// 見出しの印の語 flags の時間幅・進む幅・位相の種を置き換える
FX_FN uint32_t CpWithStep(uint32_t flags, uint32_t exponent, uint32_t ticks, uint32_t phase) {
    const uint32_t mask = (CP_STEP_LOG2_MASK << CP_STEP_LOG2_SHIFT) | (CP_STEP_TICKS_MASK << CP_STEP_TICKS_SHIFT) |
                          (CP_STEP_PHASE_MASK << CP_STEP_PHASE_SHIFT);
    return (flags & ~mask) | (exponent << CP_STEP_LOG2_SHIFT) | (ticks << CP_STEP_TICKS_SHIFT) |
           (phase << CP_STEP_PHASE_SHIFT);
}

// 時間幅 2^exponent の窓の中の位置(0〜2^exponent − 1。窓の終わり = 2^exponent − 1 = このティックに進む)
FX_FN uint32_t CpStepWindowPosition(uint32_t tick, uint32_t exponent, uint32_t phase) {
    return (tick + phase) & ((1u << exponent) - 1u);
}

// tick に進んだ後の時間幅: 目標 target 以下で、次の窓が今の終わりに続く(tick + 1 + 位相 が 2^k で割り切れる)いちばん大きい k。
// 細かくする向きはいつも選べ、粗くする向きは窓の揃うティックまで待つ(ADR-0632 の 1・4)
FX_FN uint32_t CpNextStepLog2(uint32_t tick, uint32_t target, uint32_t phase) {
    uint32_t exponent = 0;
    for (uint32_t k = 1; k <= CP_STEP_LOG2_MASK; ++k) {
        if (k <= target && ((tick + 1u + phase) & ((1u << k) - 1u)) == 0u)
            exponent = k;
    }

    return exponent;
}

// --- 面の 12 語(F0・預かり)---
FX_CONST uint32_t CP_FACE_SLOTS = 8;         // 0〜7 = 枠 k の物質の量(枠の対応で物質 ID)
FX_CONST uint32_t CP_FACE_HEAT = 8;          // 熱(Q8 の 1/16 K。面の 64 セルの和)
FX_CONST uint32_t CP_FACE_LIQUID = 9;        // 液体の体積(T-1535)
FX_CONST uint32_t CP_FACE_LIQUID_HEAT = 10;  // 液体の運ぶ熱(T-1535)
FX_CONST uint32_t CP_FACE_WORDS = 12;
FX_CONST uint32_t CP_FACES = 6;  // + x・+ y・+ z・− x・− y・− z

// --- 見出しの隣の密な並び(語。ページの始まりから)---
FX_CONST uint32_t CP_SIDE_FROZEN = CP_HEADER_WORDS;                               // 面の凍った流れ F0
FX_CONST uint32_t CP_SIDE_DEPOSIT = CP_SIDE_FROZEN + CP_FACES * CP_FACE_WORDS;    // 預かり
FX_CONST uint32_t CP_SIDE_SLOT_MAP = CP_SIDE_DEPOSIT + CP_FACES * CP_FACE_WORDS;  // 枠の対応 u8 × 8
// 気体の圧のずれ p' の基準(int32 の Q10。面 D の p' はこの値からのずれを f16 に詰める = ADR-0644 の 3・soft_air.hlsli の
// SaPagePressureBits)。小刻みの初めのページの最初のセルの p'(D-768 = 見出しの隣の密な並びに 1 語・見出しは 8 語のまま。T-1652)
FX_CONST uint32_t CP_SIDE_GAS_PRESSURE_BASE = CP_SIDE_SLOT_MAP + 2;
FX_CONST uint32_t CP_SIDE_WORDS = CP_SIDE_GAS_PRESSURE_BASE + 1;  // 155 語 = 620 B

FX_FN uint32_t CpSideWord(uint32_t page, uint32_t word) {
    return page * CP_SIDE_WORDS + word;
}

FX_FN uint32_t CpFrozenWord(uint32_t page, uint32_t face, uint32_t item) {
    return CpSideWord(page, CP_SIDE_FROZEN + face * CP_FACE_WORDS + item);
}

FX_FN uint32_t CpDepositWord(uint32_t page, uint32_t face, uint32_t item) {
    return CpSideWord(page, CP_SIDE_DEPOSIT + face * CP_FACE_WORDS + item);
}

// 枠の対応の語(枠 k は語 k / 4 の (k % 4) × 8 bit から)
FX_FN uint32_t CpSlotMapWord(uint32_t page, uint32_t slot) {
    return CpSideWord(page, CP_SIDE_SLOT_MAP + (slot >> 2u));
}

FX_FN uint32_t CpSlotMapShift(uint32_t slot) {
    return (slot & 3u) * 8u;
}

// --- 疎なフィールドの登録(B-1・B-2・A-3。design-foundation-gaps §2)---
// 足す時はここに 1 行と CpsFieldPageWords の 1 行。値の型と単位は使う段の約束(器は語の塊として扱う)。
FX_CONST uint32_t
    CPS_FIELD_BOUNDARY_FRACTION = 0;  // B-1 境目の端数: 細かい隣を持つ粗いページだけ。セル × 8 枠 × u16(ADR-0590)
FX_CONST uint32_t CPS_FIELD_MINUS_FACE_SPEED = 1;  // B-2 − 側の境目の面の速さ: − 側に粗い隣を持つ細かいページだけ。
                                                   // 3 面 × 64 セル × (気体 f16 + 液体 f16)(design-cells §6.2 の「新」)
FX_CONST uint32_t CPS_FIELD_PUSH_FLOW = 2;         // A-3 押す物質の流れ: 流れが 0 でない(動いている)ページだけ(D-741)。
// セル × (速さ 16 bit × 3 + 印 u16)。並びと持つ / 返すの決まりは下の「押す物質の流れ」
FX_CONST uint32_t CPS_FIELD_COUNT = 3;

// --- 押す物質の流れ(A-3・D-741・T-1561)---
// セル c の 2 語: 語 2c = 速さ x(下 16 bit)| 速さ y(上 16 bit)・語 2c + 1 = 速さ z(下 16 bit)| 印(上 16 bit)。
// 速さの 16 bit の型と単位・印の意味は流れの式の約束(式は未 = 土台に足りないもの。T-1561 のチケットの【エンジン】の問いの下書き)。
// 器と「止まった」の判定は速さのビットだけを見る: 3 つの速さが全部 0 のビット = 止まっている(印は見ない)。
// 書く側は止まった速さを 0 のビットで書く(f16 にするなら −0 = 0x8000 を書かない)。
// 持つ / 返す(1 ティックの初め。どちらも要求の語に足すだけで、当てるのは器の段):
//   1. 止まったページに返す要求を足す(GPU: cell_page_store.hlsl の CpsPushFlowQuiet・CPU: CellPageStore::AddPushFlowReleases)。
//      スリープしたページ(CP_FLAG_ASLEEP)は見ない(器はスリープしたページの中身を変えない。止まった流れは眠る前のティックで返る)。
//   2. 動き始めるページに取る要求を足す(流れの式の側 = 未)→ 器の段 → 流れの式が書く。
//   取れない要求は断って数える(CPS_H_SHORTAGE)。GpuWorld の C-6 の制御が増えを読み、次のティックに輪を粗くする(D-725・T-1565。common/cell_coarsen.hlsli)。
FX_CONST uint32_t CPS_PUSH_FLOW_CELL_WORDS = 2;

FX_FN uint32_t CpsPushFlowWord(uint32_t cell, uint32_t item) {
    return cell * CPS_PUSH_FLOW_CELL_WORDS + item;
}

// セルの 2 語の速さのビット(0 = 止まっている)
FX_FN uint32_t CpsPushFlowSpeedBits(uint32_t first, uint32_t second) {
    return first | (second & 0xFFFFu);
}

FX_FN uint32_t CpsFieldPageWords(uint32_t field) {
    if (field == CPS_FIELD_BOUNDARY_FRACTION)
        return CP_PAGE_CELLS * 8u / 2u;  // 2048 語 = 8 KB
    if (field == CPS_FIELD_MINUS_FACE_SPEED)
        return 3u * CP_PAGE_FACE_CELLS;  // 192 語 = 768 B
    if (field == CPS_FIELD_PUSH_FLOW)
        return CP_PAGE_CELLS * CPS_PUSH_FLOW_CELL_WORDS;  // 1024 語 = 4 KB

    return 0;
}

// --- 疎なフィールドの置き場の頭(語)---
FX_CONST uint32_t CPS_H_POOL_PAGES = 0;  // セルのページのプールの大きさ
FX_CONST uint32_t CPS_H_CAPACITY = 1;    // フィールドのページの容量
FX_CONST uint32_t CPS_H_PAGE_WORDS = 2;  // フィールドのページ 1 枚の語の数
FX_CONST uint32_t CPS_H_FREE_COUNT = 3;  // 空きの数
FX_CONST uint32_t CPS_H_TOP = 4;         // 使った高さ
FX_CONST uint32_t CPS_H_TAKEN = 5;       // 計器: 取った数(累計)
FX_CONST uint32_t CPS_H_SHORTAGE = 6;    // 計器: 容量が尽きて断った要求の数(累計)
FX_CONST uint32_t CPS_H_RELEASED = 7;    // 計器: 返した数(累計)
FX_CONST uint32_t CPS_HEADER_WORDS = 8;

FX_CONST uint32_t CPS_NO_PAGE = 0xFFFFFFFFu;

FX_FN uint32_t CpsPageOfAddress(uint32_t cellPage) {
    return CPS_HEADER_WORDS + cellPage;
}

FX_FN uint32_t CpsFreeAddress(uint32_t poolPages, uint32_t position) {
    return CPS_HEADER_WORDS + poolPages + position;
}

FX_FN uint32_t CpsDataAddress(uint32_t poolPages, uint32_t capacity, uint32_t pageWords, uint32_t fieldPage,
                              uint32_t word) {
    return CPS_HEADER_WORDS + poolPages + capacity + fieldPage * pageWords + word;
}

FX_FN uint32_t CpsStoreWords(uint32_t poolPages, uint32_t capacity, uint32_t pageWords) {
    return CPS_HEADER_WORDS + poolPages + capacity + capacity * pageWords;
}

// 置き場の束: [N][始まり × N][置き場 × N]
FX_FN uint32_t CpsBundleStartAddress(uint32_t field) {
    return 1u + field;
}

FX_FN uint32_t CpsBundleHeadWords(uint32_t fieldCount) {
    return 1u + fieldCount;
}

// 要求 k 番目(セルのページの番号の順)が取るフィールドのページ: 空きのスタックの上から k 番目(k < 空きの数)か、使った高さ + (k − 空きの数)。
// fromFree のときは空きのスタックの位置 freeCount − 1 − k を読む(呼ぶ側)。取れる数 = 容量 − (高さ − 空きの数)
FX_FN uint32_t CpsTakeRoom(uint32_t capacity, uint32_t freeCount, uint32_t top) {
    const uint32_t used = top - freeCount;
    return used < capacity ? capacity - used : 0u;
}

// --- 要求の語(セルのページごと。1 つの段の要求。器の段が読む)---
FX_CONST uint32_t CPS_REQUEST_TAKE_SHIFT = 0;     // bit f = フィールド f を取る(持っていれば何もしない)
FX_CONST uint32_t CPS_REQUEST_RELEASE_SHIFT = 8;  // bit 8 + f = フィールド f を返す(持っていなければ何もしない)
FX_CONST uint32_t CPS_REQUEST_FREE_PAGE = 1u
                                          << 16;  // セルのページを返す: 全部のフィールドを返し、見出しと密な並びを 0 に
FX_CONST uint32_t
    CPS_REQUEST_USE_PAGE = 1u << 17;  // セルのページを使い始める: 見出しを CP_FLAG_IN_USE に・密な並びを 0 に

// --- 並べて回す段の前置和の作業の並び(T-1540・ADR-0601。GPU の段の中だけで使う。セーブポイントに入れない)---
// フィールドごと: [合計など CPS_SCAN_HEAD_WORDS 語][グループの和 × グループ][グループの始まり × グループ][グループの中の順位 × poolPages]
// 返す段と取る段で同じ並びを使い回す(返す段の値は取る段の前置和の前に使い終わる)。
FX_CONST uint32_t CPS_SCAN_REQUESTS = 0;  // 要求の合計
FX_CONST uint32_t CPS_SCAN_FREE = 1;      // 段の前の空きの数
FX_CONST uint32_t CPS_SCAN_TOP = 2;       // 段の前の使った高さ(取る段)
FX_CONST uint32_t CPS_SCAN_GRANTED = 3;   // 配った数(取る段)
FX_CONST uint32_t CPS_SCAN_HEAD_WORDS = 4;
FX_CONST uint32_t
    CPS_CLEAR_GROUPS = 256;  // 取ったページを 0 にする段のグループの数(配った順位をこの数ずつ飛ばして回す)

FX_FN uint32_t CpsScanFieldWords(uint32_t poolPages) {
    return CPS_SCAN_HEAD_WORDS + 2u * PsGroupCount(poolPages) + poolPages;
}

FX_FN uint32_t CpsScanWords(uint32_t poolPages) {
    return CPS_FIELD_COUNT * CpsScanFieldWords(poolPages);
}

FX_FN uint32_t CpsScanHeadAddress(uint32_t poolPages, uint32_t field, uint32_t word) {
    return field * CpsScanFieldWords(poolPages) + word;
}

FX_FN uint32_t CpsScanGroupSumAddress(uint32_t poolPages, uint32_t field, uint32_t group) {
    return CpsScanHeadAddress(poolPages, field, CPS_SCAN_HEAD_WORDS + group);
}

FX_FN uint32_t CpsScanGroupStartAddress(uint32_t poolPages, uint32_t field, uint32_t group) {
    return CpsScanHeadAddress(poolPages, field, CPS_SCAN_HEAD_WORDS + PsGroupCount(poolPages) + group);
}

FX_FN uint32_t CpsScanRankAddress(uint32_t poolPages, uint32_t field, uint32_t cellPage) {
    return CpsScanHeadAddress(poolPages, field, CPS_SCAN_HEAD_WORDS + 2u * PsGroupCount(poolPages) + cellPage);
}

// 試験の書く段(CpsFill)と CPU の写しが同じ値を書くための値(決まった混ぜ方)
FX_FN uint32_t CpsFillValue(uint32_t seed, uint32_t cellPage, uint32_t word, uint32_t field) {
    uint32_t h = seed ^ (cellPage * 0x9E3779B1u) ^ (word * 0x85EBCA77u) ^ (field * 0xC2B2AE3Du);
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    return h;
}

// 試験の書く段のフィールドの値。押す物質の流れは止まる / 動くを混ぜる: ページの 2/8 は止まっている(速さ 0・印だけ)、
// 1/8 は最後のセルの z だけ動く(速さ 1)、残りは混ぜた値(CpsPushFlowQuiet と AddPushFlowReleases の返す要求を GPU と CPU で比べるため)
FX_FN uint32_t CpsFillFieldValue(uint32_t seed, uint32_t cellPage, uint32_t word, uint32_t field) {
    const uint32_t value = CpsFillValue(seed, cellPage, word, field);
    if (field != CPS_FIELD_PUSH_FLOW)
        return value;

    const uint32_t kind = CpsFillValue(seed, cellPage, 0xFFFFu, field) % 8u;
    if (kind >= 3u)
        return value;

    const uint32_t mark = (word & 1u) != 0u ? (value & 0xFFFF0000u) : 0u;
    const bool lastZ = word == CpsPushFlowWord(CP_PAGE_CELLS - 1u, 1u);
    return kind == 2u && lastZ ? mark | 1u : mark;
}

CP_NAMESPACE_END

#endif  // BICAMERAL_CELL_PAGE_STORE_HLSLI
