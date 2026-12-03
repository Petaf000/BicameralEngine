// liquid_levels.hlsl — 輪の境目(レベルをまたぐ面・ADR-0551)をまたぐ、液体のセルだけの陰解法の圧力(C3)の捨てる試作(T-1454)。
// セル・面・柱を一覧(CPU が作る)で持つ一般の形で、一様な格子と境目のある格子を同じシェーダーで回し、境目の跳ね返り(W-2)を GPU で測る。
// 式は liquid_pressure.hlsl(T-1453)と同じ(ピエゾ水頭・水面は ghost fluid・共役勾配の回数は固定・前処理は Jacobi か縦 8 セル)を、
// 面の面積 A と中心の間の距離 d で一般にしたもの: Σ_f A/(d θ) (P_i − P_j) = Σ_水面 A/(d θ) P_水面 − Σ_f(外向き)A u / dt。
// 量は各セルの体積の割合(1.0 = 60000・design-cells §1)。レベルをまたぐ面の量は細かいセルの単位で 8 の倍数に丸め(最も近い)、
// 粗い側は ÷ 8(ADR-0551 の 4)= 量は厳密。解きは 32bit の浮動小数点だけ(D-728 の (c))。
// 呼ぶ順は tests/gpu_liquid_levels_bench.cpp。shaders/bench/ は float_check の外(計測だけ)。
// LL_FINE_COARSE = 1(T-1478 の切り分け): 粗いセルの量を細かい単位で持つ(満ち = 8 × 60000 = design-cells §6.2 の端数のフィールドと同じ量の精度)。
// レベルをまたぐ面は細かい単位の最も近い整数(8 の倍数に丸めない)・粗いセルどうしの面は 8 の倍数(粗い単位の整数と同じ)。

#define LL_GROUP 256
#define LL_COLUMN_GROUP 64
#define LL_REDUCE_GROUP 1024
#define LL_FULL 60000u
#define LL_NONE 0xFFFFFFFFu
#ifndef LL_FINE_COARSE
#define LL_FINE_COARSE 0
#endif

static const float LL_G = 9.80665f;
static const float LL_DT = 1.0f / 60.0f;
static const float LL_THETA_MIN = 0.001f;

cbuffer LlConstants : register(b0) {
    uint cellCount;
    uint faceCount;
    uint columnCount;
    uint partialCount;
    float damp;
    uint segment;  // 縦の前処理の区切り(0 = Jacobi・8 = 柱の縦 8 セルごとの 3 重対角)
    uint pad;
    uint reduceMode;
};

struct LlCell {
    uint column;
    uint coarse;  // 1 = 粗い(レベルをまたぐ面の量は 8 倍の単位)
    float edge;
    float center;
    uint faceFirst;
    uint faceCount;
    uint upFace;  // 上のセルとの面(無ければ LL_NONE)
    uint pad;
};

struct LlFace {
    uint cellA;  // − 側
    uint cellB;  // + 側
    uint axis;   // 0 = x・1 = y(上)・2 = z
    uint ratio;  // 1 = 同じレベル・8 = レベルをまたぐ
    float area;
    float distance;
    float offsetA;  // 横の面: 面の下端の、A のセルの下端からの高さ
    float offsetB;
    float height;  // 横の面の縦の長さ
    uint pad0;
    uint pad1;
    uint pad2;
};

struct LlColumn {
    uint first;
    uint count;
    float edge;
    uint pad;
};

RWStructuredBuffer<LlCell> cells : register(u0);
RWStructuredBuffer<LlFace> faces : register(u1);
RWStructuredBuffer<LlColumn> columns : register(u2);
RWStructuredBuffer<uint> columnCells : register(u3);  // 柱ごとに下から
RWStructuredBuffer<uint> cellFaces : register(u4);    // セルごとの面の一覧
RWStructuredBuffer<uint> amount : register(u5);
RWStructuredBuffer<uint> amountNext : register(u6);
RWStructuredBuffer<float> velocity : register(u7);  // 面ごと(A → B が正)
RWStructuredBuffer<float> columnEta : register(u8);
RWStructuredBuffer<float4> faceState : register(u9);  // 係数 A/(d θ)(圧の面でなければ 0)・水面の P・ghost・未使用
RWStructuredBuffer<float> diagonal : register(u10);
RWStructuredBuffer<float> pressure : register(u11);
RWStructuredBuffer<float> residual : register(u12);
RWStructuredBuffer<float> directionOld : register(u13);
RWStructuredBuffer<float> directionNew : register(u14);
RWStructuredBuffer<float> preconditioned : register(u15);
RWStructuredBuffer<float> product : register(u16);
RWStructuredBuffer<float> partials : register(u17);
RWByteAddressBuffer scalars : register(u18);
RWStructuredBuffer<uint> outflowTotal : register(u19);
RWStructuredBuffer<uint> stats : register(u20);  // [0] 柱の上からオーバーフローて失った量(細かい単位)

groupshared float s_sum[LL_REDUCE_GROUP];

// --- セルと面 ---
// セルの量の単位の数(LL_FINE_COARSE の粗いセルは細かい単位で持つ = 8 倍)
uint UnitScale(uint cell) {
    return LL_FINE_COARSE != 0 && cells[cell].coarse != 0 ? 8u : 1u;
}

uint FullOf(uint cell) {
    return LL_FULL * UnitScale(cell);
}

float Depth(uint cell) {
    return columnEta[cells[cell].column] - cells[cell].center;
}

bool IsUnknown(uint cell) {
    return amount[cell] != 0 && Depth(cell) > 0;
}

uint OtherCell(LlFace face, uint cell) {
    return face.cellA == cell ? face.cellB : face.cellA;
}

struct LlPressureFace {
    bool pressure;
    bool ghost;
    float inverseTheta;
    float surface;
};

// 面の圧の形(liquid_pressure.hlsl の MakeFace と同じ。a・b の順で呼ぶ = どちらから見ても同じ値)
LlPressureFace MakeFace(LlFace face) {
    const bool unknownA = IsUnknown(face.cellA);
    const bool unknownB = IsUnknown(face.cellB);
    LlPressureFace result;
    result.pressure = unknownA || unknownB;
    result.ghost = unknownA != unknownB;
    result.inverseTheta = 1.0f;
    result.surface = 0;
    if (!result.ghost)
        return result;

    const float depthA = Depth(face.cellA);
    const float depthB = Depth(face.cellB);
    const float heightA = cells[face.cellA].center;
    const float heightB = cells[face.cellB].center;
    const float liquidDepth = unknownA ? depthA : depthB;
    const float otherDepth = unknownA ? depthB : depthA;
    const float liquidHeight = unknownA ? heightA : heightB;
    const float otherHeight = unknownA ? heightB : heightA;
    const float theta = liquidDepth / max(liquidDepth - otherDepth, 1e-12f);
    result.inverseTheta = 1.0f / clamp(theta, LL_THETA_MIN, 1.0f);
    result.surface = LL_G * (liquidHeight + saturate(theta) * (otherHeight - liquidHeight));
    return result;
}

void GroupSum(uint thread, uint group, float value) {
    s_sum[thread] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LL_GROUP / 2; width > 0; width >>= 1) {
        if (thread < width)
            s_sum[thread] += s_sum[thread + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (thread == 0)
        partials[group] = s_sum[0];
}

float AlphaOf() {
    return asfloat(scalars.Load(4));
}

float BetaOf() {
    return asfloat(scalars.Load(8));
}

// --- 初め ---
[numthreads(LL_GROUP, 1, 1)] void LlClear(uint3 id : SV_DispatchThreadID) {
    const uint index = id.x;
    if (index < faceCount) {
        velocity[index] = 0;
        faceState[index] = float4(0, 0, 0, 0);
    }

    if (index < cellCount) {
        pressure[index] = 0;
        residual[index] = 0;
        directionOld[index] = 0;
        directionNew[index] = 0;
        preconditioned[index] = 0;
        product[index] = 0;
        diagonal[index] = 0;
        outflowTotal[index] = 0;
    }

    if (index == 0)
        stats[0] = 0;
}

    // --- オーバーフローを上へ・柱の水面(1 スレッド = 1 柱を下から)---
    [numthreads(LL_COLUMN_GROUP, 1, 1)] void LlSettle(uint3 id : SV_DispatchThreadID) {
    const uint column = id.x;
    if (column >= columnCount)
        return;

    const LlColumn info = columns[column];
    uint carry = 0;
    uint sum = 0;
    for (uint index = 0; index < info.count; ++index) {
        const uint cell = columnCells[info.first + index];
        const uint total = amountNext[cell] + carry;
        const uint full = FullOf(cell);
        carry = total > full ? total - full : 0;
        amount[cell] = total - carry;
        sum += total - carry;
    }

    const uint bottom = columnCells[info.first];
    if (carry != 0)
        InterlockedAdd(stats[0], carry * (cells[bottom].coarse != 0 && LL_FINE_COARSE == 0 ? 8u : 1u));

    columnEta[column] = (float)sum * (info.edge / (float)FullOf(bottom));
}

[numthreads(LL_GROUP, 1, 1)] void LlHydrostatic(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell < cellCount)
        pressure[cell] = IsUnknown(cell) ? LL_G * columnEta[cells[cell].column] : 0.0f;
}

    // --- 予測(面ごと): 摩擦・圧の外の縦の面は重さで落ちる ---
    [numthreads(LL_GROUP, 1, 1)] void LlPredict(uint3 id : SV_DispatchThreadID) {
    const uint index = id.x;
    if (index >= faceCount)
        return;

    const LlFace face = faces[index];
    float speed = velocity[index] * damp;
    if (face.axis == 1 && !IsUnknown(face.cellA) && !IsUnknown(face.cellB))
        speed -= LL_G * LL_DT;

    velocity[index] = speed;
}

// --- 組み立て(面ごと): 係数 A/(d θ) と水面の P ---
[numthreads(LL_GROUP, 1, 1)] void LlFaceAssemble(uint3 id : SV_DispatchThreadID) {
    const uint index = id.x;
    if (index >= faceCount)
        return;

    const LlFace face = faces[index];
    const LlPressureFace shape = MakeFace(face);
    const float coef = shape.pressure ? face.area / face.distance * shape.inverseTheta : 0.0f;
    faceState[index] = float4(coef, shape.surface, shape.ghost ? 1.0f : 0.0f, 0);
}

    // --- 組み立て(セルごと): 対角・右辺 ---
    [numthreads(LL_GROUP, 1, 1)] void LlCellAssemble(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    if (!IsUnknown(cell)) {
        diagonal[cell] = 0;
        residual[cell] = 0;
        pressure[cell] = 0;
        return;
    }

    const LlCell info = cells[cell];
    float diag = 0;
    float rhs = 0;
    float outward = 0;
    for (uint slot = 0; slot < info.faceCount; ++slot) {
        const uint index = cellFaces[info.faceFirst + slot];
        const LlFace face = faces[index];
        const float4 state = faceState[index];
        diag += state.x;
        rhs += state.z != 0 ? state.x * state.y : 0.0f;
        outward += (face.cellA == cell ? 1.0f : -1.0f) * face.area * velocity[index];
    }

    diagonal[cell] = diag;
    residual[cell] = rhs - outward / LL_DT;
}

// A x の行(自分の対角 − 隣の係数 × 隣の値。隣が未知数でなければ値は 0)
float RowOf(uint cell, float self, bool fromDirection) {
    const LlCell info = cells[cell];
    float sum = diagonal[cell] * self;
    for (uint slot = 0; slot < info.faceCount; ++slot) {
        const uint index = cellFaces[info.faceFirst + slot];
        const uint other = OtherCell(faces[index], cell);
        const float value = fromDirection ? preconditioned[other] + BetaOf() * directionOld[other] : pressure[other];
        sum -= faceState[index].x * (diagonal[other] != 0 ? value : 0.0f);
    }

    return sum;
}

[numthreads(LL_GROUP, 1, 1)] void LlResidual(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                             uint3 group : SV_GroupID) {
    const uint cell = id.x;
    float partial = 0;
    if (cell < cellCount) {
        directionOld[cell] = 0;
        if (diagonal[cell] != 0) {
            const float r = residual[cell] - RowOf(cell, pressure[cell], false);
            const float z = r / diagonal[cell];
            residual[cell] = r;
            preconditioned[cell] = z;
            partial = r * z;
        } else {
            preconditioned[cell] = 0;
        }
    }

    GroupSum(thread.x, group.x, partial);
}

    [numthreads(LL_GROUP, 1, 1)] void LlDirection(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                                  uint3 group : SV_GroupID) {
    const uint cell = id.x;
    float partial = 0;
    if (cell < cellCount) {
        if (diagonal[cell] != 0) {
            const float self = preconditioned[cell] + BetaOf() * directionOld[cell];
            const float q = RowOf(cell, self, true);
            directionNew[cell] = self;
            product[cell] = q;
            partial = self * q;
        } else {
            directionNew[cell] = 0;
            product[cell] = 0;
        }
    }

    GroupSum(thread.x, group.x, partial);
}

[numthreads(LL_GROUP, 1, 1)] void LlUpdate(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                           uint3 group : SV_GroupID) {
    const uint cell = id.x;
    float partial = 0;
    if (cell < cellCount && diagonal[cell] != 0) {
        pressure[cell] += AlphaOf() * directionNew[cell];
        const float r = residual[cell] - AlphaOf() * product[cell];
        const float z = r / diagonal[cell];
        residual[cell] = r;
        preconditioned[cell] = z;
        partial = r * z;
    }

    GroupSum(thread.x, group.x, partial);
}

// --- 柱の縦 segment セルごとの 3 重対角の前処理(1 スレッド = 1 柱。c' は outflowTotal を借りる)---
groupshared float s_columnSum[LL_COLUMN_GROUP];

[numthreads(LL_COLUMN_GROUP, 1, 1)] void LlColumnPre(uint3 id : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID,
                                                     uint3 group : SV_GroupID) {
    const uint column = id.x;
    float partial = 0;
    if (column < columnCount) {
        const LlColumn info = columns[column];
        float coupling = 0;
        float upperBelow = 0;
        float valueBelow = 0;
        for (uint index = 0; index < info.count; ++index) {
            const uint cell = columnCells[info.first + index];
            if (index % segment == 0)
                coupling = 0;
            if (diagonal[cell] == 0) {
                coupling = 0;
                continue;
            }

            const bool goesOn = index + 1 < info.count && (index + 1) % segment != 0 &&
                                diagonal[columnCells[info.first + index + 1]] != 0;
            const uint up = cells[cell].upFace;
            const float upper = goesOn && up != LL_NONE ? -faceState[up].x : 0.0f;
            const float denominator = diagonal[cell] - coupling * upperBelow;
            upperBelow = upper / denominator;
            valueBelow = (residual[cell] - coupling * valueBelow) / denominator;
            outflowTotal[cell] = asuint(upperBelow);
            preconditioned[cell] = valueBelow;
            coupling = upper;
        }

        float zAbove = 0;
        for (uint down = info.count; down > 0; --down) {
            const uint cell = columnCells[info.first + down - 1];
            if (down % segment == 0)
                zAbove = 0;
            if (diagonal[cell] == 0) {
                zAbove = 0;
                continue;
            }

            zAbove = preconditioned[cell] - asfloat(outflowTotal[cell]) * zAbove;
            preconditioned[cell] = zAbove;
            partial += residual[cell] * zAbove;
        }
    }

    s_columnSum[thread.x] = partial;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LL_COLUMN_GROUP / 2; width > 0; width >>= 1) {
        if (thread.x < width)
            s_columnSum[thread.x] += s_columnSum[thread.x + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (thread.x == 0)
        partials[group.x] = s_columnSum[0];
}

    // --- グループの和(reduceMode 0 = 初めの rz・1 = α・2 = β)---
    [numthreads(LL_REDUCE_GROUP, 1, 1)] void LlReduce(uint3 thread : SV_GroupThreadID) {
    const uint index = thread.x;
    float value = 0;
    for (uint item = index; item < partialCount; item += LL_REDUCE_GROUP)
        value += partials[item];

    s_sum[index] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LL_REDUCE_GROUP / 2; width > 0; width >>= 1) {
        if (index < width)
            s_sum[index] += s_sum[index + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (index != 0)
        return;

    const float total = s_sum[0];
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
}

// --- 面の速さ(面ごと)---
[numthreads(LL_GROUP, 1, 1)] void LlVelocity(uint3 id : SV_DispatchThreadID) {
    const uint index = id.x;
    if (index >= faceCount)
        return;

    const LlFace face = faces[index];
    const float4 state = faceState[index];
    float speed = velocity[index];
    if (state.x != 0) {
        const float pressureA = diagonal[face.cellA] != 0 ? pressure[face.cellA] : state.y;
        const float pressureB = diagonal[face.cellB] != 0 ? pressure[face.cellB] : state.y;
        speed -= LL_DT * (pressureB - pressureA) * state.x / face.area;
    } else if (face.axis != 1) {
        const bool wet = amount[face.cellA] != 0 || amount[face.cellB] != 0;
        const float slope = columnEta[cells[face.cellB].column] - columnEta[cells[face.cellA].column];
        speed = wet ? speed - LL_DT * LL_G * slope / face.distance : 0.0f;
    } else if (amount[face.cellB] == 0 && amount[face.cellA] < FullOf(face.cellA)) {
        speed = 0;
    }

    velocity[index] = speed;
}

// --- 体積の移し(整数)。面の量は面の情報と両側の量だけから決まる(両側が同じ値)---
struct LlTransfer {
    bool upward;  // A → B
    uint donor;
    uint receiver;
    uint donorUnits;  // 出し手の単位の量(縮める前)
    uint donorScale;  // 出し手の 1 単位 = 細かい単位いくつ(1 か 8)
    uint receiverScale;
};

LlTransfer TransferOf(uint index) {
    const LlFace face = faces[index];
    const float speed = velocity[index];
    LlTransfer transfer;
    transfer.upward = speed > 0;
    transfer.donor = transfer.upward ? face.cellA : face.cellB;
    transfer.receiver = transfer.upward ? face.cellB : face.cellA;
    const bool scaled = LL_FINE_COARSE == 0 && face.ratio != 1;
    transfer.donorScale = scaled && cells[transfer.donor].coarse != 0 ? 8u : 1u;
    transfer.receiverScale = scaled && cells[transfer.receiver].coarse != 0 ? 8u : 1u;
    const uint full = FullOf(transfer.donor);
    // 同じレベルの粗いセルどうしの面は、細かい単位で持つ時は 8 倍(粗い単位の整数の量 × 8)
    const uint faceUnits = face.ratio == 1 ? UnitScale(face.cellA) : 1u;
    const uint have = amount[transfer.donor];
    const float smallEdge = min(cells[face.cellA].edge, cells[face.cellB].edge);
    const float units = abs(speed) * LL_DT * face.area / (smallEdge * smallEdge * smallEdge) * (float)LL_FULL;
    if (face.axis == 1) {
        // 縦(同じレベルだけ): 上へは満ちたセルからだけ・下へは入っている分まで
        const uint nearest = (uint)(units + 0.5f) * faceUnits;
        transfer.donorUnits = transfer.upward ? (have >= full ? nearest : 0) : min(nearest, have);
        return transfer;
    }

    // 横: 出し手の水の高さのうち、面の縦の範囲が濡れている割合
    const float donorEdge = cells[transfer.donor].edge;
    const float offset = transfer.upward ? face.offsetA : face.offsetB;
    const float wet = saturate(((float)min(have, full) / (float)full * donorEdge - offset) / face.height);
    const float smallUnits = units * wet;
    // 細かい単位で最も近い整数(レベルをまたぐ面は 8 の倍数)→ 出し手の単位へ
    const uint step = LL_FINE_COARSE != 0 ? 1u : face.ratio;
    const uint rounded = (uint)(smallUnits / (float)step + 0.5f) * step * faceUnits;
    transfer.donorUnits = rounded / transfer.donorScale;
    return transfer;
}

[numthreads(LL_GROUP, 1, 1)] void LlOutflow(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const LlCell info = cells[cell];
    uint total = 0;
    for (uint slot = 0; slot < info.faceCount; ++slot) {
        const LlTransfer transfer = TransferOf(cellFaces[info.faceFirst + slot]);
        total += transfer.donor == cell ? transfer.donorUnits : 0;
    }

    outflowTotal[cell] = total;
}

// 出る合計が中身を超える出し手は 量 × 中身 ÷ 出る合計(切り捨て。細かい出し手がレベルをまたぐ面では 8 の倍数へ切り捨て)
uint MovedOf(LlTransfer transfer, uint ratio) {
    const uint have = amount[transfer.donor];
    const uint outgoing = outflowTotal[transfer.donor];
    uint moved = outgoing > have ? (uint)(((uint64_t)transfer.donorUnits * have) / outgoing) : transfer.donorUnits;
    if (LL_FINE_COARSE == 0 && ratio != 1 && transfer.donorScale == 1)
        moved -= moved % 8u;

    return moved;
}

[numthreads(LL_GROUP, 1, 1)] void LlApply(uint3 id : SV_DispatchThreadID) {
    const uint cell = id.x;
    if (cell >= cellCount)
        return;

    const LlCell info = cells[cell];
    uint next = amount[cell];
    for (uint slot = 0; slot < info.faceCount; ++slot) {
        const uint index = cellFaces[info.faceFirst + slot];
        const LlTransfer transfer = TransferOf(index);
        const uint moved = MovedOf(transfer, faces[index].ratio);
        if (transfer.donor == cell)
            next -= moved;
        else
            next += moved * transfer.donorScale / transfer.receiverScale;
    }

    amountNext[cell] = next;
}
