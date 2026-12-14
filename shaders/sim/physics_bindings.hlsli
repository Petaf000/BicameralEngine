// physics_bindings.hlsli — 物理の 1 刻みのシェーダー(physics_step.hlsl の Compute と physics_graph.hlsl の Work Graph)が共有する
// バッファの結び方・ルート定数・組の置き場所の部品。ルート署名は engine/src/sim/gpu_physics.cpp の ROOT_LAYOUT と同じ順。
// Work Graph のノードも同じグローバルのルート署名で動く(ノードごとのローカルのルート署名は使わない)。
//
// 組の置き場所: 組は池(枠 pairCapacity 個)に、持ち主の番号の順・持ち主の中は相手の番号の昇順で入る
// (持ち主 = 片方が動かない物なら動く方、それ以外は OwnsDynamicPair)。持ち主ごとに数える → 前の和で始まり → 埋める(T-1637・ADR-0649)
// ので、持ち主 1 つの組の数に上限は無く、池の全体の数だけがある。
// 枠は 2 組あり(currentHalf が今の小刻み、もう片方が前の小刻み)、前の小刻みの同じ組から引き継ぐ。点が 0 の枠は「組が無い」。
// 動く物は、自分が入っている組の枠の一覧(incident)を持つ。並びは原子的な加算の順で決まらないが、読む側(6×6 の和・彩色の隣)は順番に依存しない。
// 池・一覧・色が足りなかったら統計の overflow に印を付ける(テストが落とす)。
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
// u1 組の見出し [2][pairCapacity] / u2 持ち主の組の始まり [2][bodyCount + 1] + 組の池のパスの間接の引数(T-1637)/
// u3 枠の相手と持ち主の番号(今の小刻み)[2][pairCapacity] + 広域の選別の格子 / u4 物の組の一覧(枠の番号 | 物が A なら INCIDENT_IS_A)[bodyCount × incidentPerBody] /
// u5 一覧の数 [bodyCount] / u6 β の「触れている質量」(mg)[bodyCount] / u7 彩色の回ごとの色(交互に読み書き)[2][bodyCount] /
// u8 統計(GpuPhysicsStats)/ u9 組の点 [2][pairCapacity][PX_MANIFOLD_POINTS] /
// u10 枠の接触の幾何(Work Graph の NarrowphaseNode → Compute の BuildManifolds。T-0092。丸めた凸の組は physics_convex.hlsl が書く。T-1591)[pairCapacity] /
// u11 色ごとの Work Graph の GPU の入力(D3D12_NODE_GPU_INPUT × PX_GPU_MAX_COLORS)/ u12 色ごとの物の一覧 [PX_GPU_MAX_COLORS][bodyCount] /
// u13 色ごとの「その色の物がいる」(uint64 × PX_GPU_MAX_COLORS。色ごとの解の述語。T-0094)/
// u14 熱の入口 [substeps][pairCapacity][PX_MANIFOLD_POINTS](PxHeatEntry。T-0542)/
// u15 熱の帳簿(PxHeatLedger 32 バイト + 刻みの中の和 HEAT_SUM_*)/
// u16 ジョイント [max(1, jointCount)](PxJoint。T-1556)/
// u17 物ごとのジョイントの一覧(詰めた一覧: 始まり n + 1・書いた数 n・中身。ジョイントの番号 | 物が A なら INCIDENT_IS_A。動く物だけ。T-1602)/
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
    uint32_t g_pairCapacity;  // 組の池の枠の数(全体。持ち主ごとの上限は無い。T-1637)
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
// 色ごとの間接の Dispatch の引数(x = その色の物の数・y = z = 1。GpuPhysicsSolver::ComputeList。T-1627)。GPU の入力の後ろに置く
static const uint32_t COLOR_DISPATCH_ARGS_OFFSET = PX_GPU_MAX_COLORS * COLOR_INPUT_BYTES;
static const uint32_t COLOR_DISPATCH_ARGS_BYTES = 12;

// --- 統計の並び(GpuPhysicsStats)---
static const uint32_t STATS_MAX_PENETRATION = 0;  // uint64
static const uint32_t STATS_CONTACT_COUNT = 8;
static const uint32_t STATS_COLOR_COUNT = 12;
static const uint32_t STATS_SOLVE_FAILURES = 16;
static const uint32_t STATS_OVERFLOW = 20;
static const uint32_t STATS_PAIRS_NEEDED = 24;     // 小刻みの組の数(池の全体)の最大。池より多ければあふれ(T-1637)
static const uint32_t STATS_INCIDENT_NEEDED = 28;  // あふれた物が要った組の一覧の数の最大(あふれなければ 0。T-1602)

// --- overflow の印 ---
static const uint32_t OVERFLOW_SLOTS = 1;      // 組の池が足りない(T-1637 から池の全体の数)
static const uint32_t OVERFLOW_INCIDENT = 2;   // 物の組の一覧が足りない
static const uint32_t OVERFLOW_UNCOLORED = 4;  // 彩色の回数が足りない(塗れなかった物がある)
static const uint32_t OVERFLOW_COLORS = 8;     // 色の数が PX_GPU_MAX_COLORS を超えた
static const uint32_t
    OVERFLOW_JOINTS = 16;  // 物のジョイントの一覧が CPU の数えと合わない(T-1602 から詰めた一覧なので起きない)

static const uint32_t INCIDENT_IS_A = 0x80000000u;

// --- 小さな部品 -------------------------------------------------------------------------------
uint32_t ManifoldIndex(uint32_t manifoldHalf, uint32_t slot) {
    return manifoldHalf * g_pairCapacity + slot;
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

// --- 組の池(T-1637・ADR-0649。広域の選別の格子〔GridCount・GridScan・GridFill〕と同じ「数える → 前の和 → 埋める」)---
// u2: 小刻みの組ごとに持ち主の始まり [2][bodyCount + 1](最後 = その小刻みの組の数。Broadphase が数を書き、PairScan が始まりに直す)。
//     池より多い時は始まりを池の大きさで切る(後ろの持ち主の組が落ちる。overflow の印)。その後ろに組の池のパスの間接の引数(PAIR_ARGS_*)。
// u3: [0, pairCapacity) 枠の相手 / [pairCapacity, 2 × pairCapacity) 枠の持ち主(PairFill が書く)/ その後ろに広域の選別の格子・
//     数える回の控え(物 × PAIR_SCRATCH_PER_BODY。physics_step.hlsl)
uint32_t PairStartIndex(uint32_t manifoldHalf, uint32_t owner) {
    return manifoldHalf * (g_bodyCount + 1) + owner;
}

uint32_t PairStart(uint32_t manifoldHalf, uint32_t owner) {
    return min(g_slotCounts[PairStartIndex(manifoldHalf, owner)], g_pairCapacity);
}

uint32_t PairsUsed(uint32_t manifoldHalf) {  // その小刻みの組の数(池の大きさまで)
    return PairStart(manifoldHalf, g_bodyCount);
}

uint32_t PairOther(uint32_t slot) {
    return g_candidates[slot];
}

uint32_t PairOwner(uint32_t slot) {
    return g_candidates[g_pairCapacity + slot];
}

// 組の池のパスの間接の Dispatch の引数(u2 の始まりの後ろ。PairScan が書き、gpu_physics.cpp が引数のバッファへ写す)
// 組ごとのパス(Narrowphase・BuildManifolds・PrepareManifolds・Recollide・UpdateDuals)の 1 グループのスレッド数。池は詰まっているので
// 64 だとグループが少なく(1000 個の山で組 約 3800 = 60 グループ)SM に散らない(UpdateDuals が 1 回 34 → 41 µs。T-1637)
static const uint32_t PAIR_GROUP_THREADS = 16;
static const uint32_t PAIR_ARGS_SLOTS = 0;   // 組ごと(PAIR_GROUP_THREADS のグループ)
static const uint32_t PAIR_ARGS_JOINTS = 3;  // 組ごと + 後ろにジョイントごと
static const uint32_t PAIR_ARGS_CONVEX = 6;  // 組 1 つ = 1 グループ(x を CONVEX_GRID_WIDTH で折り返す)
static const uint32_t PAIR_ARGS_WORDS = 9;
static const uint32_t PAIR_CONVEX_GRID_WIDTH = 1024;  // physics_convex.hlsl の CONVEX_GRID_WIDTH

uint32_t PairArgsIndex(uint32_t word) {
    return 2 * (g_bodyCount + 1) + word;
}

// 今の小刻みの、点がある組の枠か
bool IsLiveSlot(uint32_t slot) {
    if (slot >= PairsUsed(g_currentHalf))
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
    return (substep * g_pairCapacity + slot) * PX_MANIFOLD_POINTS + k;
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

// 前の小刻みの同じ組(前の小刻みの持ち主の始まりから終わりまでを探す。無ければ count = 0)
GpuPreviousManifold FindPrevious(uint32_t owner, uint32_t a, uint32_t b) {
    const uint32_t previousHalf = 1 - g_currentHalf;
    const uint32_t end = PairStart(previousHalf, owner + 1);
    GpuPreviousManifold previous;
    previous.index = 0;
    previous.count = 0;
    for (uint32_t slot = PairStart(previousHalf, owner); slot < end; ++slot) {
        const uint32_t index = ManifoldIndex(previousHalf, slot);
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
        g_stats.InterlockedMax(STATS_INCIDENT_NEEDED, position + 1);  // あふれた時だけ(普段は原子的な操作を足さない)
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

// --- ジョイントの一覧(T-1556。T-1602 で物ごとの固定の数〔8〕をやめ、詰めた一覧〔CSR〕にした)---
// u17 の並び: [0, n] 物ごとの一覧の始まり(n + 1 個。CPU が作った時に数えて 1 度だけ写す = 変わらない)/
// [n + 1, 2n] 物ごとの書いた数(Initialize が 0 に)/ [2n + 1, ...) 一覧の中身(ジョイントの番号 | 物が A なら INCIDENT_IS_A)。
// 中身は初め(BuildJointLists)に 1 回だけ作る。切れたジョイントも残し、読む側が飛ばす(IsJointLive・IsJoinedPair)。
// 始まりは場面のジョイントから数えるので一覧はあふれない(物 1 つに何本つないでもよい)
static const uint32_t NO_NEIGHBOR = 0xFFFFFFFFu;

uint32_t JointListStart(uint32_t body) {
    return g_jointLists[body];
}

uint32_t JointListCount(uint32_t body) {
    return g_jointLists[body + 1] - g_jointLists[body];
}

uint32_t JointListEntry(uint32_t body, uint32_t e) {
    return g_jointLists[2 * g_bodyCount + 1 + JointListStart(body) + e];
}

void AddJointListEntry(uint32_t body, uint32_t entry) {
    uint32_t position = 0;
    InterlockedAdd(g_jointLists[g_bodyCount + 1 + body], 1, position);
    if (position >= JointListCount(body)) {  // CPU の数えと合わない(起きない。起きたら印)
        Flag(OVERFLOW_JOINTS);
        return;
    }

    g_jointLists[2 * g_bodyCount + 1 + JointListStart(body) + position] = entry;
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
// いつも小さい方にすると、番号の小さい物が山の下で近い相手を全部持つ(T-1637 の前は持ち主ごとの枠があふれた)。
// 偶奇で分けると 1 物の持つ組がおよそ半分になる(PairFill の 1 スレッドの仕事が揃う)。組の見出しの bodyA・bodyB は持ち主によらず番号の小さい方・大きい方
bool OwnsDynamicPair(uint32_t i, uint32_t j) {
    return ((i ^ j) & 1) == 0 ? i < j : i > j;
}

// --- 広域の選別の格子(T-1627・ADR-0635)---------------------------------------------------------------
// 総当たり(持ち主ごとに全部の物を回す = n²)の代わりに、物を一様な格子のハッシュに入れて、近くの格子の物だけを調べる。
// 物の箱(速さで広げた外接球を覆う箱。GridReach)が重ならない組は PxPairMargin が必ず -1 を返すので、箱の重なる組だけを
// 総当たりと同じ判定(IsCandidatePair)にかけ、番号の昇順に枠へ入れる = 枠の中身・数・あふれの印は総当たりと同じ(CPU とビット一致)。
// 置き場は g_candidates(u3)の枠の後ろ(ルート署名が 64 語に近いのでバッファを足さない):
//   見出し 4 語・ハッシュの箱の数(GridBucketCount)・箱の始まり(+1)・物ごとの 10 語・入口(物 × 8)・大きい物の一覧(物)。
// 格子と箱は 32bit の粗い単位(2^-12 m = 位置 >> GRID_COARSE_SHIFT。±500 km まで)で持つ(64bit の引き算と比べを並べないため。CLAUDE.md §4)。
// 格子の 1 辺 = 動く物の箱の半分の幅の最大 × 2(GridMeasure。動く物は各軸 2 格子に収まる)。ただし半径から決めた範囲に収める:
// 速すぎる物・大きい動かない物(1 軸で 3 格子以上にかかる)は「大きい物」の一覧へ入れ、持ち主なら総当たり、相手なら一覧を全部見る。
static const uint32_t GRID_HEADER_WORDS = 4;
static const uint32_t GRID_HEADER_READY = 0;       // 1 = この小刻みの格子ができている(GridClear が書く)
static const uint32_t GRID_HEADER_MAX_RADIUS = 1;  // 動く物の外接球の半径の最大(粗い単位。GridPrepare)
static const uint32_t GRID_HEADER_BIG_COUNT = 2;   // 大きい物の数
static const uint32_t GRID_HEADER_MAX_REACH = 3;   // この小刻みの動く物の箱の半分の幅の最大(粗い単位。GridMeasure)
static const uint32_t GRID_BODY_WORDS = 10;        // 物ごと: 格子の下の隅 3・印 1・箱の下 3・箱の上 3
static const uint32_t GRID_BODY_CELL = 0;
static const uint32_t GRID_BODY_INFO = 3;
static const uint32_t GRID_BODY_BOX_LOW = 4;
static const uint32_t GRID_BODY_BOX_HIGH = 7;
static const uint32_t GRID_CELLS_PER_BODY = 8;  // 各軸 2 格子まで
static const uint32_t GRID_INFO_SPAN_MASK = 7;  // 軸ごとに 2 格子目にかかるか(x・y・z の順のビット)
static const uint32_t GRID_INFO_IN_GRID = 8;
static const uint32_t GRID_INFO_BIG = 16;
static const uint32_t GRID_SCAN_THREADS = 1024;  // GridScan の 1 グループ(physics_step.hlsl)
static const uint32_t GRID_COARSE_SHIFT = 8;     // 粗い単位 = 2^-20 m × 2^8
static const uint32_t GRID_COARSE_MAX = 0x3FFFFFFFu;
static const int64_t GRID_REACH_SLACK = 64;      // 整数の平方根と割り算の切り捨てを覆う余り(2^-20 m)
static const uint32_t GRID_CELL_MIN_EXTRA = 16;  // 格子の 1 辺の下限 = 半径の最大 × 2 + これ(粗い単位)
static const uint32_t GRID_CELL_MAX_FACTOR = 4;  // 格子の 1 辺の上限 = 下限 × これ(これより速い物は大きい物)

// ハッシュの箱の数: 物の 4 倍以上の 2 の冪(gpu_physics.cpp の GridBucketCount と同じ)
uint32_t GridBucketCount() {
    const uint32_t wanted = max(4 * g_bodyCount, 64u);
    return 1u << (firstbithigh(wanted - 1) + 1);
}

uint32_t GridHeaderIndex(uint32_t word) {
    return 2 * g_pairCapacity + word;  // 組の池の相手と持ち主の後ろ(T-1637)
}

uint32_t GridCountIndex(uint32_t bucket) {  // 数(GridScan の後は GridFill の書き込み位置)
    return GridHeaderIndex(GRID_HEADER_WORDS) + bucket;
}

uint32_t GridStartIndex(uint32_t bucket) {  // 箱の始まり(GridBucketCount + 1 個)
    return GridCountIndex(GridBucketCount()) + bucket;
}

uint32_t GridBodyIndex(uint32_t i, uint32_t word) {
    return GridStartIndex(GridBucketCount() + 1) + i * GRID_BODY_WORDS + word;
}

uint32_t GridEntryIndex(uint32_t entry) {  // 入口 = 物の番号 × 8 + 格子の番号(0〜7)
    return GridBodyIndex(g_bodyCount, 0) + entry;
}

uint32_t GridBigIndex(uint32_t k) {
    return GridEntryIndex(g_bodyCount * GRID_CELLS_PER_BODY) + k;
}

bool GridReady() {
    return g_candidates[GridHeaderIndex(GRID_HEADER_READY)] != 0;
}

// 2^-20 m の正の長さを粗い単位へ(切り上げ + 1。GRID_COARSE_MAX で止める)
uint32_t GridCoarseLength(int64_t length) {
    const uint64_t coarse = (uint64_t)length >> GRID_COARSE_SHIFT;
    return (coarse >> 30) != 0 ? GRID_COARSE_MAX : (uint32_t)coarse + 2;
}

int3 GridCoarsePosition(PxVec3 position) {
    return int3((int32_t)(position.x >> GRID_COARSE_SHIFT), (int32_t)(position.y >> GRID_COARSE_SHIFT),
                (int32_t)(position.z >> GRID_COARSE_SHIFT));
}

// 物の箱の半分の幅(2^-20 m): 2 つの物の GridReach の和は、PxPairMargin が組にする距離(半径の和 + 余裕)以上。
// 相対の速さ |va - vb| ≤ |va| + |vb|・余裕は半分ずつ・切り捨ては +2 と GRID_REACH_SLACK で覆う
int64_t GridReach(PxBody body, PxParameters p, int64_t rate) {
    const int64_t spin = FxMulShiftS64((int64_t)PxLength(body.angularVelocity), body.boundingRadius, 20);
    const int64_t speed = (int64_t)PxLength(body.velocity) + spin + 2;
    return body.boundingRadius + p.collisionMargin / 2 + speed / rate + 2 + GRID_REACH_SLACK;
}

// 格子の 1 辺(粗い単位): 動く物の箱の半分の幅の最大 × 2 を、半径の最大から決めた [下限, 下限 × 4] に収める
int32_t GridCellSize() {
    const uint32_t radius = min(g_candidates[GridHeaderIndex(GRID_HEADER_MAX_RADIUS)], GRID_COARSE_MAX / 16);
    const uint32_t lowest = 2 * radius + GRID_CELL_MIN_EXTRA;
    const uint32_t reach = min(g_candidates[GridHeaderIndex(GRID_HEADER_MAX_REACH)], GRID_COARSE_MAX / 2);
    return (int32_t)clamp(2 * reach, lowest, lowest * GRID_CELL_MAX_FACTOR);
}

// 切り下げの割り算(32bit。size > 0)
int32_t GridFloorDivide(int32_t value, int32_t size) {
    const int32_t quotient = value / size;
    return (value % size != 0 && value < 0) ? quotient - 1 : quotient;
}

int3 GridLoad3(uint32_t i, uint32_t word) {
    return int3((int32_t)g_candidates[GridBodyIndex(i, word)], (int32_t)g_candidates[GridBodyIndex(i, word + 1)],
                (int32_t)g_candidates[GridBodyIndex(i, word + 2)]);
}

void GridStore3(uint32_t i, uint32_t word, int3 value) {
    g_candidates[GridBodyIndex(i, word)] = (uint32_t)value.x;
    g_candidates[GridBodyIndex(i, word + 1)] = (uint32_t)value.y;
    g_candidates[GridBodyIndex(i, word + 2)] = (uint32_t)value.z;
}

uint32_t GridInfo(uint32_t i) {
    return g_candidates[GridBodyIndex(i, GRID_BODY_INFO)];
}

// 格子の番号 cell(0〜7)の、下の隅からのずれ。span の外なら false
bool GridCellOffset(uint32_t info, uint32_t cell, out int3 offset) {
    offset = int3((int32_t)(cell & 1), (int32_t)((cell >> 1) & 1), (int32_t)(cell >> 2));
    const uint32_t needed = cell & GRID_INFO_SPAN_MASK;
    return (needed & ~(info & GRID_INFO_SPAN_MASK)) == 0;
}

uint32_t GridHash(int3 cell) {
    const uint32_t mixed = ((uint32_t)cell.x * 73856093u) ^ ((uint32_t)cell.y * 19349663u) ^
                           ((uint32_t)cell.z * 83492791u);
    return mixed & (GridBucketCount() - 1);
}

// 2 つの物の箱(粗い単位)が重なるか
bool GridBoxesOverlap(int3 lowA, int3 highA, uint32_t j) {
    const int3 lowB = GridLoad3(j, GRID_BODY_BOX_LOW);
    const int3 highB = GridLoad3(j, GRID_BODY_BOX_HIGH);
    return all(lowA <= highB) && all(lowB <= highA);
}

// 候補 j を持ち主の枠 [base, base + limit) へ番号の昇順に入れる。埋まっていれば大きい番号の方を落とす
// (数えるだけの回は limit = 0 で何も書かない。埋める回の limit は数えた数なので、池があふれて切られた時だけ落ちる。T-1637)
uint32_t InsertCandidate(uint32_t base, uint32_t limit, uint32_t count, uint32_t j) {
    if (count == limit) {
        if (count == 0 || j > g_candidates[base + count - 1])
            return count;

        count -= 1;
    }

    uint32_t k = count;
    while (k > 0 && g_candidates[base + k - 1] > j) {
        g_candidates[base + k] = g_candidates[base + k - 1];
        k -= 1;
    }

    g_candidates[base + k] = j;
    return count + 1;
}

// 持ち主 i(動く・世界にいる)と相手 j を組にするか(総当たりと格子で共通の判定)
bool IsCandidatePair(uint32_t i, PxBody self, uint32_t j, PxParameters p, int64_t rate) {
    if (j == i)
        return false;

    const PxBody other = g_bodies[j];
    if (PxIsDynamic(other) && !OwnsDynamicPair(i, j))  // この組の持ち主は j
        return false;

    int64_t margin = 0;
    if (i < j)
        margin = PxPairMargin(self, other, p, rate);
    else
        margin = PxPairMargin(other, self, p, rate);

    return margin >= 0 && !IsJoinedPair(i, j);  // D-739: 直接ジョイントでつながった組は当たりを取らない
}

// 総当たり(格子が無いとき・持ち主が大きい物のとき)。候補の数を返す
uint32_t CollectCandidatesAll(uint32_t i, PxBody self, PxParameters p, int64_t rate, uint32_t base, uint32_t limit) {
    uint32_t count = 0;
    uint32_t needed = 0;
    for (uint32_t j = 0; j < g_bodyCount; ++j) {
        if (!IsCandidatePair(i, self, j, p, rate))
            continue;

        needed += 1;
        count = InsertCandidate(base, limit, count, j);
    }

    return needed;
}

// 格子: 自分のかかる格子の箱を回し、同じ相手を 1 度だけ見る(2 つの物の格子の範囲の重なりの下の隅の格子でだけ数える)。
// 箱が重ならない相手は判定にかけない。大きい物は一覧から。候補の数を返す
uint32_t CollectCandidatesInGrid(uint32_t i, PxBody self, PxParameters p, int64_t rate, uint32_t base, uint32_t limit) {
    const int3 low = GridLoad3(i, GRID_BODY_CELL);
    const int3 boxLow = GridLoad3(i, GRID_BODY_BOX_LOW);
    const int3 boxHigh = GridLoad3(i, GRID_BODY_BOX_HIGH);
    const uint32_t info = GridInfo(i);
    uint32_t count = 0;
    uint32_t needed = 0;
    for (uint32_t cell = 0; cell < GRID_CELLS_PER_BODY; ++cell) {
        int3 offset;
        if (!GridCellOffset(info, cell, offset))
            continue;

        const int3 here = low + offset;
        const uint32_t bucket = GridHash(here);
        const uint32_t end = g_candidates[GridStartIndex(bucket + 1)];
        for (uint32_t k = g_candidates[GridStartIndex(bucket)]; k < end; ++k) {
            const uint32_t entry = g_candidates[GridEntryIndex(k)];
            const uint32_t j = entry / GRID_CELLS_PER_BODY;
            if (j == i || !GridBoxesOverlap(boxLow, boxHigh, j))
                continue;

            int3 otherOffset;
            GridCellOffset(GridInfo(j), entry % GRID_CELLS_PER_BODY, otherOffset);
            const int3 otherLow = GridLoad3(j, GRID_BODY_CELL);
            const int3 corner = max(low, otherLow);
            if (any(otherLow + otherOffset != here) || any(corner != here))  // ハッシュの衝突・別の格子で数える組
                continue;

            if (!IsCandidatePair(i, self, j, p, rate))
                continue;

            needed += 1;
            count = InsertCandidate(base, limit, count, j);
        }
    }

    const uint32_t bigCount = g_candidates[GridHeaderIndex(GRID_HEADER_BIG_COUNT)];
    for (uint32_t k = 0; k < bigCount; ++k) {
        const uint32_t j = g_candidates[GridBigIndex(k)];
        if (!GridBoxesOverlap(boxLow, boxHigh, j) || !IsCandidatePair(i, self, j, p, rate))
            continue;

        needed += 1;
        count = InsertCandidate(base, limit, count, j);
    }

    return needed;
}

// Broadphase(physics_step.hlsl)の 1 グループのスレッド数(gpu_physics.cpp の BROADPHASE_GROUP_THREADS と同じ)
static const uint32_t BROADPHASE_GROUP_THREADS = 16;

// 持ち主 i の近い相手の数を返し、枠 [base, base + limit) へ番号の昇順に入れる(limit = 0 なら数えるだけ。T-1637:
// Broadphase が数え、PairScan が始まりを出し、PairFill が同じ判定でもう 1 度回って埋める)
uint32_t CollectCandidates(uint32_t i, uint32_t base, uint32_t limit) {
    const PxParameters p = g_parameters[0];
    const int64_t rate = PxStepRate(p);
    const PxBody self = g_bodies[i];
    if (!PxIsDynamic(self) || self.active == 0)
        return 0;

    if (GridReady() && (GridInfo(i) & GRID_INFO_IN_GRID) != 0)
        return CollectCandidatesInGrid(i, self, p, rate, base, limit);

    return CollectCandidatesAll(i, self, p, rate, base, limit);
}

// 組のどちらかが丸めた凸なら凸の式で当てる(CPU の PhysicsWorld::UsesConvex と同じ。箱どうしは前の箱の式のまま)
bool UsesConvexPair(PxBody bodyA, PxBody bodyB) {
    return bodyA.convexHull != 0 || bodyB.convexHull != 0;
}

// 枠(相手がいる)の接触の幾何。点が無ければ count = 0。丸めた凸の組は、先に ConvexNarrowphase(sim/physics_convex.hlsl)が
// g_geometry に書いた当たり(float の式はそのパスだけ。D-749・T-1591)
PxContactGeometry CollideGeometry(uint32_t slot, uint32_t other) {
    const uint32_t owner = PairOwner(slot);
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
    const uint32_t owner = PairOwner(slot);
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
// 点ごとの寄与をスレッドで並列に作り、32 レーン以上のウェーブの GPU では 1 ウェーブの中だけで足して解く(共有メモリ・原子的な操作・
// バリアなし。T-1628)。狭いウェーブの GPU(WARP など)は共有メモリで足して 1 スレッドが解く。
// グループは 32 スレッド(T-1628・ADR-0646: 64 の時は 1 物 2 ウェーブで、1 色 250 物が SM に載り切らず 2 巡していた。
// 32 にして同時に載る物を倍にした。1 回に見る組は 8 → 4 になる)。
static const uint32_t SOLVE_GROUP_THREADS = 32;
static const uint32_t SOLVE_SYSTEM_WORDS = 42;                                           // 6×6 + 6
static const uint32_t SOLVE_GROUP_MANIFOLDS = SOLVE_GROUP_THREADS / PX_MANIFOLD_POINTS;  // 1 回にまとめて見る組の数

groupshared uint64_t g_systemSum[SOLVE_SYSTEM_WORDS];  // 狭いウェーブの GPU だけが使う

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

// --- 点の行を 1 行ずつレーンに配る(T-1659・ADR-0656)---
// 1 色の時間はウェーブの命令の数で決まる(T-1628: 物の数に比例)。組の点 1 つを 1 レーンにすると、組の 8 枠のうち使う点は 3 前後で残りのレーンは
// 空回りし、使うレーンも 3 行(法線・接線 2 本)の 128bit の積を順に行う。組 × 点 × 行を通し番号でレーンに配ると 1 レーンの仕事は 1 行になる。
// 足し算は 2^64 を法とするので、足す順が変わっても和は同じ(PxAddPointRows を点ごとに足す形と同じ値)

// 組の点 1 つの行の数(転がりの抵抗のある組は 5 行。転がりの行を使わない点は AddPointRow が何も足さない = PxUsesRow)
uint32_t PointRowsOf(uint32_t rollingQ16) {
    return rollingQ16 != 0 ? PX_POINT_ROWS : PX_FIRST_ROLLING_ROW;
}

// 点の行 r を読む(行を決まった添字で選ぶ。動的な添字で読むと局所の配列〔alloca〕になりうる。JointRowContribution と同じ形。T-0397)
PxRow LoadPointRow(uint32_t pointIndex, uint32_t r) {
    PxRow row = g_points[pointIndex].rows[0];
    FX_UNROLL
    for (uint32_t k = 1; k < PX_POINT_ROWS; ++k) {
        if (k != r)
            continue;

        row = g_points[pointIndex].rows[k];
    }

    return row;
}

// 物の組の一覧の entry の組の、点 k の行 r を system に足す(PxAddPointRows の行 r の 1 回と同じ式)
PxBodySystem AddPointRow(PxBodySystem system, PxBody body, uint32_t entry, uint32_t k, uint32_t r, int64_t alphaQ16,
                         PxParameters p) {
    const bool isA = (entry & INCIDENT_IS_A) != 0;
    const uint32_t index = ManifoldIndex(g_currentHalf, entry & ~INCIDENT_IS_A);
    const uint32_t pointIndex = PointIndex(index, k);
    const int64_t rollingQ16 = (int64_t)g_manifolds[index].rollingQ16;
    if (!PxUsesRow(r, rollingQ16, g_points[pointIndex].feature))
        return system;

    // 上下限は点の法線の λ から(PxFrictionBound に法線の行だけ入れた点を渡す)
    PxContactPoint normalOnly = (PxContactPoint)0;
    normalOnly.rows[0].lambda = g_points[pointIndex].rows[0].lambda;
    const int64_t frictionBound = PxFrictionBound(normalOnly, g_manifolds[index].frictionQ16);
    const int64_t rollingBound = PxFrictionBound(normalOnly, rollingQ16);
    const PxRowBounds bounds = PxRowBoundsOf(r, frictionBound, rollingBound);

    const uint32_t partner = isA ? g_manifolds[index].bodyB : g_manifolds[index].bodyA;
    const PxVec3 partnerLinear = g_bodies[partner].deltaLinear;
    const PxVec3 partnerAngular = g_bodies[partner].deltaAngular;
    const PxVec3 linearA = PxSelect(isA, body.deltaLinear, partnerLinear);
    const PxVec3 angularA = PxSelect(isA, body.deltaAngular, partnerAngular);
    const PxVec3 linearB = PxSelect(isA, partnerLinear, body.deltaLinear);
    const PxVec3 angularB = PxSelect(isA, partnerAngular, body.deltaAngular);

    const PxRow row = LoadPointRow(pointIndex, r);
    const int64_t constraint = PxConstraintValue(row, r == 0, alphaQ16, p.gapSlop, linearA, angularA, linearB,
                                                 angularB);
    const int64_t force = PxRowForce(row, constraint, bounds.lower, bounds.upper);
    const PxVec3 direction = PxSelect(isA, PxNegate(row.direction), row.direction);

    return PxAddRow(system, direction, PxSelect(isA, row.angularA, row.angularB), row.penalty, force);
}

// 物 i の組の点の行を、ウェーブのレーンに通し番号で配って足す(グループ = 1 ウェーブの全部のレーンが呼ぶ。CanSolveInWave のときだけ)。
// 組の一覧を 32 ずつ読み、レーン l が組 l の行の数(点の数 × 行の数)を持つ。前置きの和が組の初めの通し番号。
// 通し番号 item の持ち主は、初めが item 以下の最後のレーン(二分探し 5 段。行の無い組のレーンは次のレーンと同じ初めなので選ばれない)
PxBodySystem AddPointRowsInWave(PxBodySystem system, uint32_t i, PxBody body, uint32_t lane, int64_t alphaQ16,
                                PxParameters p) {
    const uint32_t count = IncidentCount(i);
    for (uint32_t chunk = 0; chunk < count; chunk += SOLVE_GROUP_THREADS) {
        uint32_t entry = 0;
        uint32_t rows = PX_FIRST_ROLLING_ROW;
        uint32_t items = 0;
        if (chunk + lane < count) {
            entry = g_incident[i * g_incidentPerBody + chunk + lane];
            const uint32_t index = ManifoldIndex(g_currentHalf, entry & ~INCIDENT_IS_A);
            rows = PointRowsOf(g_manifolds[index].rollingQ16);
            items = g_manifolds[index].count * rows;
        }

        const uint32_t first = WavePrefixSum(items);
        const uint32_t total = WaveActiveSum(items);

        // 回しはウェーブで一様(total は全部のレーンで同じ)。WaveReadLaneAt は全部のレーンが動いている所で読む
        for (uint32_t base = 0; base < total; base += SOLVE_GROUP_THREADS) {
            const uint32_t item = base + lane;
            uint32_t owner = 0;
            FX_UNROLL
            for (uint32_t step = SOLVE_GROUP_THREADS / 2; step > 0; step >>= 1) {
                if (WaveReadLaneAt(first, owner + step) <= item)
                    owner += step;
            }

            const uint32_t ownerEntry = WaveReadLaneAt(entry, owner);
            const uint32_t ownerRows = WaveReadLaneAt(rows, owner);
            const uint32_t ownerFirst = WaveReadLaneAt(first, owner);
            if (item >= total)
                continue;

            // 行の数は 3 か 5 の決まった値で割る(変数の割り算を避ける)
            const uint32_t offset = item - ownerFirst;
            const uint32_t k = ownerRows == PX_POINT_ROWS ? offset / PX_POINT_ROWS : offset / PX_FIRST_ROLLING_ROW;
            const uint32_t r = offset - k * ownerRows;
            system = AddPointRow(system, body, ownerEntry, k, r, alphaQ16, p);
        }
    }

    return system;
}

// 狭いウェーブの GPU(WARP): スレッド lane は組 base + lane / 8 の点 lane % 8(T-1628 までの形)
PxBodySystem AddPointsInGroup(PxBodySystem system, uint32_t i, PxBody body, uint32_t lane, int64_t alphaQ16,
                              PxParameters p) {
    const uint32_t count = IncidentCount(i);
    for (uint32_t base = 0; base < count; base += SOLVE_GROUP_MANIFOLDS) {
        const uint32_t e = base + lane / PX_MANIFOLD_POINTS;
        if (e >= count)
            continue;

        const PxBodySystem contribution = PointContribution(i, body, e, lane % PX_MANIFOLD_POINTS, alphaQ16, p);
        FX_UNROLL
        for (uint32_t v = 0; v < 36; ++v)
            system.lhs.m[v] += contribution.lhs.m[v];

        FX_UNROLL
        for (uint32_t v = 0; v < 6; ++v)
            system.rhs.v[v] += contribution.rhs.v[v];
    }

    return system;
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

// 1 つの値をグループの和に足す: ウェーブで足して代表が足す(ウェーブが 2 つのグループにまたがることはない)
void AddToSum(uint32_t word, int64_t value) {
    const uint64_t sum = WaveActiveSum((uint64_t)value);
    if (WaveIsFirstLane())
        InterlockedAdd(g_systemSum[word], sum);
}

// 下三角(対角を含む)と右辺だけを足す(上三角は 0 のまま)。6×6 の解(PxSolveSymmetric6・ウェーブの解)は下三角しか読まないので解は同じで、
// 上三角の積(PxAddRow の 36 のうち 15)はどこからも読まれず、コンパイラが省く(T-1628)
void AddToGroupSum(PxBodySystem system) {
    FX_UNROLL
    for (uint32_t row = 0; row < 6; ++row) {
        FX_UNROLL
        for (uint32_t column = 0; column <= row; ++column)
            AddToSum(row * 6 + column, system.lhs.m[row * 6 + column]);
    }

    FX_UNROLL
    for (uint32_t v = 0; v < 6; ++v)
        AddToSum(36 + v, system.rhs.v[v]);
}

// --- 1 ウェーブの中で 6×6 の和を作る(T-1628)---
// 解に要る 27 語(下三角 21 語を Solve6LaneOf の順に + 右辺 6 語)を 32 語に 0 で埋め、5 段の「半分を相手のレーンへ渡して足す」
// (相手 = レーンの番号のビット 16・8・4・2・1 を反転したレーン)で畳む。終わるとレーン l は語 l の和を持つ = ウェーブの解(T-0095)の
// レーン l の要素そのもの。足し算は 2^64 を法とするので、共有メモリの原子的な加算と同じ値(順番に依存しない)。
// 語ごとに WaveActiveSum(64bit は 5 段 × 2 回の受け渡し)を 42 回並べる形より受け渡しが約 1/7。上三角は読まない(AddToGroupSum と同じ)。
// ウェーブのレーンの番号 = グループの中の番号(32 レーン以上で、1 グループ 32 スレッドは 1 ウェーブに収まる)のときだけ呼ぶ
static const uint32_t SOLVE_WAVE_WORDS = 32;

uint64_t ReduceSystemInWave(PxBodySystem system, uint32_t lane) {
    uint64_t words[SOLVE_WAVE_WORDS];
    FX_UNROLL
    for (uint32_t row = 0; row < 6; ++row) {
        FX_UNROLL
        for (uint32_t column = 0; column <= row; ++column)
            words[Solve6LaneOf(row, column)] = (uint64_t)system.lhs.m[row * 6 + column];
    }

    FX_UNROLL
    for (uint32_t v = 0; v < 6; ++v)
        words[SOLVE6_RHS_LANE + v] = (uint64_t)system.rhs.v[v];

    FX_UNROLL
    for (uint32_t v = SOLVE6_USED_LANES; v < SOLVE_WAVE_WORDS; ++v)
        words[v] = 0;

    // 段 s: 今持つ 2 × split 語のうち、レーンのビット laneBit が 1 なら後ろ半分・0 なら前半分を残し、もう半分を相手へ渡す
    FX_UNROLL
    for (uint32_t step = 0; step < 5; ++step) {
        const uint32_t split = 16u >> step;
        const uint32_t laneBit = 16u >> step;
        const bool upper = (lane & laneBit) != 0;
        FX_UNROLL
        for (uint32_t j = 0; j < split; ++j) {
            const uint64_t keep = upper ? words[j + split] : words[j];
            const uint64_t give = upper ? words[j] : words[j + split];
            words[j] = keep + WaveReadLaneAt(give, lane ^ laneBit);
        }
    }

    return words[0];
}

// --- 物の 6×6 の和を解く ---
// ウェーブで解けるのは、ウェーブが 32 レーン以上のとき。そのとき 32 スレッドのグループは 1 ウェーブに収まり、
// レーンの番号 = グループの中の番号(1 次元のグループのスレッドは順にウェーブに入る。T-1628)
bool CanSolveInWave() {
    return WaveGetLaneCount() >= SOLVE6_MIN_WAVE;
}

// 物の 6×6 をウェーブの中で足して解く(グループ = 1 ウェーブの全部のレーンが呼ぶ。T-1628)
PxSolveResult SolveSystemInWave(PxBodySystem local, uint32_t lane) {
    const uint64_t value = ReduceSystemInWave(local, lane);
    return SolveSymmetric6InWave(MakeSolve6Element(lane), (int64_t)value, PX_SOLVE_GAIN_SHIFT);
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

// 狭いウェーブの GPU: 共有メモリの原子的な加算で足し、スレッド 0 が 1 人で解く(解はスレッド 0 だけが持つ。グループの全部のスレッドが呼ぶ)
PxSolveResult SolveSystemInGroup(PxBodySystem local, uint32_t lane) {
    for (uint32_t word = lane; word < SOLVE_SYSTEM_WORDS; word += SOLVE_GROUP_THREADS)
        g_systemSum[word] = 0;

    GroupMemoryBarrierWithGroupSync();
    AddToGroupSum(local);
    GroupMemoryBarrierWithGroupSync();

    PxSolveResult solved = (PxSolveResult)0;
    if (lane == 0)
        solved = PxSolveSymmetric6(LoadGroupMatrix(), LoadGroupRhs(), PX_SOLVE_GAIN_SHIFT);

    return solved;
}

// 物 i を 1 グループ(SOLVE_GROUP_THREADS 本のスレッド。lane はグループの中の番号)で解く。グループの全部のスレッドが呼ぶ
// (狭いウェーブの GPU では中でグループのバリアを使う)
void SolveBodyInGroup(uint32_t i, uint32_t lane) {
    // --- 点の寄与: ウェーブで解けるなら行ごとにレーンへ(T-1659)、狭いウェーブは点ごと ---
    // 慣性の項はスレッド 0 が和に入れる(2^64 を法とする和なので、和の後に足す CPU と同じ値)
    const PxParameters p = g_parameters[0];
    const int64_t alphaQ16 = (int64_t)g_alphaQ16;
    const PxBody body = g_bodies[i];
    PxBodySystem local = (PxBodySystem)0;
    if (lane == 0)
        local = PxBeginSystemOf(body);

    if (CanSolveInWave())
        local = AddPointRowsInWave(local, i, body, lane, alphaQ16, p);
    else
        local = AddPointsInGroup(local, i, body, lane, alphaQ16, p);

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

    // --- 足して解く: ウェーブで解けるならウェーブの中だけで(T-0095・T-1628)、解けなければ共有メモリで足してスレッド 0 が ---
    // (WaveGetLaneCount はディスパッチ全体で同じなので、バリアのある側も分岐はグループで一様)
    PxSolveResult solved;
    if (CanSolveInWave())
        solved = SolveSystemInWave(local, lane);
    else
        solved = SolveSystemInGroup(local, lane);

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

// 組の点 k の λ と硬さの更新(UpdateDuals の 1 スレッド。点ごとに独立。T-1629)
void UpdateDualsPoint(uint32_t slot, uint32_t k, int64_t alphaQ16) {
    const uint32_t index = ManifoldIndex(g_currentHalf, slot);
    if (k >= g_manifolds[index].count)
        return;

    const PxParameters p = g_parameters[0];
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
    g_points[PointIndex(index, k)] = PxUpdatePointDuals(g_points[PointIndex(index, k)], frictionQ16, rollingQ16, beta,
                                                        maxPenalty, alphaQ16, p, linearA, angularA, linearB, angularB);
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
// g_colors の [2N, 4N) は剥がした回の 2 組(0 以上 = 剥がした回、負 = まだ残っている)、[4N, 4N + 3) は「残りの隣の数の最小」の 3 つの置き場。
// 残っている動く物の値は「-1 - このパスの後の残りの隣の数」(T-1629)。次のパスはそれを読むだけで済み、隣ごとに隣の隣を数え直さない
// (前は隣の数 × 隣の数の読み)。負はどれも「残った」(PxPeelRank)なので、彩色の読みと結果は変わらない。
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

// 残っている物の値 ⇔ 残りの隣の数(隣の数え方は IsLocalMaximum と同じ。T-1629)
int32_t PeelRemainingDegree(int32_t peelValue) {
    return -1 - peelValue;
}

int32_t PeelRemainingValue(int32_t degree) {
    return -1 - degree;
}

// パス p で剥がすか。残りの隣の数は前のパスが書いた値(パス 0 は数えるだけで剥がさないので、組 0 の初めの値は読まない)
bool PeelsInPass(uint32_t i, uint32_t inBase, uint32_t pass, int32_t minDegree) {
    return pass > 0 && IsPeelCandidate(i, inBase) && PeelRemainingDegree(g_colors[inBase + i]) <= minDegree;
}

// 剥がしの 1 パスの物 i: 剥がした回を次の組に書き、まだ残るなら「このパスの後の残りの隣の数」を次の組に書いて最小へ集める
void PeelBody(uint32_t i, uint32_t pass) {
    const uint32_t inBase = PeelBase(pass % 2);
    const uint32_t outBase = PeelBase((pass + 1) % 2);
    if (i == 0)
        g_colors[PeelMinSlot((pass + 2) % 3)] = PEEL_NO_DEGREE;  // 次のパスが集める置き場

    if (!IsPeelCandidate(i, inBase)) {
        g_colors[outBase + i] = g_colors[inBase + i];
        return;
    }

    const int32_t minDegree = g_colors[PeelMinSlot(pass % 3)];
    if (PeelsInPass(i, inBase, pass, minDegree)) {
        g_colors[outBase + i] = (int32_t)pass - 1;
        return;
    }

    int32_t degree = 0;
    const uint32_t count = NeighborCount(i);
    for (uint32_t e = 0; e < count; ++e) {
        const uint32_t j = NeighborOf(i, e);
        if (j == NO_NEIGHBOR)
            continue;

        if (g_bodies[j].massMilligrams != 0 && g_colors[inBase + j] < 0 && !PeelsInPass(j, inBase, pass, minDegree))
            degree += 1;
    }

    g_colors[outBase + i] = PeelRemainingValue(degree);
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
