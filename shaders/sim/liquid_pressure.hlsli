// liquid_pressure.hlsli — 液体の陰解法の圧力(C3)をセルのページ(8³・48 B の面の SoA)の上で解く式(T-1476・T-1454 §1〜§5・D-728)。
// データ: 読みのページ(面 A 物質 ID・B 量・C 温度 + 液体の P の暖めた始まり・E 液体の面の速さ)→ 書きのページ。
// 解きのスクラッチ(係数・x r d z q・面の速さ f32・移す前の量)はページのプールの番号で引く(ティックごと・セーブしない)。
// 入口は liquid_pressure.hlsl。呼ぶ順は tests/gpu_liquid_pages_test.cpp の RecordTick。
//
// float_check の例外(ADR-0567 案 A・Proposed): このファイルと liquid_pressure.hlsl の 2 つだけが浮動小数点を書ける
// (shaders/CMakeLists.txt の BICAMERAL_FLOAT_ALLOWED)。量は整数のまま厳密: 浮動小数点 → 整数は面の量を作る TransferOf 1 つだけ・
// 面の両側が同じ引数で呼ぶ・和は決まった順(グループの木 → ページの番号の順の 1 グループ)・浮動小数点の原子的な足し算なし(D-709)。
// シミュの共通のヘッダ(shaders/common)からこのファイルを読まない(例外が広がらないように)。
//
// 今の範囲(T-1476・T-1477): 一様な輪 1 つ・スリープなし・液体は 1 種(liquidId)・壁は枠 0 が wallId のセル。
// レベル(T-1536): ページの表はレベルごと(pageOf の頭の 4 語)・セルの辺はレベル 0 の cellEdge × 2^L。柱はいつも 1 つのレベルの中
// (輪は横の距離だけで決まる)。レベルをまたぐ面(横だけ・細かい側が持ち主)は T-1544 で式に入れた: 行は圧の式を cellEdge で割った形
// (LevelScale)・境目の面の係数と速さは両側が同じ関数(BoundaryAt)で計算し直す・量は細かい単位の最も近い整数で、粗い側は端数(B-1)で受ける・
// 細かい側が + 側の境目の面の速さは B-2(器の疎なフィールド。pageStore)。
// 未知数と θ は局所の高さの関数 η_run(セルから上へ満ちたセルを辿った連なりの上端の水面。T-1454 §3)で決める = 宙の塊・
// 滝の幕・張り出しの天井が柱の和に混ざらない(LqHeight → LqResolve)。運動量は横の面だけ移した量と一緒に運ぶ(保存形・LqApply)。
// オーバーフローは 1 スレッド 1 柱の段(LqSettle)。
#ifndef LIQUID_PRESSURE_HLSLI
#define LIQUID_PRESSURE_HLSLI

#include "common/cell_page_store.hlsli"  // 器の疎なフィールドの置き場(B-1・B-2。T-1544)
#include "common/f16_pack.hlsli"         // f16 に詰める共通の決まり(整数だけ。読む向きは sim → common だけ)

// ★ 解きの数の形をここ 1 か所で選ぶ(Q215。仮 = (c) 32bit の浮動小数点。(b) 64bit の整数に戻す時は 1 にする)。
// liquid_pages_int_* は比べのために常に 1 で作る(shaders/CMakeLists.txt)
#ifndef LIQUID_SOLVE_INT64
#define LIQUID_SOLVE_INT64 0
#endif

#define LQ_PAGE_CELLS 512
#define LQ_COLUMN_GROUP 64
#define LQ_REDUCE_GROUP 1024
#define LQ_NONE 0xFFFFFFFFu
#define LQ_FLAG_VELOCITY_F32 1u  // 面の速さを f32 のスクラッチで持ち越す(f16 の丸めの比べだけ。既定は面 E の f16)
// η_run がページの上端を越える所を上のページの前のティックの値で(比べ。既定は同じティックで辿る)
#define LQ_FLAG_HEIGHT_LAGGED 2u
#define LQ_FLAG_NO_CARRY 4u           // 運動量の移流を切る(比べだけ。T-1476 の形)
#define LQ_FLAG_OVERFLOW_JUMP 32u     // オーバーフローが壁を飛び越える(比べだけ。T-1506 までの形)
#define LQ_FLAG_FALL_WHOLE_FACE 16u   // 支えの無い水の下向きの移しを面いっぱいで(比べだけ。T-1477 の形)
#define LQ_FLAG_NO_VERTICAL_CARRY 8u  // 縦の面の運動量の移流を切る(比べだけ。T-1477 の形 = 横の面だけ運ぶ)
#define LQ_RUN_CONTINUES -1.0f        // η_run がページの上端まで満ちたまま(LqResolve が上のページを辿る)
#define LQ_LEVELS 4u                  // ページの表のレベルの数(0 = 一番細かい。pageOf の頭の 4 語)
#define LQ_LEVEL_SHIFT 30u            // awakeList の値 = レベルの中のページの位置 | レベル << 30

// どの一覧を回すか(コンパイルの定義。T-1535 2 本目・ADR-0613)。境の面のコード(スリープした隣との面)を持つパス
// (Predict・Assemble・Velocity・Apply)は「内側」と「境」の 2 つの版で作り、LqSplit が分けた一覧を間接の Dispatch で回す。
// 内側 = 同じレベルの 6 つの隣のページがどれも起きている(または無い)ページ = 境のコードをコンパイルで外す(何も眠らない場面のコストを 0 に)。
// ほかのパスは全部の一覧(awakeList の頭。LqSplit が器の液体のページの一覧から起きたページを集める = 間接の Dispatch。T-1535 3 本目)
#define LQ_LIST_ALL 0
#define LQ_LIST_INTERIOR 1
#define LQ_LIST_BORDER 2
#ifndef LQ_LIST
#define LQ_LIST LQ_LIST_ALL
#endif
#define LQ_COORD_MASK 0x3FFFFFFFu
#define LQ_STATS 7u  // stats の語の数(LqCapture が 0 にする)
// 眠る段を使う(静かの判定・LqSleep。T-1535 3 本目。無ければ何も眠らない = 前の形とビット単位で同じ)
#define LQ_FLAG_SLEEP 64u
// ウェイクの要求の bit は器の CP_WAKE_*(common/cell_page_store.hlsli)。液体は CP_WAKE_NEIGHBOR(境の面の速さ)と CP_WAKE_DEPOSIT(預かり)
static const float LQ_WAKE_SPEED = 0.004f;  // m/s(C-5 の εu。T-1470)
// 比べだけ: 眠る値の ε(量・面の速さ・預かりの閾値)の倍率 − 1(flags の bit 8〜10 = 倍率 1〜8。T-1535 5 本目の測り・ADR-0637)
#define LQ_FLAG_SLEEP_EPS_SHIFT 8u
// 時間幅を場所で変える(T-1622・ADR-0632・D-765。無ければ全部のページが毎ティック進む = 前の形とビット単位で同じ)。
// 眠る段の道具(凍った隣・預かり・一覧の作り直し・起こす段の面 E の戻し)を使う = WakeList・Wake・Sleep のパスを回す
#define LQ_FLAG_MULTIRATE 2048u
// 比べだけ: 時間幅の目標(k)に足す数(flags の bit 12〜13。1 レベルの場面で時間幅 2・4・8 の窓を試す)
#define LQ_FLAG_STEP_EXTRA_SHIFT 12u
// 比べだけ: 速い流れで細かくする閾値(flags の bit 14〜15。0 = 既定 LQ_REFINE_COURANT・1 = 細かくしない〔T-1623 の形〕・2 = 1.0・3 = 0.25。T-1663)
#define LQ_FLAG_REFINE_SHIFT 14u
// 比べだけ: 位相の種を全部 0 に(位相の組の境目を無くす = 時間の粗さだけの差を測る。T-1663)
#define LQ_FLAG_PHASE_ONE 65536u
// 比べだけ: 長い側の境目の Neumann を切る(T-1623 の形 = 待つ持ち主の面も凍った隣として解く。T-1663。
// 同じ時間幅の位相の境目は既定でこの形 = T-1664)
#define LQ_FLAG_NO_NEUMANN 131072u
// 比べだけ: 位相の種の並び(bit 18〜19。T-1664 = 位相の組の境目で波が育つ所を分ける)。0 = 既定(組 = 横 4 ページの塊の斜めの番号)・
// 1 = 境目 1 つ(ページの x が 16 から位相 1)・2 = 組ごとに位相 0 と 1 を交互・3 = 組ごとに位相 0 と 2 を交互
#define LQ_FLAG_PHASE_PATTERN_SHIFT 18u

// --- 時間幅の値(T-1622・D-765 = ADR-0632 の仮 3 つを確定)---
// 目標の時間幅 = 2^レベル(セルの大きさに比例 = v·dt/dx を全部の輪で揃える)・上限 8 ティック(k = 3)。
// 状態は細かくする向きにだけ効く: 下の要求(起こすのと同じ口)が立つページは窓の途中でも今のティックに進み、時間幅 1 に戻る
#define LQ_STEP_LOG2_MAX 3u
#define LQ_STEP_REFINE_WAKES (CP_WAKE_COMMAND | CP_WAKE_FORCED)
// 速い流れで細かくする(T-1663・ADR-0652): 面の速さ |v| × 時間幅 dt / dx が閾値 LQ_REFINE_COURANT を超える時間幅の印。
// 器のウェイクの要求の語(CP_H_WAKE)の上の bit 16 + j = 「時間幅 2^j では速すぎる」(j = 1〜3。液体の段の値 = 器の CP_WAKE_* は bit 0〜5)。
// Apply(CarryMomentum)がページの進んだティックに原子的な OR で立て、LqWakeList が時間幅の上限にして消す
#define LQ_WAKE_FAST_SHIFT 16u
#define LQ_WAKE_FAST_BITS (14u << LQ_WAKE_FAST_SHIFT)
// 1 ステップに面の速さで動く距離 ÷ セルの辺の上限(仮 = 測って直す。T-1663 の票)
static const float LQ_REFINE_COURANT = 0.5f;
// 位相の組 = 横 2^shift × 2^shift ページの塊(組を続いた塊にして、位相の違う境目の総延長を小さくする。ADR-0632 の 5。仮)
#define LQ_PHASE_CHUNK_SHIFT 2u

// --- 眠る段の値(T-1535 3 本目・design-cells §5.1・C-5 の一旦の値。仮 = 測って直す)---
// 変わった量は「ε を 16 とする整数」(C-5 の SL_H_CHANGE と同じ単位)。ページの最大が 16 未満のティックが N_s 続き、その間の和が
// LQ_SLEEP_DRIFT_LIMIT 未満なら眠る(ゆっくり変わり続ける所は眠らない)。眠る条件は「止まっている」ではなく「状態が変わらない」(claude/54 の広い水の作戦)
#define LQ_SLEEP_QUIET_TICKS 32u  // N_s
// 静かな窓の変わった量の和(× 16)の上限 = 1 ティックあたり平均 ε の 3/4(T-1535 4 本目で 32 = ε の 2 倍から広げた。仮・ADR-0628:
// 動いた後の水は数値の揺れ〔量 7 単位・面の速さ 0.0017 m/s / ティック〕が残り、ε の 2 倍では 60 秒たっても 1 ページも眠らなかった)
#define LQ_SLEEP_DRIFT_LIMIT 384u
#define LQ_SLEEP_EPS_AMOUNT 16u  // 量の ε(単位。満ち = 60000。C-5 の 16)
#define LQ_SLEEP_GROUP 64u       // LqSleep のスレッドの数(ページの写し = 64 × 24 × 16 B)
#define LQ_QUIET_GROUP 1u        // LqQuiet のスレッドの数(ページの見出しの 3 語だけ)
#define LQ_CHANGE_STILL 16u      // ε の 1 倍
// P のずれ(面 C の暖めた始まり)の ε(m²/s²。C-5 の εp。液体の値は未確認)
static const float LQ_SLEEP_EPS_PRESSURE = 0.02f;
// 面の速さの変わりの ε(m/s。静かの判定。C-5 の εu)
static const float LQ_SLEEP_EPS_SPEED = 0.004f;

// --- 起きる段の値(T-1535 4 本目・ADR-0628。仮 = 測って直す)---
// 預かり(6 面の |液体の体積| の和)がこの量に届いたら起こす(届かない預かりは見出しに溜めたまま眠り続ける)。
// = 量の ε × ページの柱の数(64): 預かりを解きに任せればページの水面に広がる = 柱ごとの変わりが ε に届く量(T-1535 5 本目・ADR-0637。
// 前の 16 = セル 1 つの ε では、揺れの収まった水路の起きた 528 回のうち 526 回が預かり〔起きる前の預かり 16〜1024 単位〕で、眠り続けなかった)
#define LQ_PAGE_COLUMNS 64u
#define LQ_WAKE_DEPOSIT_UNITS (LQ_SLEEP_EPS_AMOUNT * LQ_PAGE_COLUMNS)
#define LQ_WAKE_GROUP 64u  // LqWake のスレッドの数(面の 1 層 = 8 × 8 セル)

static const uint LQ_FULL = 60000u;      // 量の 1.0(design-cells §1 の注)
static const uint LQ_HOLD_MAX = 65535u;  // 天井(壁)の下のセルが持てる量(u16 の上限 = 9 % まで溢れて持つ。T-1526)
static const uint LQ_PAGE_BYTES = 24576u;
static const uint LQ_PLANE_A = 0u;      // 物質 ID u8 × 8
static const uint LQ_PLANE_B = 4096u;   // 量 u16 × 8
static const uint LQ_PLANE_C = 12288u;  // 温度 u16・液体の P の暖めた始まり f16・余り
static const uint LQ_PLANE_D = 16384u;  // 気体(触らない)
static const uint LQ_PLANE_E = 20480u;  // 液体の面の速さ f16 × 3 + 印 u16
// 面 C の 1 セル(8 B)の中の液体の P の暖めた始まり(f16 = P − g η。静水からのずれ)。並びは登録から出る値と同じ
// (tests/gpu_liquid_pages_test.cpp の LayoutMatches。司令塔の一旦の決定 2026-12-03: 押す物質の流れの余りとぶつかったら見直す)
static const uint LQ_WARM_OFFSET = 2u;

static const float LQ_G = 9.80665f;
static const float LQ_DT = 1.0f / 60.0f;
static const float LQ_THETA_MIN = 0.001f;

#if LIQUID_SOLVE_INT64
typedef int64_t LqVec;
static const float LQ_VEC_SCALE = 1048576.0f;  // ピエゾ水頭を 2^20 倍の整数で
#define LQ_DOT_SHIFT 6                         // 内積は 2^6 で割ってから掛ける
#else
typedef float LqVec;
#endif

cbuffer LqConstants : register(b0) {
    uint pagesX;  // 輪のレベル 0 のページの数(セルは × 8。レベル L は 2^L で割って切り上げ)
    uint pagesY;
    uint pagesZ;
    // 器の液体のページの数(awakeList[2 × poolPages …] の長さ。起きている数は LqSplit が listArgs へ。T-1535 3 本目)
    uint listCount;
    float cellEdge;  // レベル 0 のセルの辺(m)
    float damp;      // 1 ティックの摩擦の掛け目
    float wetDepth;  // 濡れの線(m。液体の表の値。T-1464)
    uint reduceMode;
    uint poolPages;  // ページのプールの大きさ(部分和の数)
    uint liquidId;
    uint wallId;
    uint flags;
    uint tick;  // ティックの番号(時間幅の窓の位置。T-1622)
};

RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
// 頭の LQ_LEVELS 語 = レベルごとの表の始まり(無いレベルは LQ_NONE)。表 = レベルの中のページの位置(x + X (z + Z y)。
// X・Z はそのレベルのページの数)→ プールの番号(無ければ LQ_NONE。プールの番号は全部のレベルで共通)
RWStructuredBuffer<uint> pageOf : register(u2);
// 液体のページの一覧(位置 | レベル << LQ_LEVEL_SHIFT。プールの大きさ × 4): [0, …) = 起きた全部の一覧・[poolPages, 2 × poolPages) = 内側と境・
// [2 × poolPages, 2 × poolPages + listCount) = 器の液体のページ(スリープしたページも。器 / CPU が書く)・
// [3 × poolPages, …) = 起こす一覧(起きたばかり・配り残しのある起きたページ。LqWakeList が書く。T-1535 4 本目)。前の 2 つは LqSplit が書く
RWStructuredBuffer<uint> awakeList : register(u3);
RWStructuredBuffer<float> etaRun : register(u4);  // セルの局所の水面の高さ η_run(m。セルの番号で引く)
RWByteAddressBuffer velocity : register(u5);      // セルの +x・+y・+z の面の速さ(f32 × 3)
RWStructuredBuffer<uint4> coefficients : register(u6);
RWStructuredBuffer<LqVec> pressure : register(u7);
RWStructuredBuffer<LqVec> residual : register(u8);
RWStructuredBuffer<LqVec> directionOld : register(u9);
RWStructuredBuffer<LqVec> directionNew : register(u10);
RWStructuredBuffer<LqVec> preconditioned : register(u11);
RWStructuredBuffer<LqVec> product : register(u12);
RWStructuredBuffer<LqVec> partials : register(u13);  // ページの番号の位置の部分和(一覧の順に依らない)
RWByteAddressBuffer scalars : register(u14);
RWStructuredBuffer<uint> outflowTotal : register(u15);
RWStructuredBuffer<uint> amountNext : register(u16);  // 移した後・オーバーフローの前(u32)
RWStructuredBuffer<uint> stats
    : register(
          u17);  // [0] 柱の上から失った量・[1] 枠が無く入れられなかった回数・[2] |v| dt / dx > 1 の面・[3] 壁を飛び越えたオーバーフロー
                 // [4] / [5] 開き得るレベルをまたぐ面を細かい側 / 粗い側から見つけた数(LqOutflow)
                 // [6] 開き得るが器のフィールド(B-1・B-2)が無く閉じたレベルをまたぐ面(細かい側から。T-1544)
// ページの柱ごとの η_run の要約(ページのプールの番号 × 64 + 柱)。前半 = ページの中だけで辿った下端のセルの値(続くなら LQ_RUN_CONTINUES)・
// 後半 = 辿り終えた下端のセルの値(LQ_FLAG_HEIGHT_LAGGED の時に次のティックの下のページが読む)
RWStructuredBuffer<float> runTops : register(u18);
// 器の疎なフィールドの置き場の束(cell_page_store.hlsli。B-1 境目の端数・B-2 − 側の境目の面の速さ。T-1544)。
// レベルが 1 つの輪では読まない
RWStructuredBuffer<uint> pageStore : register(u19);
// ページの見出しと見出しの隣の密な並び(cell_page_store.hlsli の CP_SIDE_*。ページのプールの番号で引く。T-1535):
// スリープの印(CP_FLAG_ASLEEP)を読み、スリープしたページの預かり(CP_FACE_LIQUID)とウェイクの要求(CP_H_WAKE)へ原子的に足す
RWStructuredBuffer<uint> pageSide : register(u20);
// 間接の Dispatch の引数(LqSplit が書く。[0] 内側のページの数・1・1 / [16] 境のページの数・1・1 / [32] 起きた全部のページの数・1・1 /
// [48] 起こす一覧のページの数・1・1 = LqWakeList が書く。T-1535 2 本目・3 本目・4 本目)。
// 間接の引数の状態に移すので、シェーダーが読む一覧(awakeList の後ろ半分)とは別のバッファ
RWByteAddressBuffer listArgs : register(u21);

// --- 番地(T-1536: レベル L のページの数 = レベル 0 の数を 2^L で割って切り上げ・セルの辺 = cellEdge × 2^L)---
bool LevelPresent(uint level) {
    if (level >= LQ_LEVELS)
        return false;

    return pageOf[level] != LQ_NONE;
}

uint3 LevelPages(uint level) {
    return (uint3(pagesX, pagesY, pagesZ) + ((1u << level) - 1u)) >> level;
}

uint3 WorldCells(uint level) {
    return LevelPages(level) * 8u;
}

// レベル 0 は cellEdge × 1 = cellEdge(IEEE で値は変わらない)
float EdgeOf(uint level) {
    return cellEdge * (float)(1u << level);
}

uint PageCoordIndex(uint3 page, uint level) {
    const uint3 pages = LevelPages(level);
    return page.x + pages.x * (page.z + pages.z * page.y);
}

uint3 PageCoordOf(uint index, uint level) {
    const uint3 pages = LevelPages(level);
    return uint3(index % pages.x, index / (pages.x * pages.z), (index / pages.x) % pages.z);
}

// プールの番号(ページはそのレベルの表の範囲の中・レベルはあること)
uint SlotAt(uint3 page, uint level) {
    return pageOf[pageOf[level] + PageCoordIndex(page, level)];
}

uint LocalIndex(uint3 local) {
    return (local.z * 8u + local.y) * 8u + local.x;
}

// セルの番号 = ページのプールの番号 × 512 + ページの中の番号。輪の外・レベルが無い・ページが無い = LQ_NONE。
// p はそのレベルのセルの位置(レベルをまたぐ隣は LqFaceRef の探し方で)
uint CellAt(int3 p, uint level) {
    if (!LevelPresent(level) || any(p < 0) || any(p >= (int3)WorldCells(level)))
        return LQ_NONE;

    const uint slot = SlotAt((uint3)p >> 3u, level);
    return slot == LQ_NONE ? LQ_NONE : slot * LQ_PAGE_CELLS + LocalIndex((uint3)p & 7u);
}

uint PlaneAddress(uint cell, uint plane, uint stride) {
    return (cell >> 9u) * LQ_PAGE_BYTES + plane + (cell & 511u) * stride;
}

// 行列の行の倍率(T-1544): 圧の式(Σ A /(d θ)(P_i − P_j)= … − Σ A u / dt)を cellEdge で割った形にそろえる。
// レベル L の同じレベルの面の係数は 2^L / θ・発散の面積は 4^L(= A / cellEdge²)。レベル 0 は 1 を掛けるだけ = 値は変わらない。
// 境目の面の両側の行が同じ係数を持つ(行列が対称)ため。一様なレベル L の輪では行全体が 2^L 倍(2 の冪 = 解は変わらない)
float LevelScale(uint level) {
    return (float)(1u << level);
}

// グループ(= 1 ページ)のスレッドのセル
struct LqThread {
    int3 p;      // レベルの中のセルの位置
    uint3 page;  // レベルの中のページの位置(グループで同じ)
    uint cell;
    uint slot;
    uint level;  // 0 = 一番細かい
    float edge;  // セルの辺(m)
};

// 一覧の group 番目(awakeList の並び: [0, 起きた数) = 全部の一覧・[poolPages, …) = 内側を前から・[…, 2 × poolPages) = 境を後ろから。
// 3 つとも LqSplit が書く。内側 + 境 = 起きた数 ≤ poolPages なので重ならない)
uint ListEntryOf(uint group) {
#if LQ_LIST == LQ_LIST_INTERIOR
    return awakeList[poolPages + group];
#elif LQ_LIST == LQ_LIST_BORDER
    return awakeList[2u * poolPages - 1u - group];
#else
    return awakeList[group];
#endif
}

// 一覧の値(位置 | レベル << LQ_LEVEL_SHIFT)→ プールの番号
uint SlotOfEntry(uint entry) {
    return pageOf[pageOf[entry >> LQ_LEVEL_SHIFT] + (entry & LQ_COORD_MASK)];
}

LqThread ThreadOf(uint group, uint thread) {
    const uint awake = ListEntryOf(group);
    const uint coord = awake & LQ_COORD_MASK;
    LqThread self;
    self.level = awake >> LQ_LEVEL_SHIFT;
    self.edge = EdgeOf(self.level);
    const uint3 page = PageCoordOf(coord, self.level);
    self.page = page;
    self.slot = pageOf[pageOf[self.level] + coord];
    self.cell = self.slot * LQ_PAGE_CELLS + thread;
    self.p = (int3)(page * 8u + uint3(thread & 7u, (thread >> 3u) & 7u, thread >> 6u));
    return self;
}

// --- 枠(定数の添字だけで読む = 局所の配列を作らない)---
uint IdAt(uint2 ids, uint k) {
    return ((k < 4u ? ids.x : ids.y) >> ((k & 3u) * 8u)) & 0xFFu;
}

uint AmountAt(uint4 amounts, uint k) {
    const uint word = k < 2u ? amounts.x : (k < 4u ? amounts.y : (k < 6u ? amounts.z : amounts.w));
    return (word >> ((k & 1u) * 16u)) & 0xFFFFu;
}

struct LqCell {
    bool solid;
    uint liquid;
};

// 枠の中の液体の量(無ければ 0)
uint LiquidIn(uint2 ids, uint4 amounts) {
    uint liquid = 0;

    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (IdAt(ids, k) == liquidId)
            liquid = AmountAt(amounts, k);
    }

    return liquid;
}

LqCell LoadCell(uint cell) {
    const uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
    LqCell result;
    result.solid = wallId != 0 && IdAt(ids, 0) == wallId;
    result.liquid = LiquidIn(ids, amounts);
    return result;
}

bool IsSolid(uint cell) {
    return LoadCell(cell).solid;
}

uint LiquidOf(uint cell) {
    return LoadCell(cell).liquid;
}

// 枠の液体の量を置き換える(無ければ空きの枠へ・0 なら枠を空ける)。枠は ID の昇順・空きは後ろ(8 つの比べの網で並べ直す)
// 比べの網の 1 つの比べ(小さい方を前へ)。マクロの並びは clang-format が実行ごとに違う折り返しにしたので関数に(値は同じ)
void SortPair(inout uint first, inout uint second) {
    const uint low = min(first, second);
    second = max(first, second);
    first = low;
}

// hold = 量が 0 でも枠を残す(粗いセルが端数だけを持つ時。端数は液体の枠の番号で引く = T-1544)
void SetLiquid(inout uint2 ids, inout uint4 amounts, uint value, bool hold) {
    uint keys[8];
    bool found = false;
    const bool keep = value > 0u || hold;

    [unroll] for (uint k = 0; k < 8u; ++k) {
        const uint id = IdAt(ids, k);
        keys[k] = id == 0u ? 0xFFFFFFFFu : ((id << 16u) | AmountAt(amounts, k));
        if (id == liquidId) {
            keys[k] = keep ? ((liquidId << 16u) | value) : 0xFFFFFFFFu;
            found = true;
        }
    }

    if (!found && keep) {
        if (keys[7] == 0xFFFFFFFFu)
            keys[7] = (liquidId << 16u) | value;
        else
            InterlockedAdd(stats[1], 1u);
    }

    SortPair(keys[0], keys[1]);
    SortPair(keys[2], keys[3]);
    SortPair(keys[4], keys[5]);
    SortPair(keys[6], keys[7]);
    SortPair(keys[0], keys[2]);
    SortPair(keys[1], keys[3]);
    SortPair(keys[4], keys[6]);
    SortPair(keys[5], keys[7]);
    SortPair(keys[1], keys[2]);
    SortPair(keys[5], keys[6]);
    SortPair(keys[0], keys[4]);
    SortPair(keys[3], keys[7]);
    SortPair(keys[1], keys[5]);
    SortPair(keys[2], keys[6]);
    SortPair(keys[1], keys[4]);
    SortPair(keys[3], keys[6]);
    SortPair(keys[2], keys[4]);
    SortPair(keys[3], keys[5]);
    SortPair(keys[3], keys[4]);

    ids = uint2(0, 0);
    amounts = uint4(0, 0, 0, 0);

    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        const uint key = keys[slot] == 0xFFFFFFFFu ? 0u : keys[slot];
        const uint idBits = (key >> 16u) << ((slot & 3u) * 8u);
        const uint amountBits = (key & 0xFFFFu) << ((slot & 1u) * 16u);
        ids.x |= slot < 4u ? idBits : 0u;
        ids.y |= slot < 4u ? 0u : idBits;
        amounts.x |= slot < 2u ? amountBits : 0u;
        amounts.y |= (slot >= 2u && slot < 4u) ? amountBits : 0u;
        amounts.z |= (slot >= 4u && slot < 6u) ? amountBits : 0u;
        amounts.w |= slot >= 6u ? amountBits : 0u;
    }
}

// --- オーバーフロー(T-1526・T-1534): 柱を下から運ぶ溢れは、上が壁・世界の上端・ページの無い所のセルで止めてそのセルに持つ(u16 の上限まで)。
// 持った溢れは次のティックの圧の解きが体積の補正として開いた面から押し出す(LqAssemble の OverfillSpeed)。
// 上限を超えた分だけ、壁は飛び越え(stats[3])・上端とページの無い所は失う(stats[0])。上のページが無い所は、ページを配る段(T-1540)ができたら要求を出す
bool CeilingAbove(int3 p, uint level) {
    const uint above = CellAt(p + int3(0, 1, 0), level);
    return (flags & LQ_FLAG_OVERFLOW_JUMP) == 0u && (above == LQ_NONE || IsSolid(above));
}

uint KeptAmount(uint total, int3 p, uint level) {
    return min(total, CeilingAbove(p, level) ? LQ_HOLD_MAX : LQ_FULL);
}

// 溢れを ticks ティック(このページの進む幅。T-1623)で出す面の速さの和(m/s。発散の目標)
float OverfillSpeed(uint liquid, float edge, uint ticks) {
    return liquid > LQ_FULL ? (float)(liquid - LQ_FULL) / (float)LQ_FULL * edge / (LQ_DT * (float)ticks) : 0.0f;
}

// --- 濡れ(T-1464・T-1454 §0): セルの中の水の深さ ≥ 線(m)。未知数・圧の外の横の面・縦の止まりの 3 か所がこれを呼ぶ ---
uint WetUnits(float edge) {
    return wetDepth <= 0.0f ? 1u : (uint)ceil(wetDepth * (float)LQ_FULL / edge);
}

bool IsWet(uint liquid, float edge) {
    return liquid >= WetUnits(edge);
}

// 満ち = 空き(LQ_FULL − 量)が濡れの線より薄い(濡れの裏返し・T-1477)。局所の水面の連なり(LqHeight)が呼ぶ。
// 上への移しと縦の止まりは量の一致のまま(線で許すと、ほぼ満ちたセルが上の乾いたセルへ水を押し出し、深い水の水面が振れた = T-1477)
bool IsFull(uint liquid, float edge) {
    return liquid + WetUnits(edge) > LQ_FULL;
}

// --- 局所の水面(η_run。LqHeight・LqResolve が毎ティックの初めに作る)---
float CenterHeight(int3 p, uint level) {
    return ((float)p.y + 0.5f) * EdgeOf(level);
}

float Depth(uint cell, int3 p, uint level) {
    return etaRun[cell] - CenterHeight(p, level);
}

// 未知数 = 固くなく・濡れていて・中心が局所の水面より下
bool IsUnknown(uint cell, int3 p, uint level) {
    const LqCell data = LoadCell(cell);
    return !data.solid && IsWet(data.liquid, EdgeOf(level)) && Depth(cell, p, level) > 0;
}

// 要約の番地(ページのプールの番号・ページの中の柱)
uint RunLocalIndex(uint slot, uint column) {
    return slot * 64u + column;
}

uint RunFinalIndex(uint slot, uint column) {
    return (poolPages + slot) * 64u + column;
}

// --- 面の速さ(スクラッチの f32)と状態(面 E の f16)---
float LoadVelocity(uint cell, uint axis) {
    return asfloat(velocity.Load(cell * 12u + axis * 4u));
}

uint HalfBitsAt(uint2 e, uint axis) {
    return axis == 0u ? (e.x & 0xFFFFu) : (axis == 1u ? (e.x >> 16u) : (e.y & 0xFFFFu));
}

float StateVelocity(uint cell, uint axis) {
    if ((flags & LQ_FLAG_VELOCITY_F32) != 0u)
        return LoadVelocity(cell, axis);

    return f16tof32(HalfBitsAt(pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_E, 8u)), axis));
}

// f32 → f16 を最も近い値へ(T-1476 の測り: f32tof16 のままだと定在波の 1 周期で残る振れが f32 の 0.980 に対して 0.958 =
// 0 へ向かう丸めと同じ減り方)。T-1560 で共通の決まり(common/f16_pack.hlsli・ADR-0604。整数のビットの操作)へ移し、ここは名前だけ残した。
// 前の形(f32tof16 の後に隣と比べる)と違うのは「ちょうど真ん中」と「f16 の最大を越える」だけ(tests/gpu_f16_pack_test.cpp が数える)
uint ToHalfNearest(float value) {
    return F16NearestFromF32Bits(asuint(value));
}

// 液体の P の暖めた始まり(面 C の f16。静水からのずれ)
float WarmOf(uint cell) {
    const uint2 c = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_C, 8u));
    return f16tof32(c.x >> 16u);
}

// --- スリープ(T-1535。T-1454 §6・design-cells §5.2)---
// スリープしたページは一覧に無く、読みも書きもしない(中身は凍ったまま。読みと書きの 2 枚は同じ)。起きた隣との面は起きた側が計算する:
// スリープした側の P は固定値(g η_run + 面 C の暖めた始まり = Assemble の暖めた始まりと同じ式)を右辺へ・量は預かり・速さが変わったらウェイクの要求
// 時間幅の窓の途中で待つページ(CP_FLAG_WAITING。T-1622・ADR-0632 の 3)も、各パスからはスリープしたページと同じ = 凍った隣
bool PageAsleep(uint slot) {
    return (pageSide[CpSideWord(slot, CP_H_FLAGS)] & (CP_FLAG_ASLEEP | CP_FLAG_WAITING)) != 0u;
}

// --- 各パスが読む時間幅(T-1623・ADR-0632 の 2・ADR-0650)---
// ページがこのティックに進む幅(ティック。1〜8 = 見出しの CpStepTicks。LqWakeList が書く)。時間幅の段が無い時は 1
// (× 1 はビット単位で変えない = 時間幅の段なしの結果は前の形のまま)
static const uint LQ_STEP_FROZEN = 16u;  // 凍った(眠る・待つ)ページ・無いセル = 面の時間幅を決めない

uint PageStepTicks(uint slot) {
    if ((flags & LQ_FLAG_MULTIRATE) == 0u)
        return 1u;

    return max(CpStepTicks(pageSide[CpSideWord(slot, CP_H_FLAGS)]), 1u);
}

// 眠っている(待つページを含まない。眠る段の隣の判定・起こす段)
bool PageSleeping(uint slot) {
    return (pageSide[CpSideWord(slot, CP_H_FLAGS)] & CP_FLAG_ASLEEP) != 0u;
}

// 同じレベルの 6 つの隣のページがどれも起きている(または無い)か = 内側のページ(LqSplit が一覧を分ける。T-1535 2 本目)
bool PageInterior(uint entry) {
    const uint level = entry >> LQ_LEVEL_SHIFT;
    const int3 page = (int3)PageCoordOf(entry & LQ_COORD_MASK, level);
    const int3 pages = (int3)LevelPages(level);
    // 時間幅の段(T-1623): 進む幅の違う隣もスリープした隣と同じく境へ回す = 内側の版は面の時間幅を自分の幅と読める(隣の見出しを読まない)
    const uint ownTicks = PageStepTicks(SlotOfEntry(entry));
    bool interior = true;

    [unroll] for (uint direction = 0; direction < 6u; ++direction) {
        const uint axis = direction >> 1u;
        const int3 step = int3(axis == 0u ? 1 : 0, axis == 1u ? 1 : 0, axis == 2u ? 1 : 0);
        const int3 neighbor = page + ((direction & 1u) == 0u ? step : -step);
        if (any(neighbor < 0) || any(neighbor >= pages))
            continue;

        const uint slot = SlotAt((uint3)neighbor, level);
        interior = interior && (slot == LQ_NONE || (!PageAsleep(slot) && PageStepTicks(slot) == ownTicks));
    }

    return interior;
}

// 同じレベルの横の隣のページが無く、別のレベルのページがそこを覆う = レベルをまたぐ面を持つページ(T-1535 3 本目)。
// レベルをまたぐ面の向こうがスリープした時の扱い(B-8)は 4 本目なので、それまでこのページは眠らない(仮)
bool PageCrossesLevels(uint entry) {
    const uint level = entry >> LQ_LEVEL_SHIFT;
    const int3 page = (int3)PageCoordOf(entry & LQ_COORD_MASK, level);
    const int3 pages = (int3)LevelPages(level);
    bool crosses = false;

    [unroll] for (uint direction = 0; direction < 4u; ++direction) {
        const int3 step = (direction >> 1u) == 0u ? int3(1, 0, 0) : int3(0, 0, 1);  // x・z(柱はいつも 1 つのレベルの中)
        const int3 neighbor = page + ((direction & 1u) == 0u ? step : -step);
        if (any(neighbor < 0) || any(neighbor >= pages) || SlotAt((uint3)neighbor, level) != LQ_NONE)
            continue;

        if (LevelPresent(level + 1u))
            crosses = crosses || SlotAt((uint3)neighbor >> 1u, level + 1u) != LQ_NONE;
        if (level == 0u || !LevelPresent(level - 1u))
            continue;

        const uint3 finePages = LevelPages(level - 1u);
        [unroll] for (uint sub = 0; sub < 8u; ++sub) {
            const uint3 fine = (uint3)neighbor * 2u + uint3(sub & 1u, (sub >> 1u) & 1u, sub >> 2u);
            if (all(fine < finePages))
                crosses = crosses || SlotAt(fine, level - 1u) != LQ_NONE;
        }
    }

    return crosses;
}

// 隣のページにスリープしたページがあり得るか(コンパイルの定数)。内側の版は false = 境のコードが消える。
// 全部の一覧の版(LQ_LIST_ALL。境のコードを持つパスはもう無いが、関数を共有する)は true = 縁のセルだけ見出しを読む
static const bool LQ_NEAR_ASLEEP = LQ_LIST != LQ_LIST_INTERIOR;

// 起きたセル awake(本物のセル)から見た cell(awake の同じレベルの隣のページまで)がスリープしているか。
// 内側の版(定数で false = 見出しを読むコードが消える)と、awake と同じページのセルは見出しを読まない(T-1535 2 本目)。
// awake に LQ_NONE を渡さない(渡せると、コンパイラが「awake が LQ_NONE の時」の読みを内側の版にも残す = 何も眠らない場面が +2 % 重かった)
bool AsleepFrom(uint awake, uint cell) {
    if (!LQ_NEAR_ASLEEP || cell == LQ_NONE || (cell >> 9u) == (awake >> 9u))
        return false;

    return PageAsleep(cell >> 9u);
}

// レベルをまたぐ隣(BoundaryAt の向こう)がスリープしているか。内側の分け方は同じレベルの隣だけを見るので、いつも見出しを読む
// (レベルをまたぐ面の向こうがスリープした時の扱いは B-8 = 4 本目。境目のセルだけが通る)
bool AsleepAcross(uint cell) {
    return cell != LQ_NONE && PageAsleep(cell >> 9u);
}

// − 側の隣が別のページか(ページは 8³ に揃う: p = ページ × 8 + ページの中の位置)。同じページの隣はこのセルと同じく起きている
bool OnMinusPageEdge(int3 p, uint axis) {
    const int coordinate = axis == 0u ? p.x : (axis == 1u ? p.y : p.z);
    return (coordinate & 7) == 0;
}

// スリープしたセルの + 側の面 axis の係数を 0 に(行列の外。書くのは − 側の隣 = 境の起きたセルだけ = 成分ごとに書き手は 1 つ)
void ZeroPlusCoefficient(uint cell, uint axis) {
    if (axis == 0u)
        coefficients[cell].x = 0u;
    else if (axis == 1u)
        coefficients[cell].y = 0u;
    else
        coefficients[cell].z = 0u;
}

float FrozenPressure(uint cell) {
    return LQ_G * etaRun[cell] + WarmOf(cell);
}

void RequestWake(uint slot, uint reason) {
    InterlockedOr(pageSide[CpSideWord(slot, CP_H_WAKE)], reason);
}

// --- 起きる段(T-1535 4 本目・ADR-0628)---
// スリープしたページの預かりの大きさ(6 面の |液体の体積| の和。LQ_WAKE_DEPOSIT_UNITS で止める = 足しても溢れない)
uint SleepEpsScale() {
    return 1u + ((flags >> LQ_FLAG_SLEEP_EPS_SHIFT) & 7u);
}

uint WakeDepositUnits() {
    return LQ_WAKE_DEPOSIT_UNITS * SleepEpsScale();
}

uint DepositMagnitude(uint slot) {
    const uint limit = WakeDepositUnits();
    uint total = 0;

    [unroll] for (uint face = 0; face < CP_FACES; ++face) {
        const uint bits = pageSide[CpDepositWord(slot, face, CP_FACE_LIQUID)];
        const uint magnitude = (bits & 0x80000000u) != 0u ? 0u - bits : bits;
        total = min(total + min(magnitude, limit), limit);
    }

    return total;
}

// スリープしたページを起こすか: 預かりのほかの要求(境の面の速さ・コマンド・強制・見回り・日)はいつも、預かりは閾値に届いた時だけ
bool WakeRequested(uint slot, uint wake) {
    if ((wake & ~CP_WAKE_DEPOSIT) != 0u)
        return true;

    return (wake & CP_WAKE_DEPOSIT) != 0u && DepositMagnitude(slot) >= WakeDepositUnits();
}

// --- 静かの判定(T-1535 3 本目・design-cells §5.1): セルの変わった量を「ε を 16 とする整数」でページの最大(CP_H_CHANGE)へ ---
// 呼ぶ所: Velocity(P のずれ)・Apply(面の速さ = 運動量の移流の後の面 E)・Settle(量)。LqSleep が読んで 0 に戻す。
// ウェーブのレーンは同じページ(1 グループ = 1 ページ。LqSettle は柱を 8 × 8 で並べる)= 原子的な最大はウェーブに 1 回
bool SleepOn() {
    return (flags & LQ_FLAG_SLEEP) != 0u;
}

// --- 時間幅を場所で変える(T-1622・ADR-0632・D-765)---
bool MultirateOn() {
    return (flags & LQ_FLAG_MULTIRATE) != 0u;
}

// awake(起きたセル)から見た cell のページの進む幅。凍ったページ・無いセルは LQ_STEP_FROZEN。
// awake と同じページと、内側の版(隣は LqSplit が同じ幅で進むページだけにした)は見出しを読まずに own
uint StepTicksFrom(uint awake, uint cell, uint own) {
    if (cell == LQ_NONE)
        return LQ_STEP_FROZEN;
    if (!LQ_NEAR_ASLEEP || (cell >> 9u) == (awake >> 9u))
        return own;

    const uint pageFlags = pageSide[CpSideWord(cell >> 9u, CP_H_FLAGS)];
    if ((pageFlags & (CP_FLAG_ASLEEP | CP_FLAG_WAITING)) != 0u)
        return LQ_STEP_FROZEN;

    return max(CpStepTicks(pageFlags), 1u);
}

// 面(a, b)の時間幅(ティック)= 進む側の短い方(ADR-0632 の 2: 持ち主 = 時間幅の短い側・凍った隣との面は起きた側)。
// 両側のセルが同じ値を出す(行列の係数・移す量が面の両側で同じ = 対称・量は厳密)。両側とも凍っていれば awake の幅
uint FaceStepTicks(uint awake, uint cellA, uint cellB) {
    if (!MultirateOn())
        return 1u;

    const uint own = PageStepTicks(awake >> 9u);
    const uint ticks = min(StepTicksFrom(awake, cellA, own), StepTicksFrom(awake, cellB, own));
    return ticks == LQ_STEP_FROZEN ? own : ticks;
}

// 長い側の境目の Neumann(T-1663・ADR-0632 の 3・ADR-0652): 面(cellA, cellB)の awake のページでない側が窓の途中で待つページで、
// その面の持ち主(時間幅の短い側)なら、awake の側はこの面を解かない:
// 行列の外・右辺の項なし・速さは持ち主が最後に計算した値で固定(発散には入る)・量は動かさない(持ち主が動かした量は預かりで受け取った)。
// 短い持ち主の固定の速さは最後のステップの値(近似。量は厳密)。時間幅の違う所の境目が 2 回流れる(持ち主の窓と相手の窓で同じ面を数える)のを止める。
// 同じ時間幅の位相の境目は Neumann にしない(T-1664・ADR-0658): 両側がそれぞれの窓で凍った相手の P で解いて動かす(T-1623 の形)。
// 同じ時間幅でも Neumann にすると時間幅 4 以上で波が育った(W-2 の水路の境目 1 つ λ 8 m で跳ね返り 55.9 %・位相 0〜3 で 2229 %。
// CPU の試作でも時間幅 8 の位相 0〜7 で通った波が 141 〜 146 % に育ち、T-1623 の形では 17 〜 20 %)。内側の版はコンパイルで消える
bool NeumannFace(uint awake, uint cellA, uint cellB) {
    if (!LQ_NEAR_ASLEEP || !MultirateOn() || (flags & LQ_FLAG_NO_NEUMANN) != 0u)
        return false;

    const uint other = (cellA >> 9u) != (awake >> 9u) ? cellA : cellB;
    if (other == LQ_NONE || (other >> 9u) == (awake >> 9u))
        return false;

    const uint otherFlags = pageSide[CpSideWord(other >> 9u, CP_H_FLAGS)];
    if ((otherFlags & (CP_FLAG_WAITING | CP_FLAG_ASLEEP)) != CP_FLAG_WAITING)
        return false;

    const uint otherTicks = 1u << CpStepLog2(otherFlags);
    const uint ownTicks = PageStepTicks(awake >> 9u);
    return otherTicks < ownTicks;
}

// ticks ティック分の時間(s)。幅 1 は LQ_DT そのもの
float StepSeconds(uint ticks) {
    return LQ_DT * (float)ticks;
}

// ticks ティック分の摩擦の掛け目(1 ティックの damp を ticks 回。幅 1 は damp そのもの)
float DampOver(uint ticks) {
    float factor = damp;
    for (uint repeat = 1u; repeat < ticks; ++repeat)
        factor *= damp;

    return factor;
}

// 位相の種 = ページの位置の塊(横 2^LQ_PHASE_CHUNK_SHIFT ページ)の斜めの番号(同じ時間幅の組が続いた塊になる)
uint PhaseSeedOf(uint entry) {
    if ((flags & LQ_FLAG_PHASE_ONE) != 0u)
        return 0u;

    const uint3 page = PageCoordOf(entry & LQ_COORD_MASK, entry >> LQ_LEVEL_SHIFT);
    const uint pattern = (flags >> LQ_FLAG_PHASE_PATTERN_SHIFT) & 3u;
    if (pattern == 1u)
        return page.x >= 16u ? 1u : 0u;
    if (pattern != 0u)
        return ((page.x >> LQ_PHASE_CHUNK_SHIFT) & 1u) * (pattern == 2u ? 1u : 2u);

    return ((page.x >> LQ_PHASE_CHUNK_SHIFT) + (page.z >> LQ_PHASE_CHUNK_SHIFT)) & CP_STEP_PHASE_MASK;
}

// 目標の時間幅(k)= レベル(セルの大きさに比例)・上限 LQ_STEP_LOG2_MAX。
// レベルをまたぐ面を持つページは時間幅 1(またぐ面の向こうが凍った時の扱い = B-8 まで。眠らないのと同じ仮)
uint StepTargetOf(uint entry) {
    if (PageCrossesLevels(entry))
        return 0u;

    const uint extra = (flags >> LQ_FLAG_STEP_EXTRA_SHIFT) & 3u;
    return min((entry >> LQ_LEVEL_SHIFT) + extra, LQ_STEP_LOG2_MAX);
}

// 速い流れで細かくする閾値(既定 LQ_REFINE_COURANT。比べの値で 細かくしない・1.0・0.25)
float RefineCourant() {
    const uint mode = (flags >> LQ_FLAG_REFINE_SHIFT) & 3u;
    if (mode == 1u)
        return 1.0e30f;

    return mode == 2u ? 1.0f : (mode == 3u ? 0.25f : LQ_REFINE_COURANT);
}

// 速い流れの印(LQ_WAKE_FAST_BITS)が許す時間幅の上限 k = 印の立ったいちばん小さい j − 1(印が無ければ上限なし)
uint FastStepLimit(uint wake) {
    const uint bits = (wake & LQ_WAKE_FAST_BITS) >> LQ_WAKE_FAST_SHIFT;
    return bits == 0u ? CP_STEP_LOG2_MASK : firstbitlow(bits) - 1u;
}

// 起きたページ(眠っていない)のこのティックの窓の決め(LqWakeList。ティックの初め)。新しい見出しの印の語を返す:
// 窓の終わり(か細かくする要求)なら このティックに進む幅 = 窓の位置 + 1(窓の途中で細かくする時は待った分だけ進む)・
// 次の時間幅 = 目標以下で窓の揃う k(CpNextStepLog2)・待つ印を外す / それ以外は待つ印・進む幅 0
uint StepFlagsOf(uint entry, uint pageFlags, uint wake) {
    const uint exponent = CpStepLog2(pageFlags);
    const uint phase = PhaseSeedOf(entry);
    const uint position = CpStepWindowPosition(tick, exponent, phase);
    const bool command = (wake & LQ_STEP_REFINE_WAKES) != 0u;
    const uint fastLimit = FastStepLimit(wake);  // 前のステップの速い流れの印(T-1663)
    const bool refine = command || exponent > fastLimit;
    if (position != (1u << exponent) - 1u && !refine)
        return CpWithStep(pageFlags | CP_FLAG_WAITING, exponent, 0u, phase);

    const uint target = command ? 0u : min(StepTargetOf(entry), fastLimit);
    return CpWithStep(pageFlags & ~CP_FLAG_WAITING, CpNextStepLog2(tick, target, phase), position + 1u, phase);
}

uint ChangeOf(float difference, float epsilon) {
    return (uint)min(abs(difference) * (16.0f / epsilon), 65535.0f);
}

// 面の速さの変わり(静かの判定の ε = LQ_SLEEP_EPS_SPEED。起こす方の LQ_WAKE_SPEED とは別に測って決める)
uint SpeedChange(float difference) {
    return ChangeOf(difference, LQ_SLEEP_EPS_SPEED * (float)SleepEpsScale());
}

uint AmountChange(uint before, uint after) {
    const uint difference = before > after ? before - after : after - before;
    return min(difference, 65535u) * LQ_CHANGE_STILL / (LQ_SLEEP_EPS_AMOUNT * SleepEpsScale());
}

void NoteChange(uint slot, uint change) {
    const uint most = WaveActiveMax(change);
    if (WaveIsFirstLane() && most != 0u)
        InterlockedMax(pageSide[CpSideWord(slot, CP_H_CHANGE)], most);
}

// このティックでもう静かでない(前のパスが ε を超えた)ページは測らない(読みを省く。ページで同じ値)
bool PageChanged(uint slot) {
    return pageSide[CpSideWord(slot, CP_H_CHANGE)] >= LQ_CHANGE_STILL;
}

// スリープしたページの面 face(CP_FACES の並び)の液体の預かりへ足す(i32 を u32 のビットで。整数なので順に依らない)
void DepositLiquid(uint slot, uint face, int amount) {
    if (amount == 0)
        return;

    InterlockedAdd(pageSide[CpDepositWord(slot, face, CP_FACE_LIQUID)], (uint)amount);
    RequestWake(slot, CP_WAKE_DEPOSIT);
}

// --- 面(a = 低い側・b = 高い側。どちらのセルが計算しても同じ引数の順 = 同じ値)---
struct LqFace {
    bool pressure;  // どちらかが未知数
    bool ghost;     // 片方だけが未知数(水面)
    float coef;     // 1/θ
    float surface;  // 水面の P = g × 水面の高さ
};

// 縦の面(a = 下)の水面: 上向き(下が液体)= θ は下のセルの η_run から・P = g η_run /
// 下向き(上が液体・下は未知数でない = 塊の底・滝の幕の下・張り出しの天井に掛かった水の下)= θ 0.5・P = g × 面の高さ(T-1454 §3)
LqFace VerticalSurface(LqFace face, bool unknownA, float depthA, float heightA, float edgeA) {
    const float theta = unknownA ? depthA / edgeA : 0.5f;
    face.coef = 1.0f / clamp(theta, LQ_THETA_MIN, 1.0f);
    face.surface = LQ_G * (unknownA ? heightA + depthA : heightA + 0.5f * edgeA);
    return face;
}

LqFace MakeFace(bool unknownA, bool unknownB, float depthA, float depthB, float heightA, float heightB, bool vertical,
                float edgeA) {
    LqFace face;
    face.pressure = unknownA || unknownB;
    face.ghost = unknownA != unknownB;
    face.coef = face.pressure ? 1.0f : 0.0f;
    face.surface = 0;
    if (!face.ghost)
        return face;
    if (vertical)
        return VerticalSurface(face, unknownA, depthA, heightA, edgeA);

    const float liquidDepth = unknownA ? depthA : depthB;
    const float otherDepth = unknownA ? depthB : depthA;
    const float liquidHeight = unknownA ? heightA : heightB;
    const float otherHeight = unknownA ? heightB : heightA;
    const float theta = liquidDepth / max(liquidDepth - otherDepth, 1e-12f);
    face.coef = 1.0f / clamp(theta, LQ_THETA_MIN, 1.0f);
    face.surface = LQ_G * (liquidHeight + saturate(theta) * (otherHeight - liquidHeight));
    return face;
}

// 同じレベルの面(PairPlus / PairMinus)。隣が別のレベルの面は閉じた面として返る(T-1544 で LqFaceRef の面を足す)
struct LqPair {
    bool open;
    uint cellA;
    uint cellB;
    int3 pointA;
    int3 pointB;
    uint level;
};

int3 AxisStep(uint axis) {
    return axis == 0u ? int3(1, 0, 0) : (axis == 1u ? int3(0, 1, 0) : int3(0, 0, 1));
}

LqPair PairPlus(uint cell, int3 p, uint level, uint axis) {
    LqPair pair;
    pair.level = level;
    pair.cellA = cell;
    pair.pointA = p;
    pair.pointB = p + AxisStep(axis);
    pair.cellB = CellAt(pair.pointB, level);
    pair.open = pair.cellB != LQ_NONE && !IsSolid(cell) && !IsSolid(pair.cellB);
    return pair;
}

LqPair PairMinus(uint cell, int3 p, uint level, uint axis) {
    LqPair pair;
    pair.level = level;
    pair.cellB = cell;
    pair.pointB = p;
    pair.pointA = p - AxisStep(axis);
    pair.cellA = CellAt(pair.pointA, level);
    pair.open = pair.cellA != LQ_NONE && !IsSolid(cell) && !IsSolid(pair.cellA);
    return pair;
}

LqFace FaceOf(LqPair pair, uint axis) {
    const uint level = pair.level;
    return MakeFace(IsUnknown(pair.cellA, pair.pointA, level), IsUnknown(pair.cellB, pair.pointB, level),
                    Depth(pair.cellA, pair.pointA, level), Depth(pair.cellB, pair.pointB, level),
                    CenterHeight(pair.pointA, level), CenterHeight(pair.pointB, level), axis == 1u, EdgeOf(level));
}

// --- レベルをまたぐ面(T-1536。T-1478 結果 2 の 1・ADR-0551 の 3・T-1454 §8)---
// 細かい側が持ち主・a = 低い側・b = 高い側(同じレベルの面と同じ向き)。粗いセルの面は細かい面 4 つ(sub = 他の 2 軸の下位 bit)。
// どちらの側から探しても同じ関数(BoundaryFace)で作る = 同じ値。2:1 だけ(レベルの差は 1)
struct LqFaceRef {
    bool found;
    uint cellA;
    uint cellB;
    int3 pointA;  // それぞれのレベルの中の位置
    int3 pointB;
    uint levelA;
    uint levelB;
    uint axis;
    uint sub;        // 粗い面の中の細かい面(0〜3)
    float weight;    // A / cellEdge²(面は細かい面 = 4^細かいレベル)
    float distance;  // d / cellEdge =(dx細 + dx粗)/ 2 / cellEdge = 1.5 × 2^細かいレベル
    float offsetA;   // 横の面の下端 − a の下端(m。縦の面は 0)
    float offsetB;
    float height;  // 横の面の高さ(m。縦の面は 0)
};

LqFaceRef NoFace() {
    LqFaceRef face = (LqFaceRef)0;
    face.found = false;
    face.cellA = LQ_NONE;
    face.cellB = LQ_NONE;
    return face;
}

// 軸に直交する 2 軸の 1 歩(sub の bit 0・bit 1)
int3 OtherStepLow(uint axis) {
    return axis == 0u ? int3(0, 1, 0) : int3(1, 0, 0);
}

int3 OtherStepHigh(uint axis) {
    return axis == 2u ? int3(0, 1, 0) : int3(0, 0, 1);
}

uint SubOf(int3 fine, uint axis) {
    return ((uint)dot(fine, OtherStepLow(axis)) & 1u) | (((uint)dot(fine, OtherStepHigh(axis)) & 1u) << 1u);
}

// 細かいセル fine(レベル fineLevel)と粗いセル coarse の面。fineIsA = 細かい側が低い側
LqFaceRef BoundaryFace(uint fineCell, int3 fine, uint fineLevel, uint coarseCell, int3 coarse, uint axis,
                       bool fineIsA) {
    LqFaceRef face = NoFace();
    if (fineCell == LQ_NONE || coarseCell == LQ_NONE)
        return face;

    const float edgeFine = EdgeOf(fineLevel);
    const bool horizontal = axis != 1u;
    const float coarseOffset = horizontal ? (float)(fine.y & 1) * edgeFine : 0.0f;
    face.found = true;
    face.cellA = fineIsA ? fineCell : coarseCell;
    face.cellB = fineIsA ? coarseCell : fineCell;
    face.pointA = fineIsA ? fine : coarse;
    face.pointB = fineIsA ? coarse : fine;
    face.levelA = fineIsA ? fineLevel : fineLevel + 1u;
    face.levelB = fineIsA ? fineLevel + 1u : fineLevel;
    face.axis = axis;
    face.sub = SubOf(fine, axis);
    face.weight = LevelScale(fineLevel) * LevelScale(fineLevel);
    face.distance = 1.5f * LevelScale(fineLevel);
    face.offsetA = fineIsA ? 0.0f : coarseOffset;
    face.offsetB = fineIsA ? coarseOffset : 0.0f;
    face.height = horizontal ? edgeFine : 0.0f;
    return face;
}

// 細かい側から: 同じレベルの隣が無い所で、粗いレベルの隣を探す(plus = + 側)
LqFaceRef CoarseFace(uint cell, int3 p, uint level, uint axis, bool plus) {
    const int3 step = AxisStep(axis);
    const int3 neighbor = plus ? p + step : p - step;
    const int3 coarse = neighbor >> 1;
    return BoundaryFace(cell, p, level, CellAt(coarse, level + 1u), coarse, axis, plus);
}

// 粗い側から: 同じレベルの隣が無い所で、細かいレベルの隣の面 sub(0〜3)を探す
LqFaceRef FineFace(uint cell, int3 p, uint level, uint axis, bool plus, uint sub) {
    if (level == 0u)
        return NoFace();

    const int3 step = AxisStep(axis);
    const int3 neighbor = plus ? p + step : p - step;
    const int3 fine = neighbor * 2 + (plus ? int3(0, 0, 0) : step) + OtherStepLow(axis) * (int)(sub & 1u) +
                      OtherStepHigh(axis) * (int)(sub >> 1u);
    return BoundaryFace(CellAt(fine, level - 1u), fine, level - 1u, cell, p, axis, !plus);
}

// 開き得る(両側が固くない)面か
bool BoundaryOpen(LqFaceRef face) {
    return face.found && !IsSolid(face.cellA) && !IsSolid(face.cellB);
}

// --- 器の疎なフィールド(T-1544。cell_page_store.hlsli の置き場の束。取る・返すは器の段 = 境目のページが変わった時だけ)---
uint StoreStart(uint field) {
    return pageStore[CpsBundleStartAddress(field)];
}

// セルのページ(プールの番号)のフィールドのページ(無ければ CPS_NO_PAGE)
uint FieldPageOf(uint field, uint slot) {
    return pageStore[StoreStart(field) + CpsPageOfAddress(slot)];
}

uint FieldWordAddress(uint field, uint fieldPage, uint word) {
    const uint start = StoreStart(field);
    return start + CpsDataAddress(pageStore[start + CPS_H_POOL_PAGES], pageStore[start + CPS_H_CAPACITY],
                                  pageStore[start + CPS_H_PAGE_WORDS], fieldPage, word);
}

// B-1(ADR-0590): 細かいレベルがあり、ページが端数を持つ粗いセルは、量を細かい単位(量 × 8 + 端数)で勘定する
uint FractionPage(uint cell, uint level) {
    if (level == 0u || !LevelPresent(level - 1u))
        return CPS_NO_PAGE;

    return FieldPageOf(CPS_FIELD_BOUNDARY_FRACTION, cell >> 9u);
}

// 液体の枠の番号(無ければ 0)。端数はセル × 8 枠 × u16 の液体の枠に置く
uint LiquidSlot(uint2 ids) {
    uint slot = 0;

    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (IdAt(ids, k) == liquidId)
            slot = k;
    }

    return slot;
}

uint FractionAddress(uint cell, uint fractionPage, uint liquidSlot) {
    return FieldWordAddress(CPS_FIELD_BOUNDARY_FRACTION, fractionPage, (cell & 511u) * 4u + (liquidSlot >> 1u));
}

uint FractionOf(uint cell, uint fractionPage) {
    if (fractionPage == CPS_NO_PAGE)
        return 0;

    const uint slot = LiquidSlot(pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u)));
    return (pageStore[FractionAddress(cell, fractionPage, slot)] >> ((slot & 1u) * 16u)) & 0xFFFFu;
}

// 勘定の単位の倍率(端数を持つ粗いセル = 8)と、その単位の中身
uint UnitScale(uint cell, uint level) {
    return FractionPage(cell, level) == CPS_NO_PAGE ? 1u : 8u;
}

uint HeldUnits(uint cell, uint level) {
    const uint page = FractionPage(cell, level);
    const uint liquid = LiquidOf(cell);
    return page == CPS_NO_PAGE ? liquid : liquid * 8u + FractionOf(cell, page);
}

// B-2: − 側に粗い隣を持つ細かいページの − 側の境目の面の速さ(3 面 × 64 セル × 気体 f16〔下〕+ 液体 f16〔上〕)
uint MinusFacePage(uint cell) {
    return FieldPageOf(CPS_FIELD_MINUS_FACE_SPEED, cell >> 9u);
}

uint MinusFaceAddress(uint cell, int3 p, uint axis) {
    const int3 local = p & 7;
    const uint faceCell = (uint)dot(local, OtherStepLow(axis)) + 8u * (uint)dot(local, OtherStepHigh(axis));
    return FieldWordAddress(CPS_FIELD_MINUS_FACE_SPEED, MinusFacePage(cell), axis * CP_PAGE_FACE_CELLS + faceCell);
}

// 速さのスクラッチの − 側の境目の面(f32 × 2 = x・z。セルの +x・+y・+z の f32 × 3 の後ろ = プール × 512 × 12 B から)
uint MinusVelocityAddress(uint cell, uint axis) {
    return poolPages * LQ_PAGE_CELLS * 12u + cell * 8u + (axis == 0u ? 0u : 4u);
}

float LoadMinusVelocity(uint cell, uint axis) {
    return asfloat(velocity.Load(MinusVelocityAddress(cell, axis)));
}

float StateMinusVelocity(uint cell, int3 p, uint axis) {
    if ((flags & LQ_FLAG_VELOCITY_F32) != 0u)
        return LoadMinusVelocity(cell, axis);

    return f16tof32(pageStore[MinusFaceAddress(cell, p, axis)] >> 16u);
}

// --- 境目の面を式に入れる(T-1544)。面は両側が同じ関数・同じ引数で作る = 係数・速さ・量が両側で同じ値 ---
// 使える面 = 開き得る + 粗い側が端数を持つ + 細かい側が + 側なら − 側の面の速さを持つ(そろわない面は閉じて stats[6] に数える)
bool BoundaryUsable(LqFaceRef face) {
    if (!BoundaryOpen(face))
        return false;

    const bool fineIsA = face.levelA < face.levelB;
    const uint coarse = fineIsA ? face.cellB : face.cellA;
    return FractionPage(coarse, max(face.levelA, face.levelB)) != CPS_NO_PAGE &&
           (fineIsA || MinusFacePage(face.cellB) != CPS_NO_PAGE);
}

// 同じレベルの隣が無い横の面か(レベルをまたぐ面は横だけ = 柱はいつも 1 つのレベルの中)
bool NeedsBoundary(int3 p, uint level, uint axis, bool plus) {
    if (axis == 1u)
        return false;

    return CellAt(plus ? p + AxisStep(axis) : p - AxisStep(axis), level) == LQ_NONE;
}

// 面 k(0 = 粗い隣・1〜4 = 細かい隣の sub 0〜3)。使えない面は found = false。自分が a ⇔ plus
LqFaceRef BoundaryAt(uint cell, int3 p, uint level, uint axis, bool plus, uint k) {
    LqFaceRef face = NoFace();
    if (k == 0u)
        face = CoarseFace(cell, p, level, axis, plus);
    else
        face = FineFace(cell, p, level, axis, plus, k - 1u);

    if (!BoundaryUsable(face))
        face.found = false;

    return face;
}

LqFace BoundaryShape(LqFaceRef face) {
    return MakeFace(IsUnknown(face.cellA, face.pointA, face.levelA), IsUnknown(face.cellB, face.pointB, face.levelB),
                    Depth(face.cellA, face.pointA, face.levelA), Depth(face.cellB, face.pointB, face.levelB),
                    CenterHeight(face.pointA, face.levelA), CenterHeight(face.pointB, face.levelB), false,
                    EdgeOf(face.levelA));
}

// 行列の係数(A /(d θ)÷ cellEdge)
float BoundaryCoef(LqFaceRef face, LqFace shape) {
    return shape.pressure ? shape.coef * (face.weight / face.distance) : 0.0f;
}

// 面の速さのスクラッチ(細かい側が a = 細かいセルの + 側・b = 細かいセルの − 側の面)
float BoundarySpeed(LqFaceRef face) {
    return face.levelA < face.levelB ? LoadVelocity(face.cellA, face.axis) : LoadMinusVelocity(face.cellB, face.axis);
}

// --- 数の形(LIQUID_SOLVE_INT64 で切り替わるのはここだけ)---
#if LIQUID_SOLVE_INT64
LqVec ToVec(float value) {
    return (int64_t)(value * LQ_VEC_SCALE);
}

float FromVec(LqVec value) {
    return (float)value * (1.0f / LQ_VEC_SCALE);
}

uint CoefBits(float coef) {
    return (uint)(coef * 65536.0f + 0.5f);
}

int64_t CoefOf(uint bits) {
    return (int64_t)bits;
}

float CoefFloat(uint bits) {
    return (float)bits * (1.0f / 65536.0f);
}

uint DiagBits(float diag, uint diagSum) {
    return diagSum;
}

LqVec Dot(LqVec a, LqVec b) {
    return (a >> LQ_DOT_SHIFT) * (b >> LQ_DOT_SHIFT);
}

LqVec Scale(int scaleQ16, LqVec value) {
    return ((int64_t)scaleQ16 * value) >> 16;
}

LqVec MatrixRow(int64_t sum) {
    return sum >> 16;
}

int AlphaOf() {
    return (int)scalars.Load(8);
}

int BetaOf() {
    return (int)scalars.Load(12);
}

typedef int64_t LqSum;
#else
LqVec ToVec(float value) {
    return value;
}

float FromVec(LqVec value) {
    return value;
}

uint CoefBits(float coef) {
    return asuint(coef);
}

float CoefOf(uint bits) {
    return asfloat(bits);
}

float CoefFloat(uint bits) {
    return asfloat(bits);
}

uint DiagBits(float diag, uint diagSum) {
    return asuint(diag);
}

LqVec Dot(LqVec a, LqVec b) {
    return a * b;
}

LqVec Scale(float scale, LqVec value) {
    return scale * value;
}

LqVec MatrixRow(float sum) {
    return sum;
}

float AlphaOf() {
    return asfloat(scalars.Load(4));
}

float BetaOf() {
    return asfloat(scalars.Load(8));
}

typedef float LqSum;
#endif

// --- グループの和(決まった木の順)→ ページの番号の位置へ ---
groupshared LqVec s_sum[LQ_REDUCE_GROUP];

void PageSum(uint thread, uint slot, LqVec value) {
    s_sum[thread] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LQ_PAGE_CELLS / 2u; width > 0u; width >>= 1u) {
        if (thread < width)
            s_sum[thread] += s_sum[thread + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (thread == 0u)
        partials[slot] = s_sum[0];
}

// --- ページの縦 8 セルの前処理(T-1454 §1): z = M⁻¹ r。M = A の縦の 3 重対角をページの中で切ったもの ---
// グループの全スレッドで呼ぶ(バリアあり)。柱(x, z)ごとに y = 0 のスレッドが下から上へ(Thomas 法)・上から下へ戻す
groupshared float s_tileValue[LQ_PAGE_CELLS];
groupshared float s_tileDiag[LQ_PAGE_CELLS];
groupshared float s_tileUpper[LQ_PAGE_CELLS];

float PagePrecondition(uint thread, float r, uint4 coef) {
    s_tileValue[thread] = r;
    s_tileDiag[thread] = coef.w != 0u ? CoefFloat(coef.w) : 0.0f;
    s_tileUpper[thread] = coef.w != 0u ? CoefFloat(coef.y) : 0.0f;
    GroupMemoryBarrierWithGroupSync();

    if (((thread >> 3u) & 7u) == 0u) {
        float upperOf[8];
        float coupling = 0;
        float upperBelow = 0;
        float valueBelow = 0;

        [unroll] for (uint level = 0; level < 8u; ++level) {
            const uint at = thread + level * 8u;
            const float diag = s_tileDiag[at];
            const bool aboveUnknown = level + 1u < 8u && s_tileDiag[min(at + 8u, LQ_PAGE_CELLS - 1u)] != 0;
            const float upper = diag != 0 && aboveUnknown ? -s_tileUpper[at] : 0.0f;
            upperOf[level] = 0;
            if (diag == 0) {
                coupling = 0;
                continue;
            }

            const float denominator = diag - coupling * upperBelow;
            upperBelow = upper / denominator;
            valueBelow = (s_tileValue[at] - coupling * valueBelow) / denominator;
            upperOf[level] = upperBelow;
            s_tileValue[at] = valueBelow;
            coupling = upper;
        }

        float zAbove = 0;
        [unroll] for (uint down = 0; down < 8u; ++down) {
            const uint level = 7u - down;
            const uint at = thread + level * 8u;
            if (s_tileDiag[at] == 0) {
                zAbove = 0;
                continue;
            }

            zAbove = s_tileValue[at] - upperOf[level] * zAbove;
            s_tileValue[at] = zAbove;
        }
    }

    GroupMemoryBarrierWithGroupSync();
    return s_tileValue[thread];
}

// --- 体積の移し(整数)。面の量は a・b・軸・速さだけから決まる(両側が同じ値)---
struct LqTransfer {
    uint amount;  // 縮める前
    bool upward;  // a → b
};

// 縦の面(a = 下)の上の水が支えられているか: a が満ちている、または a が濡れていて a の下が満ちている・床・壁(水面の層の上に乗った水)。
// 面の両側のセルの計算で同じ値になるよう、a とその下だけを読む
bool Supported(LqPair pair) {
    const float edge = EdgeOf(pair.level);
    const uint lower = LiquidOf(pair.cellA);
    if (IsFull(lower, edge))
        return true;
    if (!IsWet(lower, edge))
        return false;

    const uint floorCell = CellAt(pair.pointA - int3(0, 1, 0), pair.level);
    return floorCell == LQ_NONE || IsSolid(floorCell) || IsFull(LiquidOf(floorCell), edge);
}

LqTransfer TransferOf(LqPair pair, uint axis, uint awake) {
    LqTransfer transfer;
    const float speed = LoadVelocity(pair.cellA, axis);
    transfer.upward = speed > 0;
    if (NeumannFace(awake, pair.cellA,
                    pair.cellB)) {  // 長い側の境目の Neumann: 持ち主が動かした量は預かりで受け取った(T-1663)
        transfer.amount = 0u;
        return transfer;
    }

    const uint have = LiquidOf(transfer.upward ? pair.cellA : pair.cellB);
    // 最も近い整数(切り捨ては波を遅らせる = T-1453)
    // 面の時間幅(T-1623): 両側のセルが同じ幅で数える = 出し手と受け手の量が同じ
    const float seconds = StepSeconds(FaceStepTicks(awake, pair.cellA, pair.cellB));
    const float magnitude = abs(speed) * (seconds / EdgeOf(pair.level)) * (float)LQ_FULL;
    // 下向き: 水が下に支えられていれば(下のセルが満ちている = 丸めで欠けたセルも満ち、または下のセルが濡れていて、その下が満ちているか床)
    // 水はセルの底に溜まっている = 面いっぱい(柱の和と同じ)。支えが無ければ落ちている水で、面のうち水が掛かるのは満ち具合の分(横の面と同じ。
    // T-1506: 面いっぱいで移すと、薄い幕の水は毎ティック下のセルの底へ移った扱いになり速さ ÷ 満ち具合で落ち、移流した速さが追いつかない)
    const bool supported = (flags & LQ_FLAG_FALL_WHOLE_FACE) != 0u || axis != 1u || transfer.upward || Supported(pair);
    if (axis == 1u && supported) {
        const uint nearest = (uint)(magnitude + 0.5f);
        transfer.amount = transfer.upward ? (have >= LQ_FULL ? nearest : 0u) : min(nearest, have);
    } else {
        transfer.amount = (uint)(magnitude * ((float)min(have, LQ_FULL) / (float)LQ_FULL) + 0.5f);
    }

    return transfer;
}

// 出る合計(勘定の単位)が中身を超える出し手は、面ごとに 量 × 中身 ÷ 出る合計(勘定の単位で切り捨て → 面の単位へ切り捨て)。
// scale = 面の単位 → 出し手の勘定の単位
uint ShrinkUnits(uint amount, uint scale, uint donor, uint donorLevel) {
    const uint have = HeldUnits(donor, donorLevel);
    const uint outgoing = outflowTotal[donor];
    return outgoing > have ? (uint)(((uint64_t)(amount * scale) * have) / outgoing) / scale : amount;
}

// 出る合計が中身を超える出し手は、面ごとに 量 × 中身 ÷ 出る合計(切り捨て)。端数を持つ粗い出し手は細かい単位で比べる。
// awake = 計算する起きたセル(出し手が同じページなら見出しを読まない。T-1535 2 本目)
uint Scaled(LqTransfer transfer, LqPair pair, uint awake) {
    const uint donor = transfer.upward ? pair.cellA : pair.cellB;
    // スリープした出し手は出る合計を数えない(凍った中身を超えない分だけ。T-1535)
    if (AsleepFrom(awake, donor))
        return min(transfer.amount, LiquidOf(donor));
    if (FractionPage(donor, pair.level) != CPS_NO_PAGE)
        return ShrinkUnits(transfer.amount, 8u, donor, pair.level);

    const uint have = LiquidOf(donor);
    const uint outgoing = outflowTotal[donor];
    return outgoing > have ? (uint)(((uint64_t)transfer.amount * have) / outgoing) : transfer.amount;
}

// 境目の面の量(細かい単位の最も近い整数・ADR-0590)。出し手の水が掛かるのは面の縦の範囲の濡れの割合
// (粗い出し手は面の下端 offset から。細かい出し手は満ち具合 = 同じレベルの横の面と同じ)
LqTransfer BoundaryTransferOf(LqFaceRef face, uint awake) {
    LqTransfer transfer;
    const float speed = BoundarySpeed(face);
    transfer.upward = speed > 0;
    const uint donor = transfer.upward ? face.cellA : face.cellB;
    const uint donorLevel = transfer.upward ? face.levelA : face.levelB;
    const float offset = transfer.upward ? face.offsetA : face.offsetB;
    const float fill = (float)min(LiquidOf(donor), LQ_FULL) / (float)LQ_FULL;
    const float wet = saturate((fill * EdgeOf(donorLevel) - offset) / face.height);
    const float seconds = StepSeconds(FaceStepTicks(awake, face.cellA, face.cellB));
    const float magnitude = abs(speed) * (seconds / EdgeOf(min(face.levelA, face.levelB))) * (float)LQ_FULL;
    transfer.amount = (uint)(magnitude * wet + 0.5f);
    return transfer;
}

// 面の側(a / b)のセルの勘定の単位の倍率: 粗い側は細かい単位そのまま(端数を持つ)・細かい側は自分の倍率
uint BoundaryUnits(LqFaceRef face, bool sideA) {
    const uint level = sideA ? face.levelA : face.levelB;
    if (level > min(face.levelA, face.levelB))
        return 1u;

    return UnitScale(sideA ? face.cellA : face.cellB, level);
}

// 縮めた後の量(細かい単位)
uint BoundaryScaled(LqTransfer transfer, LqFaceRef face) {
    const uint donor = transfer.upward ? face.cellA : face.cellB;
    const uint donorLevel = transfer.upward ? face.levelA : face.levelB;
    return ShrinkUnits(transfer.amount, BoundaryUnits(face, transfer.upward), donor, donorLevel);
}

// 面で実際に移る量(a → b を正)。閉じた面は 0
float MovedOf(LqPair pair, uint axis, uint awake) {
    if (!pair.open)
        return 0.0f;

    const LqTransfer transfer = TransferOf(pair, axis, awake);
    const float moved = (float)Scaled(transfer, pair, awake);
    return transfer.upward ? moved : -moved;
}

// --- 運動量の移流(保存形・3 軸。T-1464 の lip.py の carry_momentum と同じ式。縦は T-1506: 運ばないと流れ続ける幕の面が
// 毎ティック g dt ずつ速くなり続け〔∂v/∂t = g のまま・v ∂v/∂y が無い〕、水が入ったばかりのセルの下の面は 0 から加速し直す)---
// 面 f(セル a の + 側)の質量 = 両側のセルの移す前の量の平均。a の中を通る量 = a の − 側の面と f の量の平均で、流れてくる側の面の速さを運ぶ
// (b の中も同じ)。新しい速さ = (質量 × 速さ + 入る運動量 − 出る運動量)÷ 移した後の質量。量の単位は 1/LQ_FULL のまま(比なので消える)
float CarriedVelocity(uint cell, int3 p, uint level, uint axis) {
    const LqPair face = PairPlus(cell, p, level, axis);
    const float speed = LoadVelocity(cell, axis);
    if (!face.open)
        return speed;

    const LqPair before = PairMinus(cell, p, level, axis);
    const LqPair after = PairPlus(face.cellB, face.pointB, level, axis);
    const float movedBefore = MovedOf(before, axis, cell);
    const float moved = MovedOf(face, axis, cell);
    const float movedAfter = MovedOf(after, axis, cell);
    const float speedBefore = before.open ? LoadVelocity(before.cellA, axis) : 0.0f;
    const float speedAfter = after.open ? LoadVelocity(face.cellB, axis) : 0.0f;

    const float fluxIn = 0.5f * (movedBefore + moved);
    const float fluxOut = 0.5f * (moved + movedAfter);
    const float momentumIn = fluxIn * (fluxIn > 0 ? speedBefore : speed);
    const float momentumOut = fluxOut * (fluxOut > 0 ? speed : speedAfter);
    const float massOld = 0.5f * ((float)LiquidOf(cell) + (float)LiquidOf(face.cellB));
    const float massNew = massOld + fluxIn - fluxOut;
    const float carried = massNew > 0.5f ? (massOld * speed + momentumIn - momentumOut) / massNew : speed;

    // 新しい極値を作らない(運ぶ 3 つの面の速さの範囲に収める)。面の質量は両側のセルの平均で、移しはセルごとに縮めるので、
    // 薄い水では出る量が面の質量を超えて重みが負になり得る(T-1477: 深い水の水面の層で振れが増えた)
    const float low = min(speed, min(speedBefore, speedAfter));
    const float high = max(speed, max(speedBefore, speedAfter));
    return clamp(carried, low, high);
}

#endif  // LIQUID_PRESSURE_HLSLI
