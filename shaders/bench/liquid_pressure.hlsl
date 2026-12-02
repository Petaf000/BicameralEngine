// liquid_pressure.hlsl — 液体のセルだけの陰解法の圧力(C3)の捨てる試作(T-1453・ADR-0563・D-728)。
// 一様な 3 次元の格子(x・上 y・z。添字 = x + nx × (z + nz × y))の上で、tools/liquid_implicit_proto/lip.py の 1 ティックを GPU に移したもの:
//   予測(摩擦・圧の外の縦の面の重さ)→ 組み立て(液体のセルだけを未知数・水面は ghost fluid・ピエゾ水頭)→ 残差
//   → 前処理付き共役勾配(Jacobi・回数は固定)→ 面の速さ → 体積の移し(整数の量・面の両側が同じ値を計算)→ オーバーフローを上へ・柱の水面。
// 解きの数の形は 2 つ(LP_INT64 で選ぶ): 0 = 32bit の浮動小数点(D-728 の (c))・1 = 64bit の整数(比べの (b))。量はどちらも整数。
// 決まった順の集め方だけを使う(原子的な浮動小数点の足し算なし。和はグループの中の木 → 1 グループで決まった順に)= 同じ機械で同じ結果(D-709)。
// 呼ぶ順は tests/gpu_liquid_pressure_bench.cpp。shaders/bench/ は float_check の外(計測だけ。シミュからは使わない)。

#ifndef LP_INT64
#define LP_INT64 0
#endif

#define LP_GROUP 256
#define LP_COLUMN_GROUP 64
#define LP_REDUCE_GROUP 1024
#define LP_FULL 60000u
#define LP_SOLID 0x80000000u
#define LP_AMOUNT_MASK 0x7FFFFFFFu

static const float LP_G = 9.80665f;
static const float LP_DT = 1.0f / 60.0f;
static const float LP_THETA_MIN = 0.001f;

#if LP_INT64
typedef int64_t LpVec;
static const float LP_VEC_SCALE = 1048576.0f;  // ピエゾ水頭を 2^20 倍の整数で持つ
#define LP_DOT_SHIFT 6                         // 内積は 2^6 で割ってから掛ける(2^64 を超えない)
#else
typedef float LpVec;
#endif

cbuffer LpConstants : register(b0) {
    uint nx;
    uint ny;
    uint nz;
    uint cellCount;
    float cellEdge;
    float damp;
    uint partialCount;
    uint reduceMode;
};

RWStructuredBuffer<uint> amount : register(u0);         // 量(1.0 = LP_FULL)+ 固い物のフラグ
RWStructuredBuffer<uint> amountNext : register(u1);     // 移した後(オーバーフローる前)
RWByteAddressBuffer velocity : register(u2);            // 自分の +x・+y・+z の面の速さ(float × 3)
RWStructuredBuffer<float> columnEta : register(u3);     // 柱の水面の高さ(m)
RWStructuredBuffer<uint4> coefficients : register(u4);  // +x・+y・+z の面の係数 1/θ と対角(未知数でなければ 0)
RWStructuredBuffer<LpVec> pressure : register(u5);      // 解(ピエゾ水頭 P)。前のティックの値で始める
RWStructuredBuffer<LpVec> residual : register(u6);
RWStructuredBuffer<LpVec> directionOld : register(u7);
RWStructuredBuffer<LpVec> directionNew : register(u8);
RWStructuredBuffer<LpVec> preconditioned : register(u9);
RWStructuredBuffer<LpVec> product : register(u10);
RWStructuredBuffer<LpVec> partials : register(u11);  // グループごとの内積
RWByteAddressBuffer scalars : register(u12);         // 浮動: rz・α・β / 整数: rz(i64)・α(Q16)・β(Q16)
RWStructuredBuffer<uint> outflowTotal : register(u13);
RWStructuredBuffer<uint> stats : register(u14);  // [0] 柱の上からオーバーフローて失った量

groupshared LpVec s_sum[LP_REDUCE_GROUP];

// --- 格子 ---
uint3 CellCoord(uint cell) {
    const uint x = cell % nx;
    const uint rest = cell / nx;
    return uint3(x, rest / nz, rest % nz);
}

uint CellIndex(uint3 p) {
    return p.x + nx * (p.z + nz * p.y);
}

uint ColumnOf(uint3 p) {
    return p.x + nx * p.z;
}

uint3 AxisStep(uint axis) {
    return axis == 0 ? uint3(1, 0, 0) : (axis == 1 ? uint3(0, 1, 0) : uint3(0, 0, 1));
}

bool InsidePlus(uint3 p, uint axis) {
    return axis == 0 ? p.x + 1 < nx : (axis == 1 ? p.y + 1 < ny : p.z + 1 < nz);
}

bool InsideMinus(uint3 p, uint axis) {
    return axis == 0 ? p.x > 0 : (axis == 1 ? p.y > 0 : p.z > 0);
}

bool IsSolid(uint cell) {
    return (amount[cell] & LP_SOLID) != 0;
}

uint AmountOf(uint cell) {
    return amount[cell] & LP_AMOUNT_MASK;
}

float CenterHeight(uint3 p) {
    return ((float)p.y + 0.5f) * cellEdge;
}

// 柱の水面から中心までの深さ ψ(> 0 なら中心が水の中)
float Depth(uint3 p) {
    return columnEta[ColumnOf(p)] - CenterHeight(p);
}

// 未知数 = 固くなく・水があり・中心が柱の水面より下(lip.py の unk)
bool IsUnknown(uint cell, uint3 p) {
    const uint raw = amount[cell];
    return (raw & LP_SOLID) == 0 && raw != 0 && Depth(p) > 0;
}

float LoadVelocity(uint cell, uint axis) {
    return asfloat(velocity.Load(cell * 12 + axis * 4));
}

// --- 面(a = 低い添字の側・b = 高い側。どちらのセルが計算しても同じ引数の順で呼ぶ = 同じ値)---
struct LpFace {
    bool pressure;  // どちらかが未知数
    bool ghost;     // 片方だけが未知数(水面)
    float coef;     // 1/θ(θ は距離だけ下限で切る)
    float surface;  // 水面の P = g × 水面の高さ(切らない θ で)
};

LpFace MakeFace(bool unknownA, bool unknownB, float depthA, float depthB, float heightA, float heightB) {
    LpFace face;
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
    face.coef = 1.0f / clamp(theta, LP_THETA_MIN, 1.0f);
    face.surface = LP_G * (liquidHeight + saturate(theta) * (otherHeight - liquidHeight));
    return face;
}

// 面の両側の情報(b が無い・固いなら open = false)
struct LpPair {
    bool open;
    uint cellA;
    uint cellB;
    uint3 pointA;
    uint3 pointB;
};

LpPair PairPlus(uint cell, uint3 p, uint axis) {
    LpPair pair;
    pair.cellA = cell;
    pair.pointA = p;
    pair.pointB = p + AxisStep(axis);
    pair.open = InsidePlus(p, axis);
    pair.cellB = pair.open ? CellIndex(pair.pointB) : cell;
    pair.open = pair.open && !IsSolid(cell) && !IsSolid(pair.cellB);
    return pair;
}

LpPair PairMinus(uint cell, uint3 p, uint axis) {
    LpPair pair;
    pair.cellB = cell;
    pair.pointB = p;
    pair.open = InsideMinus(p, axis);
    pair.pointA = pair.open ? p - AxisStep(axis) : p;
    pair.cellA = CellIndex(pair.pointA);
    pair.open = pair.open && !IsSolid(cell) && !IsSolid(pair.cellA);
    return pair;
}

LpFace FaceOf(LpPair pair) {
    return MakeFace(IsUnknown(pair.cellA, pair.pointA), IsUnknown(pair.cellB, pair.pointB), Depth(pair.pointA),
                    Depth(pair.pointB), CenterHeight(pair.pointA), CenterHeight(pair.pointB));
}

// --- 数の形 ---
#if LP_INT64
LpVec ToVec(float value) {
    return (int64_t)(value * LP_VEC_SCALE);
}

float FromVec(LpVec value) {
    return (float)value * (1.0f / LP_VEC_SCALE);
}

uint CoefBits(float coef) {
    return (uint)(coef * 65536.0f + 0.5f);
}

int64_t CoefOf(uint bits) {
    return (int64_t)bits;
}

LpVec Dot(LpVec a, LpVec b) {
    return (a >> LP_DOT_SHIFT) * (b >> LP_DOT_SHIFT);
}

LpVec Scale(int scaleQ16, LpVec value) {
    return ((int64_t)scaleQ16 * value) >> 16;
}

LpVec MatrixRow(int64_t sum) {
    return sum >> 16;
}

LpVec Precondition(LpVec value, uint diagBits) {
    const int64_t inverse = (int64_t)(4294967296.0f / (float)diagBits);
    return (value * inverse) >> 16;
}

int AlphaOf() {
    return (int)scalars.Load(8);
}

int BetaOf() {
    return (int)scalars.Load(12);
}
#else
LpVec ToVec(float value) {
    return value;
}

float FromVec(LpVec value) {
    return value;
}

uint CoefBits(float coef) {
    return asuint(coef);
}

float CoefOf(uint bits) {
    return asfloat(bits);
}

LpVec Dot(LpVec a, LpVec b) {
    return a * b;
}

LpVec Scale(float scale, LpVec value) {
    return scale * value;
}

LpVec MatrixRow(float sum) {
    return sum;
}

LpVec Precondition(LpVec value, uint diagBits) {
    return value / asfloat(diagBits);
}

float AlphaOf() {
    return asfloat(scalars.Load(4));
}

float BetaOf() {
    return asfloat(scalars.Load(8));
}
#endif

// グループの中の和(決まった木の順)。thread 0 が partials に書く
void GroupSum(uint thread, uint group, LpVec value) {
    s_sum[thread] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LP_GROUP / 2; width > 0; width >>= 1) {
        if (thread < width)
            s_sum[thread] += s_sum[thread + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (thread == 0)
        partials[group] = s_sum[0];
}

// --- 初め: 速さ・解きの列を 0 に(量は CPU が amountNext に置く)---
[numthreads(LP_GROUP, 1, 1)] void LpClear(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    velocity.Store3(cell * 12, uint3(0, 0, 0));
    pressure[cell] = 0;
    residual[cell] = 0;
    directionOld[cell] = 0;
    directionNew[cell] = 0;
    preconditioned[cell] = 0;
    product[cell] = 0;
    outflowTotal[cell] = 0;
    coefficients[cell] = uint4(0, 0, 0, 0);
    if (cell == 0)
        stats[0] = 0;
}

    // --- オーバーフローを上へ・柱の水面(ティックの終わりと初め。1 スレッド = 1 柱を下から)---
    [numthreads(LP_COLUMN_GROUP, 1, 1)] void LpSettle(uint3 id : SV_DispatchThreadID) {
    const uint column = id.x;
    if (column >= nx * nz)
        return;

    const uint x = column % nx;
    const uint z = column / nx;
    uint carry = 0;
    uint sum = 0;
    for (uint y = 0; y < ny; ++y) {
        const uint cell = CellIndex(uint3(x, y, z));
        const uint raw = amountNext[cell];
        if ((raw & LP_SOLID) != 0) {
            amount[cell] = raw;
            sum += LP_FULL;
            continue;
        }

        const uint total = (raw & LP_AMOUNT_MASK) + carry;
        carry = total > LP_FULL ? total - LP_FULL : 0;
        const uint kept = total - carry;
        amount[cell] = kept;
        sum += kept;
    }

    if (carry != 0)
        InterlockedAdd(stats[0], carry);

    columnEta[column] = (float)sum * (cellEdge / (float)LP_FULL);
}

// --- 初めの P = 静水(g × 柱の水面)---
[numthreads(LP_GROUP, 1, 1)] void LpHydrostatic(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint3 p = CellCoord(cell);
    pressure[cell] = IsUnknown(cell, p) ? ToVec(LP_G * columnEta[ColumnOf(p)]) : 0;
}

    // --- 予測: 摩擦・圧の外の縦の面は重さで落ちる・閉じた面は 0 ---
    [numthreads(LP_GROUP, 1, 1)] void LpPredict(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint3 p = CellCoord(cell);
    const bool unknownSelf = IsUnknown(cell, p);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const LpPair pair = PairPlus(cell, p, axis);
        float speed = LoadVelocity(cell, axis) * damp;
        if (!pair.open)
            speed = 0;
        else if (axis == 1 && !unknownSelf && !IsUnknown(pair.cellB, pair.pointB))
            speed -= LP_G * LP_DT;

        speeds[axis] = speed;
    }

    velocity.Store3(cell * 12, asuint(float3(speeds[0], speeds[1], speeds[2])));
}

// --- 組み立て: 係数・対角・右辺(r に置く)。未知数でないセルの P は 0 ---
[numthreads(LP_GROUP, 1, 1)] void LpAssemble(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint3 p = CellCoord(cell);
    const bool unknownSelf = IsUnknown(cell, p);
    uint plusBits[3] = {0, 0, 0};
    uint diagBits = 0;
    float diag = 0;
    float rhs = 0;
    float divergence = 0;

    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const LpPair plus = PairPlus(cell, p, axis);
        if (plus.open) {
            const LpFace face = FaceOf(plus);
            plusBits[axis] = face.pressure ? CoefBits(face.coef) : 0;
            if (unknownSelf) {
                divergence += LoadVelocity(cell, axis);
                diag += face.coef;
                diagBits += plusBits[axis];
                rhs += face.ghost ? face.coef * face.surface : 0;
            }
        }

        const LpPair minus = PairMinus(cell, p, axis);
        if (minus.open && unknownSelf) {
            const LpFace face = FaceOf(minus);
            divergence -= LoadVelocity(minus.cellA, axis);
            diag += face.coef;
            diagBits += CoefBits(face.coef);
            rhs += face.ghost ? face.coef * face.surface : 0;
        }
    }
#if LP_INT64
    const uint diagStored = unknownSelf ? diagBits : 0;
#else
    const uint diagStored = unknownSelf ? asuint(diag) : 0;
#endif
    coefficients[cell] = uint4(plusBits[0], plusBits[1], plusBits[2], diagStored);
    residual[cell] = unknownSelf ? ToVec(rhs - divergence * cellEdge / LP_DT) : 0;
    if (!unknownSelf)
        pressure[cell] = 0;
}

    // --- 残差 r = b − A x・z = M⁻¹ r・d = 0・内積 r·z ---
    [numthreads(LP_GROUP, 1, 1)] void LpResidual(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                                 uint3 group : SV_GroupID) {
    const uint cell = id.x;
    LpVec partial = 0;
    if (cell < cellCount) {
        const uint4 coef = coefficients[cell];
        directionOld[cell] = 0;
        if (coef.w != 0) {
            const uint3 p = CellCoord(cell);
            LpVec row = 0;
#if LP_INT64
            int64_t sum = CoefOf(coef.w) * pressure[cell];
#else
            float sum = CoefOf(coef.w) * pressure[cell];
#endif
            [unroll] for (uint axis = 0; axis < 3; ++axis) {
                if (InsidePlus(p, axis)) {
                    const uint other = CellIndex(p + AxisStep(axis));
                    sum -= CoefOf(coef[axis]) * pressure[other];
                }

                if (InsideMinus(p, axis)) {
                    const uint other = CellIndex(p - AxisStep(axis));
                    sum -= CoefOf(coefficients[other][axis]) * pressure[other];
                }
            }

            row = MatrixRow(sum);
            const LpVec r = residual[cell] - row;
            const LpVec z = Precondition(r, coef.w);
            residual[cell] = r;
            preconditioned[cell] = z;
            partial = Dot(r, z);
        } else {
            residual[cell] = 0;
            preconditioned[cell] = 0;
        }
    }

    GroupSum(thread.x, group.x, partial);
}

// --- 向き d = z + β d_old と q = A d(隣の d はその場で z + β d_old から)・内積 d·q ---
[numthreads(LP_GROUP, 1, 1)] void LpDirection(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                              uint3 group : SV_GroupID) {
    const uint cell = id.x;
    LpVec partial = 0;
    if (cell < cellCount) {
        const uint4 coef = coefficients[cell];
        if (coef.w != 0) {
            const uint3 p = CellCoord(cell);
            const LpVec self = preconditioned[cell] + Scale(BetaOf(), directionOld[cell]);
#if LP_INT64
            int64_t sum = CoefOf(coef.w) * self;
#else
            float sum = CoefOf(coef.w) * self;
#endif
            [unroll] for (uint axis = 0; axis < 3; ++axis) {
                if (InsidePlus(p, axis)) {
                    const uint other = CellIndex(p + AxisStep(axis));
                    sum -= CoefOf(coef[axis]) * (preconditioned[other] + Scale(BetaOf(), directionOld[other]));
                }

                if (InsideMinus(p, axis)) {
                    const uint other = CellIndex(p - AxisStep(axis));
                    sum -= CoefOf(coefficients[other][axis]) *
                           (preconditioned[other] + Scale(BetaOf(), directionOld[other]));
                }
            }

            const LpVec q = MatrixRow(sum);
            directionNew[cell] = self;
            product[cell] = q;
            partial = Dot(self, q);
        } else {
            directionNew[cell] = 0;
            product[cell] = 0;
        }
    }

    GroupSum(thread.x, group.x, partial);
}

    // --- 更新 x += α d・r −= α q・z = M⁻¹ r・内積 r·z ---
    [numthreads(LP_GROUP, 1, 1)] void LpUpdate(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                               uint3 group : SV_GroupID) {
    const uint cell = id.x;
    LpVec partial = 0;
    if (cell < cellCount) {
        const uint diagBits = coefficients[cell].w;
        if (diagBits != 0) {
            pressure[cell] += Scale(AlphaOf(), directionNew[cell]);
            const LpVec r = residual[cell] - Scale(AlphaOf(), product[cell]);
            const LpVec z = Precondition(r, diagBits);
            residual[cell] = r;
            preconditioned[cell] = z;
            partial = Dot(r, z);
        }
    }

    GroupSum(thread.x, group.x, partial);
}

// --- グループの和を 1 グループで決まった順に足して、α・β を出す(reduceMode 0 = 初めの rz・1 = α・2 = β)---
[numthreads(LP_REDUCE_GROUP, 1, 1)] void LpReduce(uint3 thread : SV_GroupThreadID) {
    const uint index = thread.x;
    LpVec value = 0;
    for (uint item = index; item < partialCount; item += LP_REDUCE_GROUP)
        value += partials[item];

    s_sum[index] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LP_REDUCE_GROUP / 2; width > 0; width >>= 1) {
        if (index < width)
            s_sum[index] += s_sum[index + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (index != 0)
        return;

    const LpVec total = s_sum[0];
#if LP_INT64
    const int64_t previous = scalars.Load<int64_t>(0);
    if (reduceMode == 0) {
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, 0u);
    } else if (reduceMode == 1) {
        const float alpha = total > 0 ? (float)previous / (float)total : 0.0f;
        scalars.Store(8, (uint)(int)(alpha * 65536.0f));
    } else {
        const float beta = previous > 0 ? (float)total / (float)previous : 0.0f;
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, (uint)(int)(beta * 65536.0f));
    }
#else
    const float previous = asfloat(scalars.Load(0));
    if (reduceMode == 0) {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(0.0f));
    } else if (reduceMode == 1) {
        scalars.Store(4, asuint(total > 1e-30f ? previous / total : 0.0f));
    } else {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(previous > 1e-30f ? total / previous : 0.0f));
    }
#endif
}

// --- 面の速さ: 圧の面は P の差・圧の外の横の面は水面の傾き(濡れていれば)・圧の外の縦の面は空の上で止める ---
float PressureAt(uint cell, bool unknown, LpFace face) {
    return unknown ? FromVec(pressure[cell]) : face.surface;
}

[numthreads(LP_GROUP, 1, 1)] void LpVelocity(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint3 p = CellCoord(cell);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const LpPair pair = PairPlus(cell, p, axis);
        float speed = LoadVelocity(cell, axis);
        if (pair.open) {
            const bool unknownA = IsUnknown(pair.cellA, pair.pointA);
            const bool unknownB = IsUnknown(pair.cellB, pair.pointB);
            const LpFace face = FaceOf(pair);
            if (face.pressure) {
                const float difference = PressureAt(pair.cellB, unknownB, face) -
                                         PressureAt(pair.cellA, unknownA, face);
                speed -= LP_DT * difference * face.coef / cellEdge;
            } else if (axis != 1) {
                const bool wet = AmountOf(pair.cellA) != 0 || AmountOf(pair.cellB) != 0;
                const float slope = columnEta[ColumnOf(pair.pointB)] - columnEta[ColumnOf(pair.pointA)];
                speed = wet ? speed - LP_DT * LP_G * slope / cellEdge : 0;
            } else if (AmountOf(pair.cellB) == 0 && AmountOf(pair.cellA) < LP_FULL) {
                speed = 0;
            }
        } else {
            speed = 0;
        }

        speeds[axis] = speed;
    }

    velocity.Store3(cell * 12, asuint(float3(speeds[0], speeds[1], speeds[2])));
}

// --- 体積の移し(整数)。面の量は a・b・軸・速さだけから決まる(両側が同じ値)---
struct LpTransfer {
    uint amount;  // 縮める前
    bool upward;  // a → b
};

LpTransfer TransferOf(LpPair pair, uint axis) {
    LpTransfer transfer;
    const float speed = LoadVelocity(pair.cellA, axis);
    transfer.upward = speed > 0;
    const uint donor = transfer.upward ? pair.cellA : pair.cellB;
    const uint have = AmountOf(donor);
    // 量は最も近い整数へ(切り捨てだと流れが毎ティック 0.5 ずつ減り、波が遅れる = T-1453 の測りで周期 +0.3 %)
    const float magnitude = abs(speed) * (LP_DT / cellEdge) * (float)LP_FULL;
    if (axis == 1) {
        // 縦: 上へは満ちたセルからだけ・下へは入っている分まで
        const uint nearest = (uint)(magnitude + 0.5f);
        transfer.amount = transfer.upward ? (have >= LP_FULL ? nearest : 0) : min(nearest, have);
    } else {
        // 横: 濡れた高さ(満ち具合)
        transfer.amount = (uint)(magnitude * ((float)min(have, LP_FULL) / (float)LP_FULL) + 0.5f);
    }

    return transfer;
}

[numthreads(LP_GROUP, 1, 1)] void LpOutflow(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint3 p = CellCoord(cell);
    uint total = 0;

    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const LpPair plus = PairPlus(cell, p, axis);
        if (plus.open) {
            const LpTransfer transfer = TransferOf(plus, axis);
            total += transfer.upward ? transfer.amount : 0;
        }

        const LpPair minus = PairMinus(cell, p, axis);
        if (minus.open) {
            const LpTransfer transfer = TransferOf(minus, axis);
            total += transfer.upward ? 0 : transfer.amount;
        }
    }

    outflowTotal[cell] = total;
}

// 出る合計が中身を超える出し手は、面ごとに 量 × 中身 ÷ 出る合計(切り捨て。和は中身を超えない)
uint Scaled(LpTransfer transfer, LpPair pair) {
    const uint donor = transfer.upward ? pair.cellA : pair.cellB;
    const uint have = AmountOf(donor);
    const uint outgoing = outflowTotal[donor];
    return outgoing > have ? (uint)(((uint64_t)transfer.amount * have) / outgoing) : transfer.amount;
}

[numthreads(LP_GROUP, 1, 1)] void LpApply(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const uint raw = amount[cell];
    if ((raw & LP_SOLID) != 0) {
        amountNext[cell] = raw;
        return;
    }

    const uint3 p = CellCoord(cell);
    uint next = raw;

    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        const LpPair plus = PairPlus(cell, p, axis);
        if (plus.open) {
            const LpTransfer transfer = TransferOf(plus, axis);
            const uint moved = Scaled(transfer, plus);
            next = transfer.upward ? next - moved : next + moved;
        }

        const LpPair minus = PairMinus(cell, p, axis);
        if (minus.open) {
            const LpTransfer transfer = TransferOf(minus, axis);
            const uint moved = Scaled(transfer, minus);
            next = transfer.upward ? next + moved : next - moved;
        }
    }

    amountNext[cell] = next;
}
