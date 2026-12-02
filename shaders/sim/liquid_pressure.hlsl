// liquid_pressure.hlsl — 液体の陰解法の圧力(C3)の入口(T-1476・T-1454 §1。式は liquid_pressure.hlsli)。
// 1 グループ = 1 ページ = 512 スレッド(LqSettle だけ 1 スレッド = 1 柱)。ウェイクしている液体のページの一覧(awakeList)で回す。
// 1 ティック: Predict(②)→ Assemble → Residual(+ ページの縦 8 の前処理)→ Reduce →(Direction → Reduce → Update → Reduce)× 回数
//             → Velocity(L4: 面 E の f16・面 C の P の暖めた始まり・面 D の写し)→ Outflow(③)→ Apply(④)→ Settle(A・B・柱の η)。
// 初め: Capture → Settle(柱の η)→ 読みと書きを入れ替える。float_check の例外のファイル(ADR-0567・liquid_pressure.hlsli の頭)。
#include "sim/liquid_pressure.hlsli"

// --- 初め: 移す前の量に今の量を置く・スクラッチを 0 に・部分和を 0 に ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqCapture(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    amountNext[self.cell] = LiquidOf(self.cell);
    velocity.Store3(self.cell * 12u, asuint(float3(StateVelocity(self.cell, 0), StateVelocity(self.cell, 1),
                                                   StateVelocity(self.cell, 2))));
    pressure[self.cell] = 0;
    directionOld[self.cell] = 0;
    directionNew[self.cell] = 0;
    if (thread.x == 0u)
        partials[self.slot] = 0;
    if (group.x == 0u && thread.x < 2u)
        stats[thread.x] = 0;
}

    // --- ② 予測: 摩擦・圧の外の縦の面は重さで落ちる・閉じた面は 0 ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqPredict(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const bool unknownSelf = IsUnknown(self.cell, self.p);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair pair = PairPlus(self.cell, self.p, axis);
        float speed = StateVelocity(self.cell, axis) * damp;
        if (!pair.open)
            speed = 0;
        else if (axis == 1u && !unknownSelf && !IsUnknown(pair.cellB, pair.pointB))
            speed -= LQ_G * LQ_DT;

        speeds[axis] = speed;
    }

    velocity.Store3(self.cell * 12u, asuint(float3(speeds[0], speeds[1], speeds[2])));
}

// --- L1a 組み立て: 係数・対角・右辺(r に)・暖めた始まりの P = g η + 面 C のずれ ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqAssemble(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const bool unknownSelf = IsUnknown(self.cell, self.p);
    uint plusBits[3] = {0, 0, 0};
    uint diagSum = 0;
    float diag = 0;
    float rhs = 0;
    float divergence = 0;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, axis);
        if (plus.open) {
            const LqFace face = FaceOf(plus);
            plusBits[axis] = face.pressure ? CoefBits(face.coef) : 0u;
            if (unknownSelf) {
                divergence += LoadVelocity(self.cell, axis);
                diag += face.coef;
                diagSum += plusBits[axis];
                rhs += face.ghost ? face.coef * face.surface : 0;
            }
        }

        const LqPair minus = PairMinus(self.cell, self.p, axis);
        if (minus.open && unknownSelf) {
            const LqFace face = FaceOf(minus);
            divergence -= LoadVelocity(minus.cellA, axis);
            diag += face.coef;
            diagSum += CoefBits(face.coef);
            rhs += face.ghost ? face.coef * face.surface : 0;
        }
    }

    coefficients[self.cell] = uint4(plusBits[0], plusBits[1], plusBits[2], unknownSelf ? DiagBits(diag, diagSum) : 0u);
    residual[self.cell] = unknownSelf ? ToVec(rhs - divergence * cellEdge / LQ_DT) : 0;
    const float warm = LQ_G * columnEta[ColumnOf(self.p)] + WarmOf(self.cell);
    pressure[self.cell] = unknownSelf ? ToVec(warm) : 0;
}

// A の行(隣は 1 セルの縁。− 側の係数は隣のセルが持つ)
LqSum RowOf(uint cell, int3 p, uint4 coef, LqVec self, bool useDirection) {
    LqSum sum = CoefOf(coef.w) * self;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const uint plus = CellAt(p + AxisStep(axis));
        if (plus != LQ_NONE && coef[axis] != 0u) {
            const LqVec other = useDirection ? preconditioned[plus] + Scale(BetaOf(), directionOld[plus])
                                             : pressure[plus];
            sum -= CoefOf(coef[axis]) * other;
        }

        const uint minus = CellAt(p - AxisStep(axis));
        if (minus != LQ_NONE) {
            const uint bits = coefficients[minus][axis];
            if (bits != 0u) {
                const LqVec other = useDirection ? preconditioned[minus] + Scale(BetaOf(), directionOld[minus])
                                                 : pressure[minus];
                sum -= CoefOf(bits) * other;
            }
        }
    }

    return sum;
}

// --- L1b 残差 r = b − A x・z = M⁻¹ r(ページの縦 8)・r·z ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqResidual(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec r = 0;
    if (coef.w != 0u)
        r = residual[self.cell] - MatrixRow(RowOf(self.cell, self.p, coef, pressure[self.cell], false));

    directionOld[self.cell] = 0;
    const float zValue = PagePrecondition(thread.x, FromVec(r), coef);  // グループの全スレッドで呼ぶ(バリア)
    const LqVec z = coef.w != 0u ? ToVec(zValue) : 0;

    residual[self.cell] = r;
    preconditioned[self.cell] = z;
    PageSum(thread.x, self.slot, coef.w != 0u ? Dot(r, z) : 0);
}

    // --- L2 向き d = z + β d_old・q = A d・d·q ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqDirection(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec partial = 0;
    if (coef.w != 0u) {
        const LqVec d = preconditioned[self.cell] + Scale(BetaOf(), directionOld[self.cell]);
        const LqVec q = MatrixRow(RowOf(self.cell, self.p, coef, d, true));
        directionNew[self.cell] = d;
        product[self.cell] = q;
        partial = Dot(d, q);
    } else {
        directionNew[self.cell] = 0;
        product[self.cell] = 0;
    }

    PageSum(thread.x, self.slot, partial);
}

// --- L3 更新 x += α d・r −= α q・z = M⁻¹ r(ページの縦 8)・r·z ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqUpdate(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec r = 0;
    if (coef.w != 0u) {
        pressure[self.cell] += Scale(AlphaOf(), directionNew[self.cell]);
        r = residual[self.cell] - Scale(AlphaOf(), product[self.cell]);
        residual[self.cell] = r;
    }

    const float zValue = PagePrecondition(thread.x, FromVec(r), coef);
    const LqVec z = coef.w != 0u ? ToVec(zValue) : 0;
    preconditioned[self.cell] = z;
    PageSum(thread.x, self.slot, coef.w != 0u ? Dot(r, z) : 0);
}

    // --- R 集め: 部分和をページの番号の順に 1 グループで(reduceMode 0 = 初めの rz・1 = α・2 = β・3 = 最後の rz を記録)---
    [numthreads(LQ_REDUCE_GROUP, 1, 1)] void LqReduce(uint3 thread : SV_GroupThreadID) {
    const uint index = thread.x;
    LqVec value = 0;
    for (uint item = index; item < poolPages; item += LQ_REDUCE_GROUP)
        value += partials[item];

    s_sum[index] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LQ_REDUCE_GROUP / 2u; width > 0u; width >>= 1u) {
        if (index < width)
            s_sum[index] += s_sum[index + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (index != 0u)
        return;

    const LqVec total = s_sum[0];
    if (reduceMode == 0u)
        scalars.Store(16, asuint((float)total));
    if (reduceMode == 3u) {
        scalars.Store(20, asuint((float)total));
        return;
    }
#if LIQUID_SOLVE_INT64
    const int64_t previous = scalars.Load<int64_t>(0);
    if (reduceMode == 0u) {
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, 0u);
    } else if (reduceMode == 1u) {
        const float alpha = total > 0 ? (float)previous / (float)total : 0.0f;
        scalars.Store(8, (uint)(int)(alpha * 65536.0f));
    } else {
        const float beta = previous > 0 ? (float)total / (float)previous : 0.0f;
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, (uint)(int)(beta * 65536.0f));
    }
#else
    const float previous = asfloat(scalars.Load(0));
    if (reduceMode == 0u) {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(0.0f));
    } else if (reduceMode == 1u) {
        scalars.Store(4, asuint(total > 1e-30f ? previous / total : 0.0f));
    } else {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(previous > 1e-30f ? total / previous : 0.0f));
    }
#endif
}

// --- L4 面の速さ: 圧の面は P の差・圧の外の横の面は水面の傾き(濡れていれば)・圧の外の縦の面は上が濡れていず下が満ちていなければ 0 ---
float PressureAt(uint cell, bool unknown, LqFace face) {
    return unknown ? FromVec(pressure[cell]) : face.surface;
}

uint2 PackFaces(float3 v, uint marks) {
    return uint2(ToHalfNearest(v.x) | (ToHalfNearest(v.y) << 16u), ToHalfNearest(v.z) | (marks << 16u));
}

[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqVelocity(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair pair = PairPlus(self.cell, self.p, axis);
        float speed = LoadVelocity(self.cell, axis);
        if (pair.open) {
            const bool unknownA = IsUnknown(pair.cellA, pair.pointA);
            const bool unknownB = IsUnknown(pair.cellB, pair.pointB);
            const LqFace face = FaceOf(pair);
            if (face.pressure) {
                const float difference = PressureAt(pair.cellB, unknownB, face) -
                                         PressureAt(pair.cellA, unknownA, face);
                speed -= LQ_DT * difference * face.coef / cellEdge;
            } else if (axis != 1u) {
                const bool wet = IsWet(LiquidOf(pair.cellA)) || IsWet(LiquidOf(pair.cellB));
                const float slope = columnEta[ColumnOf(pair.pointB)] - columnEta[ColumnOf(pair.pointA)];
                speed = wet ? speed - LQ_DT * LQ_G * slope / cellEdge : 0;
            } else if (!IsWet(LiquidOf(pair.cellB)) && LiquidOf(pair.cellA) < LQ_FULL) {
                speed = 0;
            }
        } else {
            speed = 0;
        }

        speeds[axis] = speed;
    }

    // 状態は f16(面 E)。移しはスクラッチを読むので、f16 の時は丸めた値をスクラッチにも置く(面の両側が同じ値)
    const uint2 e = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_E, 8u));
    const uint2 packed = PackFaces(float3(speeds[0], speeds[1], speeds[2]), e.y >> 16u);
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_E, 8u), packed);
    const bool keepF32 = (flags & LQ_FLAG_VELOCITY_F32) != 0u;
    const float3 kept = keepF32 ? float3(speeds[0], speeds[1], speeds[2])
                                : float3(f16tof32(HalfBitsAt(packed, 0)), f16tof32(HalfBitsAt(packed, 1)),
                                         f16tof32(HalfBitsAt(packed, 2)));
    velocity.Store3(self.cell * 12u, asuint(kept));

    // 面 C: 液体の P の暖めた始まり(静水からのずれ)を f16 で。ほかの欄と面 D はそのまま写す
    const uint2 c = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_C, 8u));
    const bool unknownSelf = IsUnknown(self.cell, self.p);
    const float warm = unknownSelf ? FromVec(pressure[self.cell]) - LQ_G * columnEta[ColumnOf(self.p)] : 0.0f;
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_C, 8u),
                      uint2((c.x & 0xFFFFu) | (ToHalfNearest(warm) << 16u), c.y));
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_D, 8u),
                      pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_D, 8u)));
}

    // --- ③ 出る合計 ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqOutflow(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    uint total = 0;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, axis);
        if (plus.open) {
            const LqTransfer transfer = TransferOf(plus, axis);
            total += transfer.upward ? transfer.amount : 0u;
        }

        const LqPair minus = PairMinus(self.cell, self.p, axis);
        if (minus.open) {
            const LqTransfer transfer = TransferOf(minus, axis);
            total += transfer.upward ? 0u : transfer.amount;
        }
    }

    outflowTotal[self.cell] = total;
}

// --- ④ 当てる(移す前の量 u32 へ)---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqApply(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const LqCell data = LoadCell(self.cell);
    if (data.solid) {
        amountNext[self.cell] = 0;
        return;
    }

    uint next = data.liquid;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, axis);
        if (plus.open) {
            const LqTransfer transfer = TransferOf(plus, axis);
            const uint moved = Scaled(transfer, plus);
            next = transfer.upward ? next - moved : next + moved;
        }

        const LqPair minus = PairMinus(self.cell, self.p, axis);
        if (minus.open) {
            const LqTransfer transfer = TransferOf(minus, axis);
            const uint moved = Scaled(transfer, minus);
            next = transfer.upward ? next + moved : next - moved;
        }
    }

    amountNext[self.cell] = next;
}

    // --- オーバーフローを上へ・面 A・B を書く・柱の水面(1 スレッド = 1 柱を下から。ページが無い所で柱は切れる)---
    [numthreads(LQ_COLUMN_GROUP, 1, 1)] void LqSettle(uint3 id : SV_DispatchThreadID) {
    const uint3 world = WorldCells();
    const uint column = id.x;
    if (column >= world.x * world.z)
        return;

    const uint x = column % world.x;
    const uint z = column / world.x;
    uint carry = 0;
    uint sum = 0;
    for (uint pageY = 0; pageY < pagesY; ++pageY) {
        const uint slot = pageOf[PageCoordIndex(uint3(x >> 3u, pageY, z >> 3u))];
        if (slot == LQ_NONE) {
            InterlockedAdd(stats[0], carry);
            carry = 0;
            continue;
        }

        for (uint y = 0; y < 8u; ++y) {
            const uint cell = slot * LQ_PAGE_CELLS + LocalIndex(uint3(x & 7u, y, z & 7u));
            uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
            uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
            if (wallId != 0 && IdAt(ids, 0) == wallId) {
                pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
                pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
                sum += LQ_FULL;
                continue;
            }

            const uint total = amountNext[cell] + carry;
            carry = total > LQ_FULL ? total - LQ_FULL : 0u;
            const uint kept = total - carry;
            SetLiquid(ids, amounts, kept);
            pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
            pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
            sum += kept;
        }
    }

    if (carry != 0u)
        InterlockedAdd(stats[0], carry);

    columnEta[column] = (float)sum * (cellEdge / (float)LQ_FULL);
}
