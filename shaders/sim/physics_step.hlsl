// physics_step.hlsl — 整数の AVBD の 1 刻み(08 §2。T-0090)を GPU の Compute で走らせるパスの列。入口ごとに 1 つの .cso(shaders/CMakeLists.txt)。
// 手順は shaders/common/physics_step.hlsli(CPU の engine/src/sim/physics_world.cpp と共通)、呼ぶ順番と結び付けは engine/src/sim/gpu_physics.cpp。
// バッファと組の置き場所の部品は physics_bindings.hlsli(Work Graph 版の physics_graph.hlsl と共有。T-0092)。
#include "sim/physics_bindings.hlsli"

// --- 初め: 場面の物とジョイントを写し、組の枠とジョイントの一覧を空にする(スレッドは物とジョイントの多い方)---------------
[numthreads(64, 1, 1)] void Initialize(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i < PX_GPU_MAX_COLORS) {  // 色ごとの GPU の入力の変わらない欄(入口・レコードの場所と間隔)
        const uint32_t base = i * COLOR_INPUT_BYTES;
        const uint64_t records = (((uint64_t)g_colorBodiesHigh << 32) | (uint64_t)g_colorBodiesLow) +
                                 (uint64_t)i * g_bodyCount * COLOR_RECORD_STRIDE_BYTES;
        g_colorInputs.Store2(base, uint2(g_solveEntry, 0));
        g_colorInputs.Store<uint64_t>(base + 8, records);
        g_colorInputs.Store<uint64_t>(base + 16, (uint64_t)COLOR_RECORD_STRIDE_BYTES);
    }

    if (i == 0) {  // 熱の帳簿を 0 に(T-0542)
        for (uint32_t offset = 0; offset < HEAT_BUFFER_BYTES; offset += 8)
            g_heat.Store<uint64_t>(offset, 0);
    }

    if (i < GRID_HEADER_WORDS)  // 広域の選別の格子の見出し(GridPrepare・GridClear が書く。T-1627)
        g_candidates[GridHeaderIndex(i)] = 0;

    if (i < g_jointCount)
        g_joints[i] = g_initialJoints[i];

    if (i >= g_bodyCount)
        return;

    if (i == 0) {  // 組の池の始まりの最後(= 小刻みの組の数。T-1637)
        g_slotCounts[PairStartIndex(0, g_bodyCount)] = 0;
        g_slotCounts[PairStartIndex(1, g_bodyCount)] = 0;
    }

    g_bodies[i] = g_initialBodies[i];
    g_slotCounts[PairStartIndex(0, i)] = 0;
    g_slotCounts[PairStartIndex(1, i)] = 0;
    g_jointLists[g_bodyCount + 1 + i] = 0;  // ジョイントの一覧の書いた数(始まりは CPU が写した値のまま。T-1602)
}

    // 初めの後: ジョイントごとに、両端の動く物の一覧に入れる(T-1556。並びは原子的な加算の順で決まらないが、読む側は順番に依存しない)
    [numthreads(64, 1, 1)] void BuildJointLists(uint3 id : SV_DispatchThreadID) {
    const uint32_t joint = id.x;
    if (joint >= g_jointCount)
        return;

    const uint32_t a = g_joints[joint].bodyA;
    const uint32_t b = g_joints[joint].bodyB;
    if (PxIsDynamic(g_bodies[a]))
        AddJointListEntry(a, joint | INCIDENT_IS_A);

    if (PxIsDynamic(g_bodies[b]))
        AddJointListEntry(b, joint);
}

// --- 小刻みの初め: 活性・物の初期化・β と一覧と色の初め ------------------------------------------------
[numthreads(64, 1, 1)] void BeginSubstep(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i == 0 && g_resetStats != 0) {
        g_stats.Store<uint64_t>(STATS_MAX_PENETRATION, 0);
        g_stats.Store3(STATS_CONTACT_COUNT, uint3(0, 0, 0));  // overflow は残す(テストが最後に見る)
    }

    if (i < PX_GPU_MAX_COLORS) {
        g_colorInputs.Store(i * COLOR_INPUT_BYTES + 4, 0);  // 色の物の一覧を空に
        g_colorPredicates.Store<uint64_t>(i * 8, 0);        // その色の物がいる(T-0094)
        g_colorInputs.Store3(COLOR_DISPATCH_ARGS_OFFSET + i * COLOR_DISPATCH_ARGS_BYTES, uint3(0, 1, 1));  // T-1627
    }

    if (i < 3)
        g_colors[PeelMinSlot(i)] = PEEL_NO_DEGREE;  // 剥がしの残りの隣の数の最小(T-1524)

    if (i >= g_bodyCount)
        return;

    PxBody body = g_bodies[i];
    body.active = PxIsActiveAt(body, CurrentTick());
    body = PxInitializeBody(body, PxStepRate(g_parameters[0]), CurrentGravity());
    g_bodies[i] = body;
    g_touchMass[i] = PxTouchMass(body);
    g_incidentCounts[i] = 0;
    g_colors[i] = PX_NO_COLOR;                // 彩色の最初の回は 0 の組から読む
    g_colors[PeelBase(0) + i] = PX_NO_COLOR;  // 剥がしの最初のパスも 0 の組から読む(T-1524)
}

// --- 広域の選別: 持ち主の物ごとに近い相手を数える → 前の和で池の始まり → 番号の昇順に池へ(T-1637・ADR-0649)-----------
// 1 スレッドの仕事が長く(格子の箱を順に回す)スレッドの数は物の数だけなので、グループを小さくして多くの SM に散らす(T-1627)。
// Work Graph の広域の選別(physics_graph.hlsl の BroadphaseNode)も、PairFill が書いた池を読んで接触の幾何を起動する。
// 数える回は小さい番号の PAIR_SCRATCH_PER_BODY 個を控え(u3 の格子の後ろ)に番号の昇順で残し、埋める回は控えに収まる持ち主なら写すだけ
// (控えは上限ではない: 収まらない持ち主は埋める回でもう 1 度回る。1000 個の山で 2 回回ると広域の選別が 2 倍になった。T-1637)
static const uint32_t PAIR_SCRATCH_PER_BODY = 16;  // gpu_physics.cpp の PAIR_SCRATCH_PER_BODY

uint32_t PairScratchIndex(uint32_t i) {
    return GridBigIndex(g_bodyCount) + i * PAIR_SCRATCH_PER_BODY;
}

[numthreads(BROADPHASE_GROUP_THREADS, 1, 1)] void Broadphase(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    g_slotCounts[PairStartIndex(g_currentHalf, i)] = CollectCandidates(i, PairScratchIndex(i), PAIR_SCRATCH_PER_BODY);
}

// 持ち主ごとの数の前の和(その場で始まりに直す。1 グループ = GRID_SCAN_THREADS。GridScan と同じ形)。
// 最後に小刻みの組の数(池の全体)・計器・組の池のパスの間接の引数
groupshared uint32_t g_pairScan[GRID_SCAN_THREADS];

[numthreads(GRID_SCAN_THREADS, 1, 1)] void PairScan(uint32_t thread : SV_GroupIndex) {
    const uint32_t perThread = (g_bodyCount + GRID_SCAN_THREADS - 1) / GRID_SCAN_THREADS;
    const uint32_t first = thread * perThread;
    uint32_t sum = 0;
    for (uint32_t k = 0; k < perThread; ++k) {
        if (first + k < g_bodyCount)
            sum += g_slotCounts[PairStartIndex(g_currentHalf, first + k)];
    }

    g_pairScan[thread] = sum;
    GroupMemoryBarrierWithGroupSync();

    for (uint32_t stride = 1; stride < GRID_SCAN_THREADS; stride <<= 1) {
        const uint32_t added = thread >= stride ? g_pairScan[thread - stride] : 0;
        GroupMemoryBarrierWithGroupSync();
        g_pairScan[thread] += added;
        GroupMemoryBarrierWithGroupSync();
    }

    uint32_t running = g_pairScan[thread] - sum;
    for (uint32_t k = 0; k < perThread; ++k) {
        const uint32_t owner = first + k;
        if (owner >= g_bodyCount)
            break;

        const uint32_t count = g_slotCounts[PairStartIndex(g_currentHalf, owner)];
        g_slotCounts[PairStartIndex(g_currentHalf, owner)] = running;
        running += count;
    }

    if (thread != GRID_SCAN_THREADS - 1)
        return;

    const uint32_t total = g_pairScan[thread];
    g_slotCounts[PairStartIndex(g_currentHalf, g_bodyCount)] = total;
    g_stats.InterlockedMax(STATS_PAIRS_NEEDED, total);  // 計器: 池の全体の数(小刻みに 1 回)
    if (total > g_pairCapacity)
        Flag(OVERFLOW_SLOTS);

    const uint32_t used = min(total, g_pairCapacity);
    const uint32_t withJoints = used + g_jointCount;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_SLOTS)] = (used + PAIR_GROUP_THREADS - 1) / PAIR_GROUP_THREADS;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_SLOTS + 1)] = 1;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_SLOTS + 2)] = 1;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_JOINTS)] = (withJoints + PAIR_GROUP_THREADS - 1) / PAIR_GROUP_THREADS;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_JOINTS + 1)] = 1;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_JOINTS + 2)] = 1;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_CONVEX)] = min(used, PAIR_CONVEX_GRID_WIDTH);
    g_slotCounts[PairArgsIndex(PAIR_ARGS_CONVEX + 1)] = (used + PAIR_CONVEX_GRID_WIDTH - 1) / PAIR_CONVEX_GRID_WIDTH;
    g_slotCounts[PairArgsIndex(PAIR_ARGS_CONVEX + 2)] = 1;
}

    // 持ち主ごとに、近い相手を番号の昇順に池の自分の範囲へ。枠の持ち主も書く。控えは小さい番号から昇順なので、範囲が控えに収まれば
    // (池があふれて切られた時も)前から写せばよい。収まらない持ち主だけ Broadphase と同じ判定でもう 1 度回る
    [numthreads(BROADPHASE_GROUP_THREADS, 1, 1)] void PairFill(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    const uint32_t start = PairStart(g_currentHalf, i);
    const uint32_t end = PairStart(g_currentHalf, i + 1);
    if (end == start)
        return;

    const uint32_t count = end - start;
    if (count <= PAIR_SCRATCH_PER_BODY) {
        const uint32_t scratch = PairScratchIndex(i);
        for (uint32_t k = 0; k < count; ++k)
            g_candidates[start + k] = g_candidates[scratch + k];
    } else {
        CollectCandidates(i, start, count);
    }

    for (uint32_t slot = start; slot < end; ++slot)
        g_candidates[g_pairCapacity + slot] = i;
}

// --- 広域の選別の格子(T-1627・ADR-0635。physics_bindings.hlsli の「広域の選別の格子」)-------------------------------
// 初めに 1 回: 動く物の外接球の半径の最大(格子の 1 辺の範囲を決める。Initialize が見出しを 0 にした後)
[numthreads(64, 1, 1)] void GridPrepare(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount || !PxIsDynamic(g_bodies[i]))
        return;

    InterlockedMax(g_candidates[GridHeaderIndex(GRID_HEADER_MAX_RADIUS)], GridCoarseLength(g_bodies[i].boundingRadius));
}

    // 小刻みごと 1: 箱の数・大きい物の数・箱の幅の最大を 0 に(スレッド = 箱)
    [numthreads(64, 1, 1)] void GridClear(uint3 id : SV_DispatchThreadID) {
    const uint32_t bucket = id.x;
    if (bucket == 0) {
        g_candidates[GridHeaderIndex(GRID_HEADER_READY)] = 1;
        g_candidates[GridHeaderIndex(GRID_HEADER_BIG_COUNT)] = 0;
        g_candidates[GridHeaderIndex(GRID_HEADER_MAX_REACH)] = 0;
    }

    if (bucket < GridBucketCount())
        g_candidates[GridCountIndex(bucket)] = 0;
}

// 小刻みごと 2: 物の箱(粗い単位)を決め、動く物の箱の半分の幅の最大を取る
[numthreads(64, 1, 1)] void GridMeasure(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    const PxBody body = g_bodies[i];
    if (body.active == 0)
        return;

    const PxParameters p = g_parameters[0];
    const int32_t reach = (int32_t)GridCoarseLength(GridReach(body, p, PxStepRate(p)));
    const int3 center = GridCoarsePosition(body.position);
    GridStore3(i, GRID_BODY_BOX_LOW, center - reach);
    GridStore3(i, GRID_BODY_BOX_HIGH, center + reach);
    if (PxIsDynamic(body))
        InterlockedMax(g_candidates[GridHeaderIndex(GRID_HEADER_MAX_REACH)], (uint32_t)reach);
}

    // 小刻みごと 3: 物の格子の範囲を決めて箱ごとに数える。1 軸で 3 格子以上にかかる物は大きい物の一覧へ
    [numthreads(64, 1, 1)] void GridCount(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    uint32_t info = 0;
    int3 low = int3(0, 0, 0);
    if (g_bodies[i].active != 0) {
        const int32_t size = GridCellSize();
        const int3 boxLow = GridLoad3(i, GRID_BODY_BOX_LOW);
        const int3 boxHigh = GridLoad3(i, GRID_BODY_BOX_HIGH);
        low = int3(GridFloorDivide(boxLow.x, size), GridFloorDivide(boxLow.y, size), GridFloorDivide(boxLow.z, size));
        const int3 top = int3(GridFloorDivide(boxHigh.x, size), GridFloorDivide(boxHigh.y, size),
                              GridFloorDivide(boxHigh.z, size));
        const int3 span = top - low;
        if (any(span > 1)) {
            info = GRID_INFO_BIG;
            uint32_t position = 0;
            InterlockedAdd(g_candidates[GridHeaderIndex(GRID_HEADER_BIG_COUNT)], 1, position);
            g_candidates[GridBigIndex(position)] = i;
        } else {
            info = GRID_INFO_IN_GRID | (uint32_t)span.x | ((uint32_t)span.y << 1) | ((uint32_t)span.z << 2);
        }
    }

    GridStore3(i, GRID_BODY_CELL, low);
    g_candidates[GridBodyIndex(i, GRID_BODY_INFO)] = info;
    if ((info & GRID_INFO_IN_GRID) == 0)
        return;

    for (uint32_t cell = 0; cell < GRID_CELLS_PER_BODY; ++cell) {
        int3 offset;
        if (GridCellOffset(info, cell, offset))
            InterlockedAdd(g_candidates[GridCountIndex(GridHash(low + offset))], 1);
    }
}

// 小刻みごと 4: 箱の始まり(数の前置和)。1 グループ(GRID_SCAN_THREADS)で、スレッドごとに続いた箱をまとめてから共有メモリで和を取る。
// 数は 0 に戻して GridFill の書き込み位置に使う
groupshared uint32_t g_gridScan[GRID_SCAN_THREADS];

[numthreads(GRID_SCAN_THREADS, 1, 1)] void GridScan(uint32_t thread : SV_GroupIndex) {
    const uint32_t buckets = GridBucketCount();
    const uint32_t perThread = (buckets + GRID_SCAN_THREADS - 1) / GRID_SCAN_THREADS;
    const uint32_t first = thread * perThread;
    uint32_t sum = 0;
    for (uint32_t k = 0; k < perThread; ++k) {
        if (first + k < buckets)
            sum += g_candidates[GridCountIndex(first + k)];
    }

    g_gridScan[thread] = sum;
    GroupMemoryBarrierWithGroupSync();

    for (uint32_t stride = 1; stride < GRID_SCAN_THREADS; stride <<= 1) {
        const uint32_t added = thread >= stride ? g_gridScan[thread - stride] : 0;
        GroupMemoryBarrierWithGroupSync();
        g_gridScan[thread] += added;
        GroupMemoryBarrierWithGroupSync();
    }

    uint32_t running = g_gridScan[thread] - sum;
    for (uint32_t k = 0; k < perThread; ++k) {
        const uint32_t bucket = first + k;
        if (bucket >= buckets)
            break;

        g_candidates[GridStartIndex(bucket)] = running;
        running += g_candidates[GridCountIndex(bucket)];
        g_candidates[GridCountIndex(bucket)] = 0;
    }

    if (thread == GRID_SCAN_THREADS - 1)
        g_candidates[GridStartIndex(buckets)] = g_gridScan[thread];
}

    // 小刻みごと 5: 物を箱へ入れる(箱の中の並びは原子的な加算の順で決まらないが、読む側は番号の昇順に並べ直す)
    [numthreads(64, 1, 1)] void GridFill(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    const uint32_t info = GridInfo(i);
    if ((info & GRID_INFO_IN_GRID) == 0)
        return;

    const int3 low = GridLoad3(i, GRID_BODY_CELL);
    for (uint32_t cell = 0; cell < GRID_CELLS_PER_BODY; ++cell) {
        int3 offset;
        if (!GridCellOffset(info, cell, offset))
            continue;

        const uint32_t bucket = GridHash(low + offset);
        uint32_t position = 0;
        InterlockedAdd(g_candidates[GridCountIndex(bucket)], 1, position);
        g_candidates[GridEntryIndex(g_candidates[GridStartIndex(bucket)] + position)] = i * GRID_CELLS_PER_BODY + cell;
    }
}

// --- 接触の生成: 枠ごとに接触を作り、前の小刻みの同じ組から引き継ぐ。β の質量と物の一覧も -----------------------
// 組の池のパスは間接の Dispatch(PairScan の引数 = 今の小刻みの組の数だけ。T-1637)。池の使っていない枠は読む側が飛ばす(IsLiveSlot)
[numthreads(PAIR_GROUP_THREADS, 1, 1)] void Narrowphase(uint3 id : SV_DispatchThreadID) {
    const uint32_t slot = id.x;
    if (slot >= PairsUsed(g_currentHalf))
        return;

    const uint32_t other = PairOther(slot);
    BuildSlot(slot, other, CollideGeometry(slot, other));
}

    // Work Graph の広域の選別 → 接触の幾何(physics_graph.hlsl)の後で、枠ごとに組を作る(T-0092)。使わない枠は BroadphaseNode が空にした
    [numthreads(PAIR_GROUP_THREADS, 1, 1)] void BuildManifolds(uint3 id : SV_DispatchThreadID) {
    const uint32_t slot = id.x;
    if (slot >= PairsUsed(g_currentHalf))
        return;

    BuildSlot(slot, PairOther(slot), g_geometry[slot]);
}

// --- β・硬さの引き継ぎ・線形化(組ごと。組の後ろのスレッドはジョイントごと。T-1556)-----------------------------
// 点ごとのパス(T-1629): 1 スレッド = 組の点 1 つ(組 1 つに PX_MANIFOLD_POINTS 本)。1 グループの組の数は PAIR_GROUP_THREADS のままなので、
// 組ごとのパスと同じ間接の引数(組 + ジョイントの数のグループ)で回せる。点ごとの更新は互いに独立で、組の値(物・β・硬さの幅)は
// 同じなので、結果は組ごとに点を順に回した時と同じ。組の後ろのスレッドはジョイントごと(点 0 の 1 本だけが動く)
static const uint32_t POINT_GROUP_THREADS = PAIR_GROUP_THREADS * PX_MANIFOLD_POINTS;

uint32_t PointPassSlot(uint32_t group, uint32_t thread) {
    return group * PAIR_GROUP_THREADS + thread / PX_MANIFOLD_POINTS;
}

uint32_t PointPassContact(uint32_t thread) {
    return thread % PX_MANIFOLD_POINTS;
}

[numthreads(POINT_GROUP_THREADS, 1, 1)] void PrepareManifolds(uint3 groupId : SV_GroupID,
                                                              uint32_t thread : SV_GroupIndex) {
    const uint32_t slot = PointPassSlot(groupId.x, thread);
    const uint32_t contact = PointPassContact(thread);
    const uint32_t slotCount = PairsUsed(g_currentHalf);  // 間接の Dispatch(組の数 + ジョイントの数。T-1637)
    if (slot >= slotCount) {
        const uint32_t joint = slot - slotCount;
        if (contact == 0 && joint < g_jointCount && IsJointLive(joint)) {
            const PxParameters p = g_parameters[0];
            g_joints[joint] = PxPrepareJoint(g_joints[joint], g_bodies[g_joints[joint].bodyA],
                                             g_bodies[g_joints[joint].bodyB], p, PxStepRate(p));
        }

        return;
    }

    if (!IsLiveSlot(slot))
        return;

    // PxWarmStartManifold → PxLinearizeManifold と同じ手順を、組(3 KB)を局所に写さずに点ごとに(Recollide と同じ理由。T-0098)
    const PxParameters p = g_parameters[0];
    const uint32_t index = ManifoldIndex(g_currentHalf, slot);
    const ManifoldHeader header = g_manifolds[index];
    if (contact == 0)
        g_manifolds[index].beta = PxBetaOf(PxMaxU64(g_touchMass[header.bodyA], g_touchMass[header.bodyB]), p);

    if (contact >= header.count)
        return;

    const PxBody bodyA = g_bodies[header.bodyA];
    const PxBody bodyB = g_bodies[header.bodyB];
    PxContactPoint contactPoint = g_points[PointIndex(index, contact)];
    FX_UNROLL
    for (uint32_t r = 0; r < PX_POINT_ROWS; ++r)
        contactPoint.rows[r] = PxDecayPenalty(contactPoint.rows[r], p.gammaQ16, header.minPenalty, header.maxPenalty);

    g_points[PointIndex(index, contact)] = PxLinearizePoint(contactPoint, bodyA, bodyB);
}

    // --- 彩色の優先度を決める剥がしの 1 パス(smallest-last。g_colorIn = パスの番号。PeelBody は physics_bindings.hlsli。T-1524)---
    [numthreads(64, 1, 1)] void PeelRound(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    PeelBody(i, g_colorIn);
}

// --- 彩色の 1 回(Jones-Plassmann): 前の回の色だけを読み、次の組に書く(NextColor は physics_bindings.hlsli)--------------
[numthreads(64, 1, 1)] void ColorRound(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    g_colors[(1 - g_colorIn) * g_bodyCount + i] = NextColor(i, g_colorIn * g_bodyCount);
}

// --- 彩色の残りを塗り切る(1 グループ。T-1638・ADR-0653)-------------------------------------------------
// ColorRound の回(固定の数)の後に残った物を、最後の回の組(g_colorIn)の中でその場で塗る。グループの壁を挟んで回し、
// 塗れていない物が残る間だけ続ける(回数は GPU が決める。読み戻さない)。
// 結果は回の分け方・同じ回の中の読み書きの順に依らない: 物は「自分より優先度の高い隣が全部塗れた時」にだけ、隣の色を避けた
// 一番小さい色になり、塗れた色は変わらない(優先度の順に 1 つずつ塗る greedy と同じ = CPU の PhysicsWorld::ColorBodies と同じ)。
// 隣がまだ PX_NO_COLOR に見えたら次の回に待つだけ。1 回ごとに一番優先度の高い残りの物が必ず塗れるので、g_bodyCount 回で終わる
static const uint32_t COLOR_REMAINING_THREADS = 1024;
groupshared uint32_t gs_uncolored[3];  // 回ごとの「まだ塗れていない物の数」(3 つの置き場を回す)

bool NeedsColor(uint32_t i) {
    const PxBody body = g_bodies[i];
    return PxIsDynamic(body) && body.active != 0;
}

// 1 回: このスレッドの受け持ちの物を塗り、まだ塗れない物を数える
void ColorRemainingSweep(uint32_t lane, uint32_t base, uint32_t sweep) {
    for (uint32_t i = lane; i < g_bodyCount; i += COLOR_REMAINING_THREADS) {
        if (g_colors[base + i] >= 0)
            continue;

        const int32_t color = NextColor(i, base);
        if (color >= 0)
            g_colors[base + i] = color;
        else if (NeedsColor(i))
            InterlockedAdd(gs_uncolored[sweep % 3], 1);
    }
}

[numthreads(COLOR_REMAINING_THREADS, 1, 1)] void ColorRemaining(uint3 id : SV_GroupThreadID) {
    const uint32_t lane = id.x;
    const uint32_t base = g_colorIn * g_bodyCount;
    if (lane == 0)
        gs_uncolored[0] = 0;

    GroupMemoryBarrierWithGroupSync();
    for (uint32_t sweep = 0; sweep <= g_bodyCount; ++sweep) {
        if (lane == 0)
            gs_uncolored[(sweep + 1) %
                         3] = 0;  // 次の回の置き場(2 つ前の回の数は、前の壁より前に全部のスレッドが読み終えた)

        ColorRemainingSweep(lane, base, sweep);
        DeviceMemoryBarrierWithGroupSync();  // 塗った色をグループの全部のスレッドに見せる
        if (gs_uncolored[sweep % 3] == 0)
            return;
    }
}

    // 最後の回の色を物に移す。塗れなかった物・色が多すぎるのは印
    [numthreads(64, 1, 1)] void FinishColoring(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    const int32_t color = g_colors[g_colorIn * g_bodyCount + i];
    g_bodies[i].color = color;
    if (color < 0) {
        if (g_bodies[i].massMilligrams != 0 && g_bodies[i].active != 0)
            Flag(OVERFLOW_UNCOLORED);

        return;
    }

    g_stats.InterlockedMax(STATS_COLOR_COUNT, (uint32_t)(color + 1));
    if (color >= PX_GPU_MAX_COLORS) {
        Flag(OVERFLOW_COLORS);
        return;
    }

    g_colorPredicates.Store<uint64_t>(color * 8, 1);  // この色の Dispatch を飛ばさない(述語。T-0094)

    // 色ごとの物の一覧(Work Graph で解くとき。並びは原子的な加算の順で決まらないが、同じ色の物は互いに独立)
    uint32_t position = 0;
    g_colorInputs.InterlockedAdd(color * COLOR_INPUT_BYTES + 4, 1, position);
    g_colorBodies[color * g_bodyCount + position] = i;
    g_colorInputs.InterlockedAdd(COLOR_DISPATCH_ARGS_OFFSET + color * COLOR_DISPATCH_ARGS_BYTES,
                                 1);  // 間接の Dispatch の x
}

// --- 反復の途中の探し直し(組ごと)----------------------------------------------------------------
[numthreads(PAIR_GROUP_THREADS, 1, 1)] void Recollide(uint3 id : SV_DispatchThreadID) {
    const uint32_t slot = id.x;
    const uint32_t slotCount = PairsUsed(g_currentHalf);  // 間接の Dispatch(T-1637)
    if (slot < slotCount) {
        if (IsLiveSlot(slot))
            RecollideSlot(slot);  // physics_bindings.hlsli

        return;
    }

    // 組の後ろのスレッド: ジョイントを今の推定の姿勢で線形化し直す(T-1556・ADR-0609)
    const uint32_t joint = slot - slotCount;
    if (joint < g_jointCount && IsJointLive(joint))
        g_joints[joint] = PxRelinearizeJoint(g_joints[joint], g_bodies[g_joints[joint].bodyA],
                                             g_bodies[g_joints[joint].bodyB]);
}

    // --- 1 つの色の物を解く(1 グループ = 1 物。同じ色の物は拘束を共有しないので並列に解ける。T-0092)--------------------------------------------------------
    [numthreads(SOLVE_GROUP_THREADS, 1, 1)] void SolveColor(uint3 groupId : SV_GroupID,
                                                            uint32_t thread : SV_GroupIndex) {
    const uint32_t i = groupId.x;
    if (i >= g_bodyCount || g_bodies[i].color != g_color)  // グループで一様(1 グループ = 1 物)
        return;

    SolveBodyInGroup(i, thread);
}

// --- 1 つの色の物を、色ごとの物の一覧から解く(1 グループ = 一覧の 1 物。間接の Dispatch でその色の物の数だけ起動する。
// 色の違う物のグループを起動しない。GpuPhysicsSolver::ComputeList・T-1627)------------------------------------------
[numthreads(SOLVE_GROUP_THREADS, 1, 1)] void SolveColorList(uint3 groupId : SV_GroupID,
                                                            uint32_t thread : SV_GroupIndex) {
    if (groupId.x >= g_bodyCount)
        return;

    SolveBodyInGroup(g_colorBodies[g_color * g_bodyCount + groupId.x], thread);
}

    // --- λ と硬さの更新(組ごと。枠の後ろのスレッドはジョイントごと。T-1556)---------------------------------------
    [numthreads(POINT_GROUP_THREADS, 1, 1)] void UpdateDuals(uint3 groupId : SV_GroupID,
                                                             uint32_t thread : SV_GroupIndex) {
    const uint32_t slot = PointPassSlot(groupId.x, thread);  // 点ごと(T-1629)
    const uint32_t contact = PointPassContact(thread);
    const uint32_t slotCount = PairsUsed(g_currentHalf);  // 間接の Dispatch(T-1637)
    if (slot < slotCount) {
        if (IsLiveSlot(slot))
            UpdateDualsPoint(slot, contact, (int64_t)g_alphaQ16);

        return;
    }

    const uint32_t joint = slot - slotCount;
    if (contact == 0 && joint < g_jointCount && IsJointLive(joint))
        UpdateJointDualsOf(joint, (int64_t)g_alphaQ16);
}

// --- ジョイントの傷みと切れ(刻みの終わり・ジョイントごと。PhysicsWorld::UpdateJointDamage と同じ。T-1570)-------------
[numthreads(64, 1, 1)] void UpdateJointDamage(uint3 id : SV_DispatchThreadID) {
    const uint32_t joint = id.x;
    if (joint >= g_jointCount || !IsJointLive(joint))
        return;

    g_joints[joint] = PxJointDamageStep(g_joints[joint]);
}

    // --- 刻みの終わり(物ごと)--------------------------------------------------------------------------
    [numthreads(64, 1, 1)] void UpdateVelocity(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    g_bodies[i] = PxUpdateVelocity(g_bodies[i], PxStepRate(g_parameters[0]));
}

[numthreads(64, 1, 1)] void Finish(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    g_bodies[i] = PxFinishBody(g_bodies[i], CurrentGravity());
}

    // --- 熱を世界へ返す(T-0542・common/physics_heat.hlsli。CPU の PhysicsWorld::CollectHeatEntries・ReturnHeat と同じ)----------
    // 小刻みごと(最後の本反復の後・UpdateVelocity の前。1 スレッド = 入口 1 つ = 枠の点 1 つ。T-1629): 池の全部の枠の点の入口を書く
    // (点の無い所・使っていない枠は重み 0。HeatShare が入口を全部読むので、池の全部の枠を回す)。g_color = 小刻みの番号。
    // 重みの和は波の中で足してから 1 回だけ原子的に足す(整数の和なので足す順に依らない。前は枠ごとに 1 つの語へ原子的な加算)
    [numthreads(64, 1, 1)] void CollectHeat(uint3 id : SV_DispatchThreadID) {
    const uint32_t slot = id.x / PX_MANIFOLD_POINTS;
    const uint32_t k = id.x % PX_MANIFOLD_POINTS;
    if (slot >= g_pairCapacity)
        return;

    const uint32_t substep = (uint32_t)g_color;
    PxHeatEntry entry = (PxHeatEntry)0;
    if (IsLiveSlot(slot)) {
        const uint32_t index = ManifoldIndex(g_currentHalf, slot);
        const ManifoldHeader header = g_manifolds[index];
        if (k < header.count)
            entry = PxMakeHeatEntry(g_points[PointIndex(index, k)], g_bodies[header.bodyA], g_bodies[header.bodyB]);
    }

    g_heatEntries[HeatEntryIndex(substep, slot, k)] = entry;
    const uint64_t weightSum = WaveActiveSum(entry.weight);
    if (WaveIsFirstLane() && weightSum != 0) {
        uint64_t original;
        g_heat.InterlockedAdd64(HEAT_SUM_WEIGHT, weightSum, original);
    }
}

// 刻みの終わり 1: Σ 物の dissipatedEnergy(物ごと)
[numthreads(64, 1, 1)] void HeatSum(uint3 id : SV_DispatchThreadID) {
    const uint32_t i = id.x;
    if (i >= g_bodyCount)
        return;

    const int64_t dissipated = g_bodies[i].dissipatedEnergy;
    if (dissipated != 0) {
        uint64_t original;
        g_heat.InterlockedAdd64(HEAT_SUM_DISSIPATED, (uint64_t)dissipated, original);
    }
}

    // 刻みの終わり 2: 入口ごとに返す熱を分ける(入口の全部の小刻み)
    [numthreads(64, 1, 1)] void HeatShare(uint3 id : SV_DispatchThreadID) {
    const uint32_t entryIndex = id.x;
    if (entryIndex >= g_parameters[0].substeps * g_pairCapacity * PX_MANIFOLD_POINTS)
        return;

    const int64_t dissipated = (int64_t)g_heat.Load<uint64_t>(HEAT_SUM_DISSIPATED);
    const int64_t returned = (int64_t)g_heat.Load<uint64_t>(HEAT_LEDGER_RETURNED);
    const uint64_t weightSum = g_heat.Load<uint64_t>(HEAT_SUM_WEIGHT);
    const int64_t available = PxHeatAvailableMilliJoules(PxHeatSource(dissipated, returned));
    const int64_t share = PxHeatShare(available, g_heatEntries[entryIndex].weight, weightSum);
    g_heatEntries[entryIndex].milliJoules = share;
    const uint64_t shareSum = WaveActiveSum(
        (uint64_t)share);  // 波の中で足してから 1 回(T-1629。2 の補数の和なので順に依らない)
    if (WaveIsFirstLane() && shareSum != 0) {
        uint64_t original;
        g_heat.InterlockedAdd64(HEAT_SUM_RETURNED, shareSum, original);
    }
}

// 刻みの終わり 3(1 スレッド): 帳簿を進め、刻みの中の和を 0 に戻す
[numthreads(1, 1, 1)] void HeatFinish(uint3 id : SV_DispatchThreadID) {
    const int64_t dissipated = (int64_t)g_heat.Load<uint64_t>(HEAT_SUM_DISSIPATED);
    const int64_t tickMilliJoules = (int64_t)g_heat.Load<uint64_t>(HEAT_SUM_RETURNED);
    const int64_t returned = (int64_t)g_heat.Load<uint64_t>(HEAT_LEDGER_RETURNED) + tickMilliJoules;
    g_heat.Store<uint64_t>(HEAT_LEDGER_RETURNED, (uint64_t)returned);
    g_heat.Store<uint64_t>(HEAT_LEDGER_REMAINDER, (uint64_t)PxHeatSource(dissipated, returned));
    g_heat.Store<uint64_t>(HEAT_LEDGER_WEIGHT_SUM, g_heat.Load<uint64_t>(HEAT_SUM_WEIGHT));
    g_heat.Store<uint64_t>(HEAT_LEDGER_TICK, (uint64_t)tickMilliJoules);
    g_heat.Store<uint64_t>(HEAT_SUM_DISSIPATED, 0);
    g_heat.Store<uint64_t>(HEAT_SUM_WEIGHT, 0);
    g_heat.Store<uint64_t>(HEAT_SUM_RETURNED, 0);
}
