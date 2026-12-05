// physics_bindings.hlsli — 物理の 1 刻みのシェーダー(physics_step.hlsl の Compute と physics_graph.hlsl の Work Graph)が共有する
// バッファの結び方・ルート定数・組の置き場所の部品。ルート署名は engine/src/sim/gpu_physics.cpp の ROOT_LAYOUT と同じ順。
// Work Graph のノードも同じグローバルのルート署名で動く(ノードごとのローカルのルート署名は使わない)。
//
// 組の置き場所: 組は「持ち主」の物の枠(1 物 slotsPerBody 個)に、相手の番号の昇順で入る(持ち主 = 片方が動かない物なら動く方、それ以外は OwnsDynamicPair)。
// 枠は 2 組あり(currentHalf が今の小刻み、もう片方が前の小刻み)、前の小刻みの同じ組から引き継ぐ。点が 0 の枠は「組が無い」。
// 動く物は、自分が入っている組の枠の一覧(incident)を持つ。並びは原子的な加算の順で決まらないが、読む側(6×6 の和・彩色の隣)は順番に依存しない。
// 枠・一覧・色が足りなかったら統計の overflow に印を付ける(テストが落とす。M1 の原理の確認なので数は固定。上限なしは T-0045)。
#ifndef BICAMERAL_PHYSICS_BINDINGS_HLSLI
#define BICAMERAL_PHYSICS_BINDINGS_HLSLI

#include "common/physics_heat.hlsli"
#include "common/physics_step.hlsli"

// 組(PxManifold、3016 バイト)は構造化バッファの要素の上限(2048 バイト)を超えるので、見出しと点に分けて置く
struct ManifoldHeader {
    uint32_t bodyA;
    uint32_t bodyB;
    uint32_t count;
    uint32_t rollingQ16;  // PxManifold::rollingQ16(T-1555)
    PxVec3 normal;
    int64_t frictionQ16;
    int64_t beta;
    int64_t minPenalty;
    int64_t maxPenalty;
};

// --- 結び付け(gpu_physics.cpp の GpuPhysicsBinding と同じ順)---
// u1 組の見出し [2][bodyCount × slotsPerBody] / u2 持ち主の枠の使っている数 [2][bodyCount] /
// u3 枠の相手の番号(今の小刻み)[bodyCount × slotsPerBody] / u4 物の組の一覧(枠の番号 | 物が A なら INCIDENT_IS_A)[bodyCount × incidentPerBody] /
// u5 一覧の数 [bodyCount] / u6 β の「触れている質量」(mg)[bodyCount] / u7 彩色の回ごとの色(交互に読み書き)[2][bodyCount] /
// u8 統計(GpuPhysicsStats)/ u9 組の点 [2][bodyCount × slotsPerBody][PX_MANIFOLD_POINTS] /
// u10 枠の接触の幾何(Work Graph の NarrowphaseNode → Compute の BuildManifolds。T-0092。丸めた凸の組は physics_convex.hlsl が書く。T-1591)[bodyCount × slotsPerBody] /
// u11 色ごとの Work Graph の GPU の入力(D3D12_NODE_GPU_INPUT × PX_GPU_MAX_COLORS)/ u12 色ごとの物の一覧 [PX_GPU_MAX_COLORS][bodyCount] /
// u13 色ごとの「その色の物がいる」(uint64 × PX_GPU_MAX_COLORS。色ごとの解の述語。T-0094)/
// u14 熱の入口 [substeps][bodyCount × slotsPerBody][PX_MANIFOLD_POINTS](PxHeatEntry。T-0542)/
// u15 熱の帳簿(PxHeatLedger 32 バイト + 刻みの中の和 HEAT_SUM_*)/
// u16 ジョイント [max(1, jointCount)](PxJoint。T-1556)/
// u17 物ごとのジョイントの一覧 [bodyCount][1 + PX_GPU_MAX_JOINTS_PER_BODY](先頭が数、続けてジョイントの番号 | 物が A なら INCIDENT_IS_A。動く物だけ)/
// t0 パラメータ 1 個 / t1 場面から作った初めの物 / t2 場面から作った初めのジョイント /
// t3 丸めた凸の池(ByteAddressBuffer。見出し + 物ごとの凸包の番号・凸包・頂点・面・辺・輪。読むのは sim/physics_convex.hlsl だけ。T-1591)
RWStructuredBuffer<PxBody> g_bodies : register(u0);
RWStructuredBuffer<ManifoldHeader> g_manifolds : register(u1);
RWStructuredBuffer<uint32_t> g_slotCounts : register(u2);
RWStructuredBuffer<uint32_t> g_candidates : register(u3);
RWStructuredBuffer<uint32_t> g_incident : register(u4);
RWStructuredBuffer<uint32_t> g_incidentCounts : register(u5);
RWStructuredBuffer<uint64_t> g_touchMass : register(u6);
RWStructuredBuffer<int32_t> g_colors
    : register(u7);  // 色 2 組・剥がした回 2 組・残りの隣の数の最小 3 つ(PeelBase・PeelMinSlot)
RWByteAddressBuffer g_stats : register(u8);
RWStructuredBuffer<PxContactPoint> g_points : register(u9);
RWStructuredBuffer<PxContactGeometry> g_geometry : register(u10);
RWByteAddressBuffer g_colorInputs : register(u11);
RWStructuredBuffer<uint32_t> g_colorBodies : register(u12);
RWByteAddressBuffer g_colorPredicates : register(u13);
RWStructuredBuffer<PxHeatEntry> g_heatEntries : register(u14);
RWByteAddressBuffer g_heat : register(u15);
RWStructuredBuffer<PxJoint> g_joints : register(u16);
RWStructuredBuffer<uint32_t> g_jointLists : register(u17);
StructuredBuffer<PxParameters> g_parameters : register(t0);
StructuredBuffer<PxBody> g_initialBodies : register(t1);
StructuredBuffer<PxJoint> g_initialJoints : register(t2);
ByteAddressBuffer g_convexPool : register(t3);

cbuffer RootConstants : register(b0) {
    uint32_t g_bodyCount;
    uint32_t g_slotsPerBody;
    uint32_t g_incidentPerBody;
    uint32_t g_currentHalf;  // 今の小刻みの組の枠(0 / 1)
    uint32_t g_tickLow;
    uint32_t g_tickHigh;
    uint32_t g_frictionQ16;
    int32_t g_color;        // SolveColor が解く色
    uint32_t g_alphaQ16;    // 本反復は 65536、最後の 1 回は 0
    uint32_t g_colorIn;     // ColorRound が読む色の組(0 / 1)。FinishColoring は最後の回の結果の組
    uint32_t g_resetStats;  // 1 なら BeginSubstep が統計を 0 にする(刻みの最初の小刻み)
    uint32_t g_solveEntry;  // physics_graph.hlsl の SolveBodyNode の入口の番号(Initialize が色ごとの GPU の入力に書く)
    uint32_t g_colorBodiesLow;  // u12 の GPU の仮想アドレス
    uint32_t g_colorBodiesHigh;
    // 重力(2^-20 m/s²。PxParameters::gravity と同じ単位)。刻みごとに替えられるように t0 でなくルート定数で渡す
    // (環境の値のホットリロード。表の差し替えの刻みから新しい重力。T-0444)
    uint32_t g_gravityLow;
    uint32_t g_gravityHigh;
    uint32_t g_jointCount;  // ジョイントの数(T-1556)
};

// --- 色ごとの GPU の入力(D3D12_NODE_GPU_INPUT: 入口・レコードの数・レコードのアドレスと間隔、24 バイト)---
static const uint32_t COLOR_INPUT_BYTES = 24;
static const uint32_t COLOR_RECORD_STRIDE_BYTES = 4;  // レコード = 物の番号 1 つ

// --- 統計の並び(GpuPhysicsStats)---
static const uint32_t STATS_MAX_PENETRATION = 0;  // uint64
static const uint32_t STATS_CONTACT_COUNT = 8;
static const uint32_t STATS_COLOR_COUNT = 12;
static const uint32_t STATS_SOLVE_FAILURES = 16;
static const uint32_t STATS_OVERFLOW = 20;

// --- overflow の印 ---
static const uint32_t OVERFLOW_SLOTS = 1;      // 持ち主の枠が足りない
static const uint32_t OVERFLOW_INCIDENT = 2;   // 物の組の一覧が足りない
static const uint32_t OVERFLOW_UNCOLORED = 4;  // 彩色の回数が足りない(塗れなかった物がある)
static const uint32_t OVERFLOW_COLORS = 8;     // 色の数が PX_GPU_MAX_COLORS を超えた
static const uint32_t OVERFLOW_JOINTS = 16;    // 物のジョイントの一覧が足りない(PX_GPU_MAX_JOINTS_PER_BODY。T-1556)

static const uint32_t INCIDENT_IS_A = 0x80000000u;

// --- 小さな部品 -------------------------------------------------------------------------------
uint32_t ManifoldIndex(uint32_t manifoldHalf, uint32_t slot) {
    return manifoldHalf * g_bodyCount * g_slotsPerBody + slot;
}

uint64_t CurrentTick() {
    return ((uint64_t)g_tickHigh << 32) | (uint64_t)g_tickLow;
}

// 今の刻みの重力(2^-20 m/s²。ルート定数。T-0444)
int64_t CurrentGravity() {
    return (int64_t)(((uint64_t)g_gravityHigh << 32) | (uint64_t)g_gravityLow);
}

void Flag(uint32_t bit) {
    g_stats.InterlockedOr(STATS_OVERFLOW, bit);
}

// 今の小刻みの、点がある組の枠か
bool IsLiveSlot(uint32_t slot) {
    if (slot >= g_bodyCount * g_slotsPerBody)
        return false;

    const uint32_t owner = slot / g_slotsPerBody;
    const uint32_t k = slot % g_slotsPerBody;
    if (k >= g_slotCounts[g_currentHalf * g_bodyCount + owner])
        return false;

    return g_manifolds[ManifoldIndex(g_currentHalf, slot)].count > 0;
}

uint32_t PointIndex(uint32_t manifoldIndex, uint32_t k) {
    return manifoldIndex * PX_MANIFOLD_POINTS + k;
}

// --- 熱の帳簿(u15。T-0542・common/physics_heat.hlsli)---
// 0〜31: PxHeatLedger(returnedMilliJoules・remainder・weightSum・tickMilliJoules)/ 32〜55: 刻みの中の和(刻みの終わりに 0 へ戻す)
static const uint32_t HEAT_LEDGER_RETURNED = 0;
static const uint32_t HEAT_LEDGER_REMAINDER = 8;
static const uint32_t HEAT_LEDGER_WEIGHT_SUM = 16;
static const uint32_t HEAT_LEDGER_TICK = 24;
static const uint32_t HEAT_SUM_DISSIPATED = 32;  // Σ 物の dissipatedEnergy(2 の補数の 64bit の和)
static const uint32_t HEAT_SUM_WEIGHT = 40;      // Σ 入口の重み(刻みの全部の小刻み)
static const uint32_t HEAT_SUM_RETURNED = 48;    // この刻みに分けた熱(mJ)
static const uint32_t HEAT_BUFFER_BYTES = 56;

// 入口の番号(小刻み substep の枠 slot の点 k)
uint32_t HeatEntryIndex(uint32_t substep, uint32_t slot, uint32_t k) {
    return (substep * g_bodyCount * g_slotsPerBody + slot) * PX_MANIFOLD_POINTS + k;
}

// 組(PxManifold、3 KB)を丸ごと局所に持つ関数は置かない: 組を局所に持つ Compute のパスは、別のキューの仕事(窓の描画)が割り込むと
// 結果が時々変わった(T-0098。局所のメモリの扱いが原因と見ているが未確認)。組はバッファの上で点ごとに読み書きする
// (BuildSlot・Recollide・PrepareManifolds。CPU は PxBuildManifold・PxRecollideManifold・PxWarmStartManifold で同じ手順)

// 前の小刻みの組を、点を 1 つずつバッファから読む形で渡す(PxBuildManifold の Previous。組を局所に写さない)
struct GpuPreviousManifold {
    uint32_t index;  // 組の番号(ManifoldIndex)
    uint32_t count;  // 0 なら前の組は無い

    uint32_t Count() { return count; }

    PxContactPoint Point(uint32_t j) { return g_points[PointIndex(index, j)]; }
};

// 前の小刻みの同じ組(持ち主の枠を探す。無ければ count = 0)
GpuPreviousManifold FindPrevious(uint32_t owner, uint32_t a, uint32_t b) {
    const uint32_t previousHalf = 1 - g_currentHalf;
    const uint32_t count = g_slotCounts[previousHalf * g_bodyCount + owner];
    GpuPreviousManifold previous;
    previous.index = 0;
    previous.count = 0;
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t index = ManifoldIndex(previousHalf, owner * g_slotsPerBody + k);
        if (g_manifolds[index].count > 0 && g_manifolds[index].bodyA == a && g_manifolds[index].bodyB == b) {
            previous.index = index;
            previous.count = g_manifolds[index].count;
            return previous;
        }
    }

    return previous;
}

void AddIncident(uint32_t body, uint32_t entry) {
    uint32_t position = 0;
    InterlockedAdd(g_incidentCounts[body], 1, position);
    if (position >= g_incidentPerBody) {
        Flag(OVERFLOW_INCIDENT);
        return;
    }

    g_incident[body * g_incidentPerBody + position] = entry;
}

uint32_t IncidentCount(uint32_t body) {
    return min(g_incidentCounts[body], g_incidentPerBody);
}

// 組の一覧の 1 つの相手(動く物どうしの組だけが彩色の隣)
uint32_t PartnerOf(uint32_t entry) {
    const uint32_t index = ManifoldIndex(g_currentHalf, entry & ~INCIDENT_IS_A);
    return (entry & INCIDENT_IS_A) != 0 ? g_manifolds[index].bodyB : g_manifolds[index].bodyA;
}

// --- ジョイントの一覧(T-1556)---
// 物ごとの一覧は初め(BuildJointLists)に 1 回だけ作る。切れたジョイントも残し、読む側が飛ばす(IsJointLive・IsJoinedPair)
static const uint32_t JOINT_LIST_STRIDE = 1 + PX_GPU_MAX_JOINTS_PER_BODY;
static const uint32_t NO_NEIGHBOR = 0xFFFFFFFFu;

uint32_t JointListCount(uint32_t body) {
    return min(g_jointLists[body * JOINT_LIST_STRIDE], PX_GPU_MAX_JOINTS_PER_BODY);
}

uint32_t JointListEntry(uint32_t body, uint32_t e) {
    return g_jointLists[body * JOINT_LIST_STRIDE + 1 + e];
}

void AddJointListEntry(uint32_t body, uint32_t entry) {
    uint32_t position = 0;
    InterlockedAdd(g_jointLists[body * JOINT_LIST_STRIDE], 1, position);
    if (position >= PX_GPU_MAX_JOINTS_PER_BODY) {
        Flag(OVERFLOW_JOINTS);
        return;
    }

    g_jointLists[body * JOINT_LIST_STRIDE + 1 + position] = entry;
}

uint32_t JointPartnerOf(uint32_t entry) {
    const uint32_t joint = entry & ~INCIDENT_IS_A;
    return (entry & INCIDENT_IS_A) != 0 ? g_joints[joint].bodyB : g_joints[joint].bodyA;
}

bool IsJointLive(uint32_t joint) {
    return PxJointIsLive(g_joints[joint].flags, g_bodies[g_joints[joint].bodyA], g_bodies[g_joints[joint].bodyB]);
}

// 動く物 i と j が切れていないジョイントで直接つながっているか(D-739。PhysicsWorld::IsJoined)
bool IsJoinedPair(uint32_t i, uint32_t j) {
    const uint32_t count = JointListCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t entry = JointListEntry(i, e);
        if (JointPartnerOf(entry) == j && (g_joints[entry & ~INCIDENT_IS_A].flags & PX_JOINT_BROKEN) == 0)
            return true;
    }

    return false;
}

// 彩色の隣: 組の一覧の相手に続けて、ジョイントの相手(切れた・世界にいないジョイントは NO_NEIGHBOR)。
// PhysicsWorld::DynamicNeighbors と同じ数え方(ジョイント 1 つ = 隣 1 つ。動かない相手は読む側が飛ばす)
uint32_t NeighborCount(uint32_t i) {
    return IncidentCount(i) + JointListCount(i);
}

uint32_t NeighborOf(uint32_t i, uint32_t e) {
    const uint32_t contacts = IncidentCount(i);
    if (e < contacts)
        return PartnerOf(g_incident[i * g_incidentPerBody + e]);

    const uint32_t entry = JointListEntry(i, e - contacts);
    return IsJointLive(entry & ~INCIDENT_IS_A) ? JointPartnerOf(entry) : NO_NEIGHBOR;
}

// --- 広域の選別と接触の生成(Compute の Broadphase・Narrowphase と Work Graph の physics_graph.hlsl が共有)-----------------
// 動く物どうしの組 (i, j) の持ち主が i か: 番号の偶奇が同じなら小さい方、違えば大きい方(T-1524)。
// いつも小さい方にすると、番号の小さい物が山の下で近い相手を全部持って枠(slotsPerBody)があふれる。
// 偶奇で分けると 1 物の持つ組がおよそ半分になる。組の見出しの bodyA・bodyB は持ち主によらず番号の小さい方・大きい方
bool OwnsDynamicPair(uint32_t i, uint32_t j) {
    return ((i ^ j) & 1) == 0 ? i < j : i > j;
}

// 持ち主 i の、近い相手を番号の昇順に g_candidates へ。枠の数を返す
uint32_t CollectCandidates(uint32_t i) {
    const PxParameters p = g_parameters[0];
    const int64_t rate = PxStepRate(p);
    const PxBody self = g_bodies[i];
    uint32_t count = 0;
    for (uint32_t j = 0; j < g_bodyCount && PxIsDynamic(self) && self.active != 0; ++j) {
        if (j == i)
            continue;

        const PxBody other = g_bodies[j];
        if (PxIsDynamic(other) && !OwnsDynamicPair(i, j))  // この組の持ち主は j
            continue;

        int64_t margin = 0;
        if (i < j)
            margin = PxPairMargin(self, other, p, rate);
        else
            margin = PxPairMargin(other, self, p, rate);

        if (margin < 0 || IsJoinedPair(i, j))  // D-739: 直接ジョイントでつながった組は当たりを取らない
            continue;

        if (count == g_slotsPerBody) {
            Flag(OVERFLOW_SLOTS);
            continue;
        }

        g_candidates[i * g_slotsPerBody + count] = j;
        count += 1;
    }

    return count;
}

// 組のどちらかが丸めた凸なら凸の式で当てる(CPU の PhysicsWorld::UsesConvex と同じ。箱どうしは前の箱の式のまま)
bool UsesConvexPair(PxBody bodyA, PxBody bodyB) {
    return bodyA.convexHull != 0 || bodyB.convexHull != 0;
}

// 枠(相手がいる)の接触の幾何。点が無ければ count = 0。丸めた凸の組は、先に ConvexNarrowphase(sim/physics_convex.hlsl)が
// g_geometry に書いた当たり(float の式はそのパスだけ。D-749・T-1591)
PxContactGeometry CollideGeometry(uint32_t slot, uint32_t other) {
    const uint32_t owner = slot / g_slotsPerBody;
    const PxBody bodyA = g_bodies[min(owner, other)];
    const PxBody bodyB = g_bodies[max(owner, other)];
    if (UsesConvexPair(bodyA, bodyB))
        return g_geometry[slot];

    const PxParameters p = g_parameters[0];
    const int64_t margin = PxPairMargin(bodyA, bodyB, p, PxStepRate(p));

    return PxCollideBoxes(PxShapeOf(bodyA), PxShapeOf(bodyB), margin);
}

// PxMatchByProximity と同じ手順を、今の組の点をバッファの上で読み書きして(組を局所に持たない。BuildSlot)。
// 片方を変えたらもう片方も変える(gpu_physics_test・gpu_probe_physics_test が CPU とのビット一致で確かめる)
void MatchByProximityInBuffer(uint32_t index, uint32_t count, PxQuat rotationA, GpuPreviousManifold old,
                              int64_t proximity) {
    uint32_t usedOld = 0;
    uint32_t matchedNew = 0;
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t feature = g_points[PointIndex(index, k)].feature;
        for (uint32_t j = 0; j < old.Count(); ++j) {
            if (old.Point(j).feature != feature)
                continue;

            usedOld |= 1u << j;
            matchedNew |= 1u << k;
        }
    }

    const PxMat3 rotation = PxRotationMatrix(rotationA);
    for (uint32_t k = 0; k < count; ++k) {
        if ((matchedNew & (1u << k)) != 0)
            continue;

        PxContactPoint current = g_points[PointIndex(index, k)];
        const PxVec3 here = PxMulMat(rotation, current.localA, PX_UNIT_SHIFT);
        int32_t nearestIndex = -1;
        int64_t nearest = proximity;
        for (uint32_t j = 0; j < old.Count(); ++j) {
            const PxContactPoint oldPoint = old.Point(j);
            const PxVec3 there = PxMulMat(rotation, oldPoint.localA, PX_UNIT_SHIFT);
            const int64_t distance = (int64_t)PxLength(PxSub(here, there));
            const bool similar = PxDot(oldPoint.normal, current.normal, PX_UNIT_SHIFT) >= PX_NORMAL_SIMILARITY;
            if ((usedOld & (1u << j)) != 0 || distance >= nearest || !similar)
                continue;

            nearest = distance;
            nearestIndex = (int32_t)j;
        }

        if (nearestIndex < 0)
            continue;

        usedOld |= 1u << (uint32_t)nearestIndex;
        const PxContactPoint nearestPoint = old.Point((uint32_t)nearestIndex);
        FX_UNROLL
        for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
            current.rows[r].lambda = nearestPoint.rows[r].lambda;
            current.rows[r].penalty = nearestPoint.rows[r].penalty;
        }

        g_points[PointIndex(index, k)] = current;
    }
}

// 接触の幾何から組を作り、前の小刻みの同じ組から引き継ぐ。統計・β の質量・物の一覧も。
// PxBuildManifold と同じ手順を、組(3 KB)を局所に持たずにバッファの上で(T-0098: 組を局所に持つ Compute のパスは、
// 別のキューの仕事(描画)が割り込むと結果が時々変わった)
void BuildSlot(uint32_t slot, uint32_t other, PxContactGeometry geometry) {
    const uint32_t owner = slot / g_slotsPerBody;
    const uint32_t index = ManifoldIndex(g_currentHalf, slot);
    if (geometry.count == 0) {
        g_manifolds[index].count = 0;
        return;
    }

    const uint32_t a = min(owner, other);
    const uint32_t b = max(owner, other);
    const PxBody bodyA = g_bodies[a];
    const PxBody bodyB = g_bodies[b];
    const PxParameters p = g_parameters[0];
    const PxPenaltyRange range = PxPairPenaltyRange(bodyA, bodyB, p, PxStepRate(p));

    ManifoldHeader header;
    header.bodyA = a;
    header.bodyB = b;
    header.count = geometry.count;
    header.rollingQ16 = PxPairRolling(bodyA, bodyB);
    header.normal = geometry.normal;
    header.frictionQ16 = (int64_t)g_frictionQ16;
    header.beta = 0;
    header.minPenalty = range.low;
    header.maxPenalty = range.high;
    g_manifolds[index] = header;

    const PxBox shapeA = PxShapeOf(bodyA);
    const PxBox shapeB = PxShapeOf(bodyB);
    const GpuPreviousManifold previous = FindPrevious(owner, a, b);
    for (uint32_t k = 0; k < geometry.count; ++k) {
        const PxContactPoint contactPoint = PxMakeContactPoint(geometry.points[k], geometry.normal, shapeA, shapeB,
                                                               range.low);
        g_points[PointIndex(index, k)] = PxInheritFromPrevious(contactPoint, previous);
    }

    MatchByProximityInBuffer(index, geometry.count, bodyA.rotation, previous, p.proximityMatch);

    g_stats.InterlockedMax64(STATS_MAX_PENETRATION, (uint64_t)PxMaxPenetration(geometry));
    g_stats.InterlockedAdd(STATS_CONTACT_COUNT, geometry.count);
    InterlockedMax(g_touchMass[a], PxTouchMass(bodyB));
    InterlockedMax(g_touchMass[b], PxTouchMass(bodyA));
    if (PxIsDynamic(bodyA))
        AddIncident(a, slot | INCIDENT_IS_A);

    if (PxIsDynamic(bodyB))
        AddIncident(b, slot);
}

// --- 1 つの物を 1 グループで解く(1 スレッド = 1 接触点。T-0092。Compute の SolveColor と Work Graph の SolveBodyNode)---------------
// 1 スレッド = 1 物で順に足す形(T-0090)と同じ結果: 物の 6×6 は点ごとの寄与の整数の和(2^64 を法とする和なので順番に依存しない)。
// 点ごとの寄与をスレッドで並列に作り、ウェーブと共有メモリで足してから、ウェーブ(T-0095)か 1 スレッドが解く。
static const uint32_t SOLVE_GROUP_THREADS = 64;
static const uint32_t SOLVE_SYSTEM_WORDS = 42;                                           // 6×6 + 6
static const uint32_t SOLVE_GROUP_MANIFOLDS = SOLVE_GROUP_THREADS / PX_MANIFOLD_POINTS;  // 1 回にまとめて見る組の数

groupshared uint64_t g_systemSum[SOLVE_SYSTEM_WORDS];

#include "sim/physics_solve6_wave.hlsli"

// 物 i の組の一覧の e 番目の組の k 番目の点の 3 行(点が無ければ 0)
PxBodySystem PointContribution(uint32_t i, PxBody body, uint32_t e, uint32_t k, int64_t alphaQ16, PxParameters p) {
    const uint32_t entry = g_incident[i * g_incidentPerBody + e];
    const bool isA = (entry & INCIDENT_IS_A) != 0;
    const uint32_t index = ManifoldIndex(g_currentHalf, entry & ~INCIDENT_IS_A);
    PxBodySystem contribution = (PxBodySystem)0;
    if (k >= g_manifolds[index].count)
        return contribution;

    const uint32_t partner = isA ? g_manifolds[index].bodyB : g_manifolds[index].bodyA;
    const PxVec3 partnerLinear = g_bodies[partner].deltaLinear;
    const PxVec3 partnerAngular = g_bodies[partner].deltaAngular;
    const PxVec3 linearA = PxSelect(isA, body.deltaLinear, partnerLinear);
    const PxVec3 angularA = PxSelect(isA, body.deltaAngular, partnerAngular);
    const PxVec3 linearB = PxSelect(isA, partnerLinear, body.deltaLinear);
    const PxVec3 angularB = PxSelect(isA, partnerAngular, body.deltaAngular);

    return PxAddPointRows(contribution, g_points[PointIndex(index, k)], g_manifolds[index].frictionQ16,
                          (int64_t)g_manifolds[index].rollingQ16, isA, alphaQ16, p.gapSlop, linearA, angularA, linearB,
                          angularB);
}

// 物 i のジョイントの一覧の e 番目のジョイントの行 r(切れた・世界にいないジョイントは 0)
static const uint32_t SOLVE_JOINT_LANES = 8;  // ジョイント 1 つに 8 スレッド(行 6 本 + 空き 2)
static const uint32_t SOLVE_GROUP_JOINTS = SOLVE_GROUP_THREADS / SOLVE_JOINT_LANES;

PxBodySystem JointRowContribution(uint32_t i, PxBody body, uint32_t e, uint32_t r, int64_t alphaQ16) {
    const uint32_t entry = JointListEntry(i, e);
    const uint32_t joint = entry & ~INCIDENT_IS_A;
    const bool isA = (entry & INCIDENT_IS_A) != 0;
    PxBodySystem contribution = (PxBodySystem)0;
    if (!IsJointLive(joint))
        return contribution;

    const uint32_t partner = JointPartnerOf(entry);
    const PxVec3 partnerLinear = g_bodies[partner].deltaLinear;
    const PxVec3 partnerAngular = g_bodies[partner].deltaAngular;
    const PxVec3 linearA = PxSelect(isA, body.deltaLinear, partnerLinear);
    const PxVec3 angularA = PxSelect(isA, body.deltaAngular, partnerAngular);
    const PxVec3 linearB = PxSelect(isA, partnerLinear, body.deltaLinear);
    const PxVec3 angularB = PxSelect(isA, partnerAngular, body.deltaAngular);

    // 行 r を決まった添字で選ぶ(動的な添字で読むと DXC がジョイントの行を局所の配列に写す = alloca。T-0397)
    PxRow row = g_joints[joint].rows[0];
    int64_t stiffness = g_joints[joint].stiffness[0];
    int64_t startError = g_joints[joint].startError[0];
    FX_UNROLL
    for (uint32_t k = 1; k < PX_JOINT_ROWS; ++k) {
        if (k != r)
            continue;

        row = g_joints[joint].rows[k];
        stiffness = g_joints[joint].stiffness[k];
        startError = g_joints[joint].startError[k];
    }

    return PxAddJointRow(contribution, row, stiffness, startError, isA, alphaQ16, linearA, angularA, linearB, angularB);
}

// 1 つの値をグループの和に足す: ウェーブで足して代表が足す(グループは 64 スレッドなので、ウェーブが 2 つのグループにまたがることはない)
void AddToSum(uint32_t word, int64_t value) {
    const uint64_t sum = WaveActiveSum((uint64_t)value);
    if (WaveIsFirstLane())
        InterlockedAdd(g_systemSum[word], sum);
}

void AddToGroupSum(PxBodySystem system) {
    for (uint32_t v = 0; v < 36; ++v)
        AddToSum(v, system.lhs.m[v]);

    for (uint32_t v = 0; v < 6; ++v)
        AddToSum(36 + v, system.rhs.v[v]);
}

// --- グループの 6×6 の和(共有メモリ)を解く ---
// ウェーブで解けるのは、ウェーブが 32 レーン以上でグループの幅(SOLVE_GROUP_THREADS)以下のとき。そのときグループの先頭のウェーブの
// レーンの番号 = グループの中の番号(1 次元のグループのスレッドは順にウェーブに入る)
bool CanSolveInWave() {
    const uint32_t width = WaveGetLaneCount();
    return width >= SOLVE6_MIN_WAVE && width <= SOLVE_GROUP_THREADS;
}

// グループの先頭のウェーブの全部のレーンが呼ぶ
PxSolveResult SolveGroupSystemInWave(uint32_t lane) {
    const Solve6Element element = MakeSolve6Element(lane);
    const uint32_t word = element.lower ? element.row * 6 + element.column : 36 + element.row;
    const int64_t value = lane < SOLVE6_USED_LANES ? (int64_t)g_systemSum[word] : 0;

    return SolveSymmetric6InWave(element, value, PX_SOLVE_GAIN_SHIFT);
}

PxMat6 LoadGroupMatrix() {
    PxMat6 matrix;
    for (uint32_t v = 0; v < 36; ++v)
        matrix.m[v] = (int64_t)g_systemSum[v];

    return matrix;
}

PxVec6 LoadGroupRhs() {
    PxVec6 rhs;
    for (uint32_t v = 0; v < 6; ++v)
        rhs.v[v] = (int64_t)g_systemSum[36 + v];

    return rhs;
}

// 物 i を 1 グループ(SOLVE_GROUP_THREADS 本のスレッド。lane はグループの中の番号)で解く。グループの全部のスレッドが呼ぶ
// (中でグループのバリアを使う)
void SolveBodyInGroup(uint32_t i, uint32_t lane) {
    if (lane < SOLVE_SYSTEM_WORDS)
        g_systemSum[lane] = 0;

    GroupMemoryBarrierWithGroupSync();

    // --- 点ごとの寄与: スレッド lane は組 base + lane / 8 の点 lane % 8 ---
    // 慣性の項はスレッド 0 が和に入れる(2^64 を法とする和なので、和の後に足す CPU と同じ値)
    const PxParameters p = g_parameters[0];
    const int64_t alphaQ16 = (int64_t)g_alphaQ16;
    const PxBody body = g_bodies[i];
    PxBodySystem local = (PxBodySystem)0;
    if (lane == 0)
        local = PxBeginSystemOf(body);

    const uint32_t count = IncidentCount(i);
    for (uint32_t base = 0; base < count; base += SOLVE_GROUP_MANIFOLDS) {
        const uint32_t e = base + lane / PX_MANIFOLD_POINTS;
        if (e >= count)
            continue;

        const PxBodySystem contribution = PointContribution(i, body, e, lane % PX_MANIFOLD_POINTS, alphaQ16, p);
        FX_UNROLL
        for (uint32_t v = 0; v < 36; ++v)
            local.lhs.m[v] += contribution.lhs.m[v];

        FX_UNROLL
        for (uint32_t v = 0; v < 6; ++v)
            local.rhs.v[v] += contribution.rhs.v[v];
    }

    // --- ジョイントの行: スレッド lane はジョイント base + lane / 8 の行 lane % 8(T-1556)---
    const uint32_t jointCount = JointListCount(i);
    for (uint32_t base = 0; base < jointCount; base += SOLVE_GROUP_JOINTS) {
        const uint32_t e = base + lane / SOLVE_JOINT_LANES;
        const uint32_t r = lane % SOLVE_JOINT_LANES;
        if (e >= jointCount || r >= PX_JOINT_ROWS)
            continue;

        const PxBodySystem contribution = JointRowContribution(i, body, e, r, alphaQ16);
        FX_UNROLL
        for (uint32_t v = 0; v < 36; ++v)
            local.lhs.m[v] += contribution.lhs.m[v];

        FX_UNROLL
        for (uint32_t v = 0; v < 6; ++v)
            local.rhs.v[v] += contribution.rhs.v[v];
    }

    AddToGroupSum(local);
    GroupMemoryBarrierWithGroupSync();

    // --- 和を解く: ウェーブで解けるならグループの先頭のウェーブで(T-0095)、解けなければスレッド 0 だけで ---
    const bool inWave = CanSolveInWave();
    if (inWave ? lane >= WaveGetLaneCount() : lane != 0)
        return;

    PxSolveResult solved;
    if (inWave)
        solved = SolveGroupSystemInWave(lane);
    else
        solved = PxSolveSymmetric6(LoadGroupMatrix(), LoadGroupRhs(), PX_SOLVE_GAIN_SHIFT);

    if (lane != 0)
        return;

    if (!solved.ok)
        g_stats.InterlockedAdd(STATS_SOLVE_FAILURES, 1);

    const PxBody updated = PxApplySolution(g_bodies[i], solved.x);
    g_bodies[i].deltaLinear = updated.deltaLinear;
    g_bodies[i].deltaAngular = updated.deltaAngular;
}

// --- 組ごと・物ごとの手順 -------------------------------------------------------------------------
// 反復の途中の探し直し。PxRecollideManifold と同じ手順を、組(3 KB)を局所に写さずにバッファの上で(T-0098: 局所に写す形は、
// 別のキューの仕事が割り込むと結果が変わった。gpu_probe_physics_test の雑音つきの実行)
void RecollideSlot(uint32_t slot) {
    const uint32_t index = ManifoldIndex(g_currentHalf, slot);
    const ManifoldHeader header = g_manifolds[index];
    const PxBody bodyA = g_bodies[header.bodyA];
    const PxBody bodyB = g_bodies[header.bodyB];
    const PxParameters p = g_parameters[0];
    if (PxStepMotion(bodyA) + PxStepMotion(bodyB) <= p.recollideMinMotion)
        return;

    // 丸めた凸の組は、先に ConvexRecollide(sim/physics_convex.hlsl)が同じ推定の姿勢で g_geometry に書いた当たり(T-1591)
    const PxBox shapeA = PxEstimatedShape(bodyA);
    const PxBox shapeB = PxEstimatedShape(bodyB);
    PxContactGeometry geometry;
    if (UsesConvexPair(bodyA, bodyB))
        geometry = g_geometry[slot];
    else
        geometry = PxCollideBoxes(shapeA, shapeB, p.collisionMargin);

    uint32_t count = header.count;
    for (uint32_t k = 0; k < geometry.count && count < PX_MANIFOLD_POINTS; ++k) {
        bool known = false;
        for (uint32_t j = 0; j < count; ++j)
            known = known || g_points[PointIndex(index, j)].feature == geometry.points[k].feature;

        if (known)
            continue;

        const PxContactPoint contactPoint = PxMakeContactPoint(geometry.points[k], geometry.normal, shapeA, shapeB,
                                                               header.minPenalty);
        g_points[PointIndex(index, count)] = PxLinearizePoint(contactPoint, bodyA, bodyB);
        count += 1;
    }

    if (count == header.count)
        return;

    g_manifolds[index].count = count;
    g_stats.InterlockedAdd(STATS_CONTACT_COUNT, count - header.count);
}

// λ と硬さの更新
void UpdateDualsSlot(uint32_t slot, int64_t alphaQ16) {
    const PxParameters p = g_parameters[0];
    const uint32_t index = ManifoldIndex(g_currentHalf, slot);
    const uint32_t a = g_manifolds[index].bodyA;
    const uint32_t b = g_manifolds[index].bodyB;
    const PxVec3 linearA = g_bodies[a].deltaLinear;
    const PxVec3 angularA = g_bodies[a].deltaAngular;
    const PxVec3 linearB = g_bodies[b].deltaLinear;
    const PxVec3 angularB = g_bodies[b].deltaAngular;
    const int64_t frictionQ16 = g_manifolds[index].frictionQ16;
    const int64_t rollingQ16 = (int64_t)g_manifolds[index].rollingQ16;
    const int64_t beta = g_manifolds[index].beta;
    const int64_t maxPenalty = g_manifolds[index].maxPenalty;
    const uint32_t count = g_manifolds[index].count;
    for (uint32_t k = 0; k < count; ++k) {
        g_points[PointIndex(index, k)] = PxUpdatePointDuals(g_points[PointIndex(index, k)], frictionQ16, rollingQ16,
                                                            beta, maxPenalty, alphaQ16, p, linearA, angularA, linearB,
                                                            angularB);
    }
}

// ジョイントの λ と硬さの更新と最後の力(行ごとにバッファの上で。ジョイント〔888 B〕を局所に写さない)
void UpdateJointDualsOf(uint32_t joint, int64_t alphaQ16) {
    const uint32_t a = g_joints[joint].bodyA;
    const uint32_t b = g_joints[joint].bodyB;
    const PxVec3 linearA = g_bodies[a].deltaLinear;
    const PxVec3 angularA = g_bodies[a].deltaAngular;
    const PxVec3 linearB = g_bodies[b].deltaLinear;
    const PxVec3 angularB = g_bodies[b].deltaAngular;
    const int64_t beta = g_joints[joint].beta;
    const int64_t maxPenalty = g_joints[joint].maxPenalty;
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        g_joints[joint].rows[r] = PxUpdateJointRowDual(g_joints[joint].rows[r], g_joints[joint].stiffness[r],
                                                       g_joints[joint].startError[r], beta, maxPenalty, alphaQ16,
                                                       linearA, angularA, linearB, angularB);
        g_joints[joint].force[r] = PxJointRowLastForce(g_joints[joint].rows[r], g_joints[joint].stiffness[r],
                                                       g_joints[joint].startError[r], alphaQ16, linearA, angularA,
                                                       linearB, angularB);  // T-1570
    }
}

// --- 彩色の優先度を決める剥がし(smallest-last。PeelRound。T-1524)---
// g_colors の [2N, 4N) は剥がした回の 2 組(PX_NO_COLOR = まだ残っている)、[4N, 4N + 3) は「残りの隣の数の最小」の 3 つの置き場。
// パス p(0〜PX_COLOR_PEEL_ROUNDS)は組 p % 2 を読んで (p + 1) % 2 に書き、最小を置き場 p % 3 から読んで (p + 1) % 3 へ集め、(p + 2) % 3 を空にする。
// パス 0 は数えるだけ。パス p ≥ 1 が回 p - 1 を剥がす(PhysicsWorld::PeelBodies と同じ)
static const int32_t PEEL_NO_DEGREE = 0x7fffffff;

uint32_t PeelBase(uint32_t peelSet) {
    return (2 + peelSet) * g_bodyCount;
}

uint32_t PeelMinSlot(uint32_t slot) {
    return 4 * g_bodyCount + slot;
}

// 剥がし終わった回(彩色が読む。最後のパス PX_COLOR_PEEL_ROUNDS が書いた組)
int32_t FinalPeelRound(uint32_t i) {
    return g_colors[PeelBase((uint32_t)(PX_COLOR_PEEL_ROUNDS + 1) % 2) + i];
}

// 剥がす相手になる物(動いていて、今の刻みに居る)
bool IsPeelCandidate(uint32_t i, uint32_t inBase) {
    const PxBody body = g_bodies[i];
    return PxIsDynamic(body) && body.active != 0 && g_colors[inBase + i] < 0;
}

// まだ残っている動く隣の数(隣の数え方は IsLocalMaximum と同じ)
int32_t RemainingDegree(uint32_t i, uint32_t inBase) {
    int32_t degree = 0;
    const uint32_t count = NeighborCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t j = NeighborOf(i, e);
        if (j == NO_NEIGHBOR)
            continue;

        if (g_bodies[j].massMilligrams != 0 && g_colors[inBase + j] < 0)
            degree += 1;
    }

    return degree;
}

bool PeelsInPass(uint32_t i, uint32_t inBase, uint32_t pass, int32_t minDegree) {
    return pass > 0 && IsPeelCandidate(i, inBase) && RemainingDegree(i, inBase) <= minDegree;
}

// 剥がしの 1 パスの物 i: 剥がした回を次の組に書き、まだ残るなら「このパスの後の残りの隣の数」を最小へ集める
void PeelBody(uint32_t i, uint32_t pass) {
    const uint32_t inBase = PeelBase(pass % 2);
    if (i == 0)
        g_colors[PeelMinSlot((pass + 2) % 3)] = PEEL_NO_DEGREE;  // 次のパスが集める置き場

    const int32_t minDegree = g_colors[PeelMinSlot(pass % 3)];
    const bool peels = PeelsInPass(i, inBase, pass, minDegree);
    g_colors[PeelBase((pass + 1) % 2) + i] = peels ? (int32_t)pass - 1 : g_colors[inBase + i];
    if (peels || !IsPeelCandidate(i, inBase))
        return;

    int32_t degree = 0;
    const uint32_t count = NeighborCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t j = NeighborOf(i, e);
        if (j == NO_NEIGHBOR)
            continue;

        if (g_bodies[j].massMilligrams != 0 && g_colors[inBase + j] < 0 && !PeelsInPass(j, inBase, pass, minDegree))
            degree += 1;
    }

    InterlockedMin(g_colors[PeelMinSlot((pass + 1) % 3)], degree);
}

// --- 彩色の部品(Jones-Plassmann。ColorRound)---
// まだ色の無い動く物のうち、色の無い隣のどれよりも優先度が高い物に、隣が使っていない一番小さい色を付ける。
// inBase は前の回の色の組(g_colors の先頭からの位置)
bool IsLocalMaximum(uint32_t i, uint32_t inBase) {
    const int32_t peelI = FinalPeelRound(i);
    const uint32_t count = NeighborCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t j = NeighborOf(i, e);
        if (j == NO_NEIGHBOR || g_bodies[j].massMilligrams == 0)
            continue;

        if (g_colors[inBase + j] < 0 && !PxColorPriorityBelow(j, FinalPeelRound(j), i, peelI))
            return false;
    }

    return true;
}

bool IsColorUsedByNeighbor(uint32_t i, uint32_t inBase, int32_t color) {
    const uint32_t count = NeighborCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t j = NeighborOf(i, e);
        if (j == NO_NEIGHBOR)
            continue;

        if (g_bodies[j].massMilligrams != 0 && g_colors[inBase + j] == color)
            return true;
    }

    return false;
}

// 彩色の 1 回の物 i の色(前の回の色の組 inBase から読む)
int32_t NextColor(uint32_t i, uint32_t inBase) {
    int32_t color = g_colors[inBase + i];
    const PxBody body = g_bodies[i];
    if (color >= 0 || !PxIsDynamic(body) || body.active == 0 || !IsLocalMaximum(i, inBase))
        return color;

    color = 0;
    while (IsColorUsedByNeighbor(i, inBase, color))
        color += 1;

    return color;
}

#endif  // BICAMERAL_PHYSICS_BINDINGS_HLSLI
