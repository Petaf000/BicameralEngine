// cell_same_pass.hlsl — C-3(T-1519・design-cells §2.2・§2.3・§7): 温度の伝導・柔らかい圧の気体・液体の陰解法の圧力を、
// 同じページ(8³・48 B の面の SoA)の上で 1 ティックの同じ ②(面)③(上限)④(当てる)パスにまとめる捨てる試作。呼ぶ順は
// tests/gpu_cell_same_pass_bench.cpp。
//
// 液体の式は shaders/sim/liquid_pressure.hlsl をそのまま include して、その入口の関数を呼ぶだけ(式は変えない。wt5 の T-1506 と並走)。
// 気体と温度は C-2b(T-1433)+ C-1a の伝導の形(shaders/bench/cell_sleep.hlsl の ② ③ ④ からスリープと預かりを除いたもの)を、
// 液体と同じページの番地(LqThread・CellAt・PlaneAddress)で書き直した。場面はレベル 0 だけ(T-1536 のページの表のレベルの頭は 1 段)。
//
// 入口:
//   別々の形: CsGasFace → CsGasLimit → CsGasApply(読み → 書き。入れ替え)→ 液体の本物のパス一式(liquid_pages_*。入れ替え)
//   まとめた形: 液体の Height … Update(解き)→ CsFace(液体の L4 + 気体の面)→ CsLimit(液体の ③ + 気体の上限)
//              → CsApply(気体と伝導 + 液体の ④)→ CsSettle(液体のオーバーフロー。A・B を書きのページから読む)→ 入れ替え 1 回
// 気体は液体の量を読み(埋まった量に数える)、液体は気体を読まないので、2 つの形はビット単位で同じ結果になる(bench が確かめる)。
//
// 面 C の並び(C-3 で見つけた食い違い。土台の面の登録へ回す): 液体の P の暖めた始まりは C の 2 B 目(LQ_WARM_OFFSET)で、
// C-2b の気体の Δp'(α の減衰)も同じ C の 2 B 目だった。ここでは気体の Δp' を C の 6 B 目(余り)へ移した:
//   C = 温度 u16 | 液体の P の暖めた始まり f16 | 気体の q f16 | 気体の Δp' f16
// 計測専用なので浮動小数点を使ってよい(shaders/bench/ は tools/float_check の外)。
// 入れていないもの(式の変更 = T-1520): 液体が入ると空気が押し出される項(§3.1 の 2 つ目)・液体が熱を運ぶ・液体と気体の面の開きの共有。
#include "sim/liquid_pressure.hlsl"

RWByteAddressBuffer gasLimits : register(u22);  // 1 セル u32: 出る倍率(下 16 bit)・入る倍率(上 16 bit)。Q15
RWByteAddressBuffer gasState : register(u23);   // [0] ティック(上限のパスが進める)・[4] 枠が足りず入れられなかった包み

static const uint CS_SMOKE = 6u;
static const uint CS_PHASE_SOLID = 1u;
static const uint CS_PHASE_LIQUID = 3u;
static const uint CS_PHASE_GAS = 4u;
static const uint CS_CAP = 65535u;
static const uint CS_SCALE_ONE = 32768u;
static const uint CS_REFERENCE_TEMPERATURE = 4688u;  // 293 K(1/16 K)
static const uint CS_CONDUCTANCE = 18u;              // 伝導(Q16 / ティック。C-5 の bench の仮の値。壁は 0)
static const uint CS_SEED = 0x9E3779B9u;

// C-2b の組(c15-osc2-t1。gpu_cell_sleep_bench と同じ値)
static const float CS_SOUND_SPEED = 15.0f;
static const float CS_DIVERGENCE_DAMPING = 0.12f;     // α
static const float CS_OSCILLATION_PER_SECOND = 2.0f;  // η
static const float CS_MEMORY_SECONDS = 1.0f;          // τ
static const float CS_REST_SPEED = 0.002f;
static const float CS_GRAVITY = 9.81f;

static const int3 CS_FACE_OFFSETS[6] = {int3(1, 0, 0),  int3(0, 1, 0),  int3(0, 0, 1),
                                        int3(-1, 0, 0), int3(0, -1, 0), int3(0, 0, -1)};

// --- 物質(試作の表。値はゲームの中身ではない)---
uint CsPhase(uint id) {
    if (id == 0u)
        return 0u;
    if (id == CS_SMOKE)
        return CS_PHASE_GAS;

    return id == liquidId ? CS_PHASE_LIQUID : CS_PHASE_SOLID;
}

uint CsConductance(uint2 ids) {
    return IdAt(ids, 0u) == wallId ? 0u : CS_CONDUCTANCE;
}

float CsDtOverDx() {
    return LQ_DT / cellEdge;
}

float CsSpeedCap() {
    return min(2.0f * CS_SOUND_SPEED, cellEdge / LQ_DT);
}

// --- 枠 ---
struct CsSummary {
    uint gas;
    uint filled;
};

CsSummary CsSummarize(uint2 ids, uint4 amounts) {
    CsSummary summary;
    summary.gas = 0;
    summary.filled = 0;
    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        const uint id = IdAt(ids, slot);
        if (id == 0u)
            continue;

        const uint amount = AmountAt(amounts, slot);
        if (CsPhase(id) == CS_PHASE_GAS)
            summary.gas += amount;
        else
            summary.filled += amount;
    }

    return summary;
}

CsSummary CsLoadSummary(RWByteAddressBuffer pages, uint cell) {
    return CsSummarize(pages.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u)),
                       pages.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u)));
}

bool CsIsOpen(CsSummary summary) {
    return summary.filled < LQ_FULL;
}

struct CsCell {
    uint ids[8];
    uint amounts[8];
};

CsCell CsUnpackCell(uint2 ids, uint4 amounts) {
    CsCell result;
    [unroll] for (uint k = 0; k < 8u; ++k) {
        result.ids[k] = IdAt(ids, k);
        result.amounts[k] = AmountAt(amounts, k);
    }

    return result;
}

void CsPackCell(CsCell result, out uint2 ids, out uint4 amounts) {
    ids = uint2(0, 0);
    amounts = uint4(0, 0, 0, 0);
    [unroll] for (uint k = 0; k < 8u; ++k) {
        uint id = result.ids[k];
        const uint amount = result.amounts[k];
        if (amount == 0u && id != 0u && CsPhase(id) == CS_PHASE_GAS)
            id = 0u;  // 気体が無くなった枠は空ける
        const uint kept = id == 0u ? 0u : amount;
        if (k < 4u)
            ids.x |= id << ((k & 3u) * 8u);
        else
            ids.y |= id << ((k & 3u) * 8u);
        if (k < 2u)
            amounts.x |= kept << ((k & 1u) * 16u);
        else if (k < 4u)
            amounts.y |= kept << ((k & 1u) * 16u);
        else if (k < 6u)
            amounts.z |= kept << ((k & 1u) * 16u);
        else
            amounts.w |= kept << ((k & 1u) * 16u);
    }
}

// 物質 id を want だけ増やす(量の上限・枠で切る)。実際に動いた量を返す
int CsChangeAmount(inout CsCell cell, uint id, int want) {
    int applied = 0;
    bool done = false;
    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (done || cell.ids[k] != id)
            continue;

        const int amount = (int)cell.amounts[k];
        const int next = clamp(amount + want, 0, (int)CS_CAP);
        cell.amounts[k] = (uint)next;
        applied = next - amount;
        done = true;
    }
    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (done || want <= 0 || cell.ids[k] != 0u)
            continue;

        cell.ids[k] = id;
        cell.amounts[k] = (uint)min(want, (int)CS_CAP);
        applied = (int)cell.amounts[k];
        done = true;
    }

    return applied;
}

void CsAddGas(inout CsCell result, uint id, uint moved, inout uint dropped) {
    if (CsChangeAmount(result, id, (int)moved) != (int)moved)
        ++dropped;
}

// --- f16 の欄 ---
float CsFaceSpeed(uint2 d, uint axis) {
    return f16tof32(HalfBitsAt(d, axis));
}

float CsPressureOf(uint2 d) {
    return f16tof32(d.y >> 16u);
}

uint CsFaceMarks(uint2 e) {
    return (e.y >> 16u) & 7u;
}

// Δp' は C の 6 B 目(上の注)
float CsDampedPressure(uint2 d, uint2 c) {
    return CsPressureOf(d) + CS_DIVERGENCE_DAMPING * f16tof32(c.y >> 16u);
}

float CsBuoyancyDt(uint temperature) {
    return CS_GRAVITY * LQ_DT * (1.0f - (float)CS_REFERENCE_TEMPERATURE / (float)max(temperature, 1u));
}

uint CsCourant(uint halfBits) {
    const float speed = abs(f16tof32(halfBits));
    return (uint)min(speed * CsDtOverDx() * 65535.0f, 65535.0f);
}

uint CsFaceFlux(uint upstreamGas, uint courant, uint scale) {
    return (((upstreamGas * courant) >> 16u) * scale) >> 15u;
}

uint CsFaceScale(uint upstreamLimit, uint downstreamLimit) {
    return min(upstreamLimit & 0xFFFFu, downstreamLimit >> 16u);
}

uint CsHash(uint3 cell) {
    uint h = cell.x * 0x8DA6B343u ^ cell.y * 0xD8163841u ^ cell.z * 0xCB1AB31Fu ^ CS_SEED;
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    return h;
}

// 伝導の面の熱(1/16 K)。面の持ち主(+ 側の面を持つセル)が得る量を乱数の丸めで(両側が同じ鍵で同じ整数。C-5)
int CsOwnerConduction(int3 owner, uint axis, int k, int ownerTemperature, int otherTemperature, uint tick) {
    const int q = k * (otherTemperature - ownerTemperature);
    const uint fraction = (uint)q & 0xFFFFu;
    const uint dice = CsHash((uint3)owner + uint3(axis * 7919u, tick * 31u, tick)) & 0xFFFFu;
    return (q >> 16) + (fraction > dice ? 1 : 0);
}

int3 CsAxisOffset(uint axis) {
    return int3(axis == 0u ? 1 : 0, axis == 1u ? 1 : 0, axis == 2u ? 1 : 0);
}

bool CsFaceOpen(int3 p, uint axis, CsSummary me, uint marks) {
    if (!CsIsOpen(me) || ((marks >> axis) & 1u) != 0u)
        return false;

    const uint neighbor = CellAt(p + CsAxisOffset(axis), 0u);
    return neighbor != LQ_NONE && CsIsOpen(CsLoadSummary(pagesRead, neighbor));
}

// --- ② 面: 気体の面の速さ(C-2b)---
float CsAdvanceFace(float u, float accelerationDt, float upwind) {
    const float gradient = u > 0.0f ? u - upwind : upwind - u;
    float next = u - CsDtOverDx() * u * gradient + accelerationDt;
    next = clamp(next, -CsSpeedCap(), CsSpeedCap());
    return abs(next) < CS_REST_SPEED ? 0.0f : next;
}

void GasFaceCell(LqThread self) {
    const CsSummary me = CsLoadSummary(pagesRead, self.cell);
    const uint2 d = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_D, 8u));
    const uint2 c = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_C, 8u));
    const uint marks = CsFaceMarks(pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_E, 8u)));
    const float myPressure = CsDampedPressure(d, c);
    const float myBuoyancy = CsBuoyancyDt(c.x & 0xFFFFu);

    float next[3] = {0.0f, 0.0f, 0.0f};
    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        if (!CsFaceOpen(self.p, axis, me, marks))
            continue;

        const int3 offset = CsAxisOffset(axis);
        const uint neighbor = CellAt(self.p + offset, self.level);
        const uint2 dn = pagesRead.Load2(PlaneAddress(neighbor, LQ_PLANE_D, 8u));
        const uint2 cn = pagesRead.Load2(PlaneAddress(neighbor, LQ_PLANE_C, 8u));

        float accelerationDt = -(CsDampedPressure(dn, cn) - myPressure) * CsDtOverDx();
        if (axis == 1u)
            accelerationDt += 0.5f * (myBuoyancy + CsBuoyancyDt(cn.x & 0xFFFFu));

        const float u = CsFaceSpeed(d, axis);
        float upwind = 0.0f;
        const uint upwindCell = CellAt(self.p + (u > 0.0f ? -offset : offset), self.level);
        if (upwindCell != LQ_NONE)
            upwind = CsFaceSpeed(pagesRead.Load2(PlaneAddress(upwindCell, LQ_PLANE_D, 8u)), axis);

        next[axis] = CsAdvanceFace(u, accelerationDt, upwind);
    }

    pagesWrite.Store2(
        PlaneAddress(self.cell, LQ_PLANE_D, 8u),
        uint2(ToHalfNearest(next[0]) | (ToHalfNearest(next[1]) << 16u), ToHalfNearest(next[2]) | (d.y & 0xFFFF0000u)));
}

// 面の新しい速さのビット(+ 側は自分の欄・− 側は − 側の隣の欄)
uint CsNewFaceBits(LqThread self, uint face, uint2 own) {
    const uint axis = face % 3u;
    if (face < 3u)
        return HalfBitsAt(own, axis);

    const uint neighbor = CellAt(self.p + CS_FACE_OFFSETS[face], self.level);
    if (neighbor == LQ_NONE)
        return 0u;

    return HalfBitsAt(pagesWrite.Load2(PlaneAddress(neighbor, LQ_PLANE_D, 8u)), axis);
}

// --- ③ 上限: 気体の出る倍率・入る倍率(Q15)---
void GasLimitCell(LqThread self, uint group, uint thread) {
    if (group == 0u && thread == 0u)
        gasState.Store(0u, gasState.Load(0u) + 1u);  // ティック(④ の伝導の乱数の丸めの鍵)

    const CsSummary me = CsLoadSummary(pagesRead, self.cell);
    const uint2 own = pagesWrite.Load2(PlaneAddress(self.cell, LQ_PLANE_D, 8u));

    uint outgoing = 0;
    uint incoming = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        const uint neighbor = CellAt(self.p + CS_FACE_OFFSETS[face], self.level);
        if (neighbor == LQ_NONE)
            continue;

        const uint bits = CsNewFaceBits(self, face, own);
        const uint courant = CsCourant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        if ((face < 3u) == positive)
            outgoing += (me.gas * courant) >> 16u;
        else
            incoming += (CsLoadSummary(pagesRead, neighbor).gas * courant) >> 16u;
    }

    const uint room = me.gas < CS_CAP ? CS_CAP - me.gas : 0u;
    const uint outScale = outgoing > me.gas ? (me.gas << 15u) / outgoing : CS_SCALE_ONE;
    const uint inScale = incoming > room ? (room << 15u) / incoming : CS_SCALE_ONE;
    gasLimits.Store(self.cell * 4u, outScale | (inScale << 16u));
}

// --- ④ 当てる: 伝導・気体の包み・温度を風上から・柔らかい圧(C-2b の η の組)---
// merged = まとめた形(面 C の液体の P の暖めた始まりは同じティックの CsFace が書きのページに書いた値を残す。
// 面 E は液体の ④ が書くので触らない)。別々の形では読みのページの値を写す。
void GasApplyCell(LqThread self, bool merged) {
    const uint cell = self.cell;
    const uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
    const uint2 c = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_C, 8u));
    const uint2 oldD = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_D, 8u));
    const CsSummary me = CsSummarize(ids, amounts);
    const uint2 own = pagesWrite.Load2(PlaneAddress(cell, LQ_PLANE_D, 8u));
    const uint myLimit = gasLimits.Load(cell * 4u);
    const int temperature = (int)(c.x & 0xFFFFu);
    const uint myConductance = CsConductance(ids);
    const uint tick = gasState.Load(0u);

    CsCell result = CsUnpackCell(ids, amounts);
    uint dropped = 0;
    int heatIn = 0;
    uint courantIn = 0;
    int conduction = 0;
    float divergence = 0.0f;

    [unroll] for (uint face = 0; face < 6u; ++face) {
        const int3 neighborP = self.p + CS_FACE_OFFSETS[face];
        const uint neighbor = CellAt(neighborP, self.level);
        if (neighbor == LQ_NONE)
            continue;

        const uint2 nIds = pagesRead.Load2(PlaneAddress(neighbor, LQ_PLANE_A, 8u));
        const int nTemperature = (int)(pagesRead.Load(PlaneAddress(neighbor, LQ_PLANE_C, 8u)) & 0xFFFFu);

        // 伝導(k = 両側の小さい方。面の持ち主の側で丸める)
        const int k = (int)min(myConductance, CsConductance(nIds));
        const uint axis = face % 3u;
        conduction += face < 3u ? CsOwnerConduction(self.p, axis, k, temperature, nTemperature, tick)
                                : -CsOwnerConduction(neighborP, axis, k, nTemperature, temperature, tick);

        const uint bits = CsNewFaceBits(self, face, own);
        divergence += face < 3u ? f16tof32(bits) : -f16tof32(bits);
        const uint courant = CsCourant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        const uint neighborLimit = gasLimits.Load(neighbor * 4u);
        if ((face < 3u) == positive) {  // 出る
            if (me.gas == 0u)
                continue;

            const uint flux = CsFaceFlux(me.gas, courant, CsFaceScale(myLimit, neighborLimit));
            [unroll] for (uint k2 = 0; k2 < 8u; ++k2) {
                const uint id = IdAt(ids, k2);
                if (id == 0u || CsPhase(id) != CS_PHASE_GAS)
                    continue;

                result.amounts[k2] -= AmountAt(amounts, k2) * flux / me.gas;
            }
            continue;
        }

        // 入る: 温度を風上から(熱は保存しない = D-709)と、上流の気体を物質ごとに
        heatIn += (int)(courant >> 4u) * (nTemperature - temperature);
        courantIn += courant >> 4u;

        const uint4 nAmounts = pagesRead.Load4(PlaneAddress(neighbor, LQ_PLANE_B, 16u));
        const CsSummary upstream = CsSummarize(nIds, nAmounts);
        if (upstream.gas == 0u)
            continue;

        const uint flux = CsFaceFlux(upstream.gas, courant, CsFaceScale(neighborLimit, myLimit));
        [unroll] for (uint j = 0; j < 8u; ++j) {
            const uint id = IdAt(nIds, j);
            if (id == 0u || CsPhase(id) != CS_PHASE_GAS)
                continue;

            const uint moved = AmountAt(nAmounts, j) * flux / upstream.gas;
            if (moved != 0u)
                CsAddGas(result, id, moved, dropped);
        }
    }

    uint2 newIds;
    uint4 newAmounts;
    CsPackCell(result, newIds, newAmounts);

    const int nextTemperature = clamp(temperature + heatIn / (int)max(courantIn, 4096u) + conduction, 0, 65535);

    // 圧のずれ(C-2b の η の組): p' −= c̃² dt div(u)/dx − η dt q、q ← (q + Δp')(1 − dt/τ)
    const float pressure = CsPressureOf(oldD);
    const float oscillation = f16tof32(c.y & 0xFFFFu);
    float nextPressure = 0.0f;
    if (CsIsOpen(me))
        nextPressure = pressure - CS_SOUND_SPEED * CS_SOUND_SPEED * CsDtOverDx() * divergence -
                       CS_OSCILLATION_PER_SECOND * LQ_DT * oscillation;
    const uint pressureBits = ToHalfNearest(nextPressure);
    const float change = f16tof32(pressureBits) - pressure;
    const uint deltaBits = ToHalfNearest(change);
    float nextOscillation = 0.0f;
    if (CsIsOpen(me))
        nextOscillation = (oscillation + change) * (1.0f - LQ_DT / CS_MEMORY_SECONDS);
    const uint oscillationBits = ToHalfNearest(nextOscillation);

    const uint warmHigh = (merged ? pagesWrite.Load(PlaneAddress(cell, LQ_PLANE_C, 8u)) : c.x) & 0xFFFF0000u;
    pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), newIds);
    pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), newAmounts);
    pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_C, 8u),
                      uint2((uint)nextTemperature | warmHigh, oscillationBits | (deltaBits << 16u)));
    pagesWrite.Store(PlaneAddress(cell, LQ_PLANE_D, 8u) + 4u, (own.y & 0xFFFFu) | (pressureBits << 16u));
    if (!merged)
        pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_E, 8u), pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_E, 8u)));
    if (dropped != 0u)
        gasState.InterlockedAdd(4u, dropped);
}

// --- 別々の形: 気体と温度だけのパス ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void CsGasFace(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    GasFaceCell(ThreadOf(group.x, thread.x));
}

    [numthreads(LQ_PAGE_CELLS, 1, 1)] void CsGasLimit(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    GasLimitCell(ThreadOf(group.x, thread.x), group.x, thread.x);
}

[numthreads(LQ_PAGE_CELLS, 1, 1)] void CsGasApply(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    GasApplyCell(ThreadOf(group.x, thread.x), false);
}

    // --- まとめた形: ② ③ ④ に液体と気体を同じパスで ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void CsFace(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    LqVelocity(thread, group);  // 液体の L4(面 C の P の暖めた始まり・面 D の写し・面 E)。気体の面が面 D を上書きする
    GasFaceCell(ThreadOf(group.x, thread.x));
}

[numthreads(LQ_PAGE_CELLS, 1, 1)] void CsLimit(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    LqOutflow(thread, group);
    GasLimitCell(ThreadOf(group.x, thread.x), group.x, thread.x);
}

    [numthreads(LQ_PAGE_CELLS, 1, 1)] void CsApply(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    GasApplyCell(ThreadOf(group.x, thread.x), true);
    LqApply(thread, group);  // 移す前の量・運動量の移流(面 E)
}

// 液体のオーバーフロー(LqSettle と同じ式。気体の ④ が書いた面 A・B を書きのページから読む所だけが違う)。
// 柱の並べ方と静かの判定(量の変わり)も LqSettle と同じ(T-1535 3 本目)
[numthreads(LQ_COLUMN_GROUP, 1, 1)] void CsSettle(uint3 id : SV_DispatchThreadID) {
    const uint3 world = WorldCells(0u);
    const uint column = id.x;
    if (column >= world.x * world.z)
        return;

    const uint block = column >> 6u;  // ページの柱
    const uint x = (block % pagesX) * 8u + (column & 7u);
    const uint z = (block / pagesX) * 8u + ((column >> 3u) & 7u);
    const bool keepF32 = (flags & LQ_FLAG_VELOCITY_F32) != 0u && (flags & LQ_FLAG_NO_CARRY) == 0u;
    uint carry = 0;
    for (uint pageY = 0; pageY < pagesY; ++pageY) {
        const uint slot = SlotAt(uint3(x >> 3u, pageY, z >> 3u), 0u);
        if (slot == LQ_NONE) {
            InterlockedAdd(stats[0], carry);
            carry = 0;
            continue;
        }

        uint change = 0;
        for (uint y = 0; y < 8u; ++y) {
            const uint cell = slot * LQ_PAGE_CELLS + LocalIndex(uint3(x & 7u, y, z & 7u));
            uint2 ids = pagesWrite.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
            uint4 amounts = pagesWrite.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
            if (wallId != 0 && IdAt(ids, 0) == wallId)
                continue;

            const uint total = amountNext[cell] + carry;
            const uint kept = KeptAmount(total, (int3)uint3(x, pageY * 8u + y, z), 0u);
            carry = total - kept;
            change = max(change, AmountChange(LiquidIn(ids, amounts), kept));  // 気体の ④ は液体の量を変えない = 前の量
            SetLiquid(ids, amounts, kept, false);
            pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
            pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
            if (keepF32) {
                velocity.Store(cell * 12u, coefficients[cell].x);
                velocity.Store(cell * 12u + 4u, coefficients[cell].y);  // 縦の移流(T-1506・ADR-0587)
                velocity.Store(cell * 12u + 8u, coefficients[cell].z);
            }
        }

        if (SleepOn())
            NoteChange(slot, change);
    }

    if (carry != 0u)
        InterlockedAdd(stats[0], carry);
}
