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
// 今の範囲(T-1476): 一様な輪 1 つ・スリープなし・液体は 1 種(liquidId)・壁は枠 0 が wallId のセル。未知数は柱の和の η
// (局所の高さの関数は T-1477)。運動量の移流なし(T-1477 で保存形)。柱の η とオーバーフローは 1 スレッド 1 柱の段(LqSettle)。
#ifndef LIQUID_PRESSURE_HLSLI
#define LIQUID_PRESSURE_HLSLI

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

static const uint LQ_FULL = 60000u;  // 量の 1.0(design-cells §1 の注)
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
    uint pagesX;  // 輪のページの数(セルは × 8)
    uint pagesY;
    uint pagesZ;
    uint listCount;  // ウェイクしている液体のページの数(= グループの数)
    float cellEdge;  // m
    float damp;      // 1 ティックの摩擦の掛け目
    float wetDepth;  // 濡れの線(m。液体の表の値。T-1464)
    uint reduceMode;
    uint poolPages;  // ページのプールの大きさ(部分和の数)
    uint liquidId;
    uint wallId;
    uint flags;
};

RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
RWStructuredBuffer<uint> pageOf : register(u2);      // ページの位置(x + X (z + Z y))→ プールの番号(無ければ LQ_NONE)
RWStructuredBuffer<uint> awakeList : register(u3);   // ウェイクしている液体のページの位置
RWStructuredBuffer<float> columnEta : register(u4);  // 柱の水面の高さ(m)
RWByteAddressBuffer velocity : register(u5);         // セルの +x・+y・+z の面の速さ(f32 × 3)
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
RWStructuredBuffer<uint> stats : register(u17);       // [0] 柱の上から失った量・[1] 枠が無く入れられなかった回数

// --- 番地 ---
uint3 WorldCells() {
    return uint3(pagesX, pagesY, pagesZ) * 8u;
}

uint PageCoordIndex(uint3 page) {
    return page.x + pagesX * (page.z + pagesZ * page.y);
}

uint3 PageCoordOf(uint index) {
    return uint3(index % pagesX, index / (pagesX * pagesZ), (index / pagesX) % pagesZ);
}

uint LocalIndex(uint3 local) {
    return (local.z * 8u + local.y) * 8u + local.x;
}

// セルの番号 = ページのプールの番号 × 512 + ページの中の番号。輪の外・ページが無い = LQ_NONE
uint CellAt(int3 p) {
    if (any(p < 0) || any(p >= (int3)WorldCells()))
        return LQ_NONE;

    const uint slot = pageOf[PageCoordIndex((uint3)p >> 3u)];
    return slot == LQ_NONE ? LQ_NONE : slot * LQ_PAGE_CELLS + LocalIndex((uint3)p & 7u);
}

uint PlaneAddress(uint cell, uint plane, uint stride) {
    return (cell >> 9u) * LQ_PAGE_BYTES + plane + (cell & 511u) * stride;
}

// グループ(= 1 ページ)のスレッドのセル
struct LqThread {
    int3 p;
    uint cell;
    uint slot;
};

LqThread ThreadOf(uint group, uint thread) {
    const uint coord = awakeList[group];
    const uint3 page = PageCoordOf(coord);
    LqThread self;
    self.slot = pageOf[coord];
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

LqCell LoadCell(uint cell) {
    const uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
    LqCell result;
    result.solid = wallId != 0 && IdAt(ids, 0) == wallId;
    result.liquid = 0;

    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (IdAt(ids, k) == liquidId)
            result.liquid = AmountAt(amounts, k);
    }

    return result;
}

bool IsSolid(uint cell) {
    return LoadCell(cell).solid;
}

uint LiquidOf(uint cell) {
    return LoadCell(cell).liquid;
}

// 枠の液体の量を置き換える(無ければ空きの枠へ・0 なら枠を空ける)。枠は ID の昇順・空きは後ろ(8 つの比べの網で並べ直す)
#define LQ_SWAP(a, b)                 \
    if (keys[a] > keys[b]) {          \
        const uint swapped = keys[a]; \
        keys[a] = keys[b];            \
        keys[b] = swapped;            \
    }

void SetLiquid(inout uint2 ids, inout uint4 amounts, uint value) {
    uint keys[8];
    bool found = false;

    [unroll] for (uint k = 0; k < 8u; ++k) {
        const uint id = IdAt(ids, k);
        keys[k] = id == 0u ? 0xFFFFFFFFu : ((id << 16u) | AmountAt(amounts, k));
        if (id == liquidId) {
            keys[k] = value > 0u ? ((liquidId << 16u) | value) : 0xFFFFFFFFu;
            found = true;
        }
    }

    if (!found && value > 0u) {
        if (keys[7] == 0xFFFFFFFFu)
            keys[7] = (liquidId << 16u) | value;
        else
            InterlockedAdd(stats[1], 1u);
    }

    LQ_SWAP(0, 1)
    LQ_SWAP(2, 3)
    LQ_SWAP(4, 5) LQ_SWAP(6, 7) LQ_SWAP(0, 2) LQ_SWAP(1, 3) LQ_SWAP(4, 6) LQ_SWAP(5, 7) LQ_SWAP(1, 2) LQ_SWAP(5, 6)
        LQ_SWAP(0, 4) LQ_SWAP(3, 7) LQ_SWAP(1, 5) LQ_SWAP(2, 6) LQ_SWAP(1, 4) LQ_SWAP(3, 6) LQ_SWAP(2, 4) LQ_SWAP(3, 5)
            LQ_SWAP(3, 4)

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

// --- 濡れ(T-1464・T-1454 §0): セルの中の水の深さ ≥ 線(m)。未知数・圧の外の横の面・縦の止まりの 3 か所がこれを呼ぶ ---
uint WetUnits() {
    return wetDepth <= 0.0f ? 1u : (uint)ceil(wetDepth * (float)LQ_FULL / cellEdge);
}

bool IsWet(uint liquid) {
    return liquid >= WetUnits();
}

// --- 柱の水面 ---
uint ColumnOf(int3 p) {
    return (uint)p.x + WorldCells().x * (uint)p.z;
}

float CenterHeight(int3 p) {
    return ((float)p.y + 0.5f) * cellEdge;
}

float Depth(int3 p) {
    return columnEta[ColumnOf(p)] - CenterHeight(p);
}

// 未知数 = 固くなく・濡れていて・中心が柱の水面より下
bool IsUnknown(uint cell, int3 p) {
    const LqCell data = LoadCell(cell);
    return !data.solid && IsWet(data.liquid) && Depth(p) > 0;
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
// 0 へ向かう丸めと同じ減り方。HLSL の f32tof16 の丸めの決まりは未確認なので、隣の値と比べて近い方を選ぶ = 決まった式)
uint ToHalfNearest(float value) {
    const uint bits = f32tof16(value);
    if ((bits & 0x7C00u) == 0x7C00u)
        return bits;

    const uint next = bits + 1u;  // 大きさが 1 つ上(符号は同じ)
    const float low = f16tof32(bits);
    const float high = f16tof32(next);
    return abs(value - low) <= abs(high - value) ? bits : next;
}

// 液体の P の暖めた始まり(面 C の f16。静水からのずれ)
float WarmOf(uint cell) {
    const uint2 c = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_C, 8u));
    return f16tof32(c.x >> 16u);
}

// --- 面(a = 低い側・b = 高い側。どちらのセルが計算しても同じ引数の順 = 同じ値)---
struct LqFace {
    bool pressure;  // どちらかが未知数
    bool ghost;     // 片方だけが未知数(水面)
    float coef;     // 1/θ
    float surface;  // 水面の P = g × 水面の高さ
};

LqFace MakeFace(bool unknownA, bool unknownB, float depthA, float depthB, float heightA, float heightB) {
    LqFace face;
    face.pressure = unknownA || unknownB;
    face.ghost = unknownA != unknownB;
    face.coef = face.pressure ? 1.0f : 0.0f;
    face.surface = 0;
    if (!face.ghost)
        return face;

    const float liquidDepth = unknownA ? depthA : depthB;
    const float otherDepth = unknownA ? depthB : depthA;
    const float liquidHeight = unknownA ? heightA : heightB;
    const float otherHeight = unknownA ? heightB : heightA;
    const float theta = liquidDepth / max(liquidDepth - otherDepth, 1e-12f);
    face.coef = 1.0f / clamp(theta, LQ_THETA_MIN, 1.0f);
    face.surface = LQ_G * (liquidHeight + saturate(theta) * (otherHeight - liquidHeight));
    return face;
}

struct LqPair {
    bool open;
    uint cellA;
    uint cellB;
    int3 pointA;
    int3 pointB;
};

int3 AxisStep(uint axis) {
    return axis == 0u ? int3(1, 0, 0) : (axis == 1u ? int3(0, 1, 0) : int3(0, 0, 1));
}

LqPair PairPlus(uint cell, int3 p, uint axis) {
    LqPair pair;
    pair.cellA = cell;
    pair.pointA = p;
    pair.pointB = p + AxisStep(axis);
    pair.cellB = CellAt(pair.pointB);
    pair.open = pair.cellB != LQ_NONE && !IsSolid(cell) && !IsSolid(pair.cellB);
    return pair;
}

LqPair PairMinus(uint cell, int3 p, uint axis) {
    LqPair pair;
    pair.cellB = cell;
    pair.pointB = p;
    pair.pointA = p - AxisStep(axis);
    pair.cellA = CellAt(pair.pointA);
    pair.open = pair.cellA != LQ_NONE && !IsSolid(cell) && !IsSolid(pair.cellA);
    return pair;
}

LqFace FaceOf(LqPair pair) {
    return MakeFace(IsUnknown(pair.cellA, pair.pointA), IsUnknown(pair.cellB, pair.pointB), Depth(pair.pointA),
                    Depth(pair.pointB), CenterHeight(pair.pointA), CenterHeight(pair.pointB));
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

LqTransfer TransferOf(LqPair pair, uint axis) {
    LqTransfer transfer;
    const float speed = LoadVelocity(pair.cellA, axis);
    transfer.upward = speed > 0;
    const uint have = LiquidOf(transfer.upward ? pair.cellA : pair.cellB);
    // 最も近い整数(切り捨ては波を遅らせる = T-1453)
    const float magnitude = abs(speed) * (LQ_DT / cellEdge) * (float)LQ_FULL;
    if (axis == 1u) {
        const uint nearest = (uint)(magnitude + 0.5f);
        transfer.amount = transfer.upward ? (have >= LQ_FULL ? nearest : 0u) : min(nearest, have);
    } else {
        transfer.amount = (uint)(magnitude * ((float)min(have, LQ_FULL) / (float)LQ_FULL) + 0.5f);
    }

    return transfer;
}

// 出る合計が中身を超える出し手は、面ごとに 量 × 中身 ÷ 出る合計(切り捨て)
uint Scaled(LqTransfer transfer, LqPair pair) {
    const uint donor = transfer.upward ? pair.cellA : pair.cellB;
    const uint have = LiquidOf(donor);
    const uint outgoing = outflowTotal[donor];
    return outgoing > have ? (uint)(((uint64_t)transfer.amount * have) / outgoing) : transfer.amount;
}

#endif  // LIQUID_PRESSURE_HLSLI
