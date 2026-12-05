// physics_convex.hlsl — 丸めた凸の当たりのパス(T-1591 = T-1555 の本 4b ②・D-748・D-749・ADR-0624)。凸の組 1 つ = 1 グループ
// (PX_CV_GROUP_THREADS スレッド)。式は shaders/common/physics_convex_contact.hlsli の PxCollideConvexInGroup(浮動小数点はそのファイルの
// 中だけ。このファイルのソースには書かない = ソースの float_check は今のまま通す)。このパスの DXIL だけ float を許す
// (shaders/CMakeLists.txt の BICAMERAL_FLOAT_DXIL_ALLOWED。物の解きのパス〔physics_step.hlsl〕の DXIL は今のまま検査する)。
//
// データの流れ(呼ぶ順は engine/src/sim/gpu_physics.cpp の RecordSubstep・RecordIterations):
//   広域の選別の後 ConvexNarrowphase: 枠ごとに、組のどちらかが丸めた凸なら当たりを g_geometry(u10)へ
//     → Narrowphase / BuildManifolds の CollideGeometry がそれを読んで組を作る(箱どうしは前の箱の式のまま)
//   探し直しの前 ConvexRecollide: 今の推定の姿勢で同じく g_geometry へ → Recollide の RecollideSlot が足す
// 池(t3)は 1 つの ByteAddressBuffer: 見出し(uint32 × 8 = 区画の始まりのバイト)・物ごとの凸包の番号・凸包・頂点・面・辺・輪
// (gpu_physics.cpp の ConvexPoolBytes と同じ並び)。
#include "sim/physics_bindings.hlsli"

// --- 池の読み方(physics_convex_contact.hlsli の PX_CV_* を ByteAddressBuffer から)---
static const uint32_t CONVEX_SECTION_BODY_HULLS = 0;
static const uint32_t CONVEX_SECTION_HULLS = 1;
static const uint32_t CONVEX_SECTION_VERTICES = 2;
static const uint32_t CONVEX_SECTION_FACES = 3;
static const uint32_t CONVEX_SECTION_EDGES = 4;
static const uint32_t CONVEX_SECTION_LOOPS = 5;
static const uint32_t CONVEX_HULL_BYTES = 72;  // C++ の sizeof(PxConvexHull)(gpu_physics.cpp の static_assert)
static const uint32_t CONVEX_VERTEX_BYTES = 24;
static const uint32_t CONVEX_FACE_BYTES = 32;
static const uint32_t CONVEX_EDGE_BYTES = 16;

uint32_t ConvexSection(uint32_t section) {
    return g_convexPool.Load(section * 4);
}

#define PX_CV_HULL(pool, i) \
    g_convexPool.Load<PxConvexHull>(ConvexSection(CONVEX_SECTION_HULLS) + (i) * CONVEX_HULL_BYTES)
#define PX_CV_VERTEX(pool, i) \
    g_convexPool.Load<PxVec3>(ConvexSection(CONVEX_SECTION_VERTICES) + (i) * CONVEX_VERTEX_BYTES)
#define PX_CV_FACE(pool, i) \
    g_convexPool.Load<PxConvexFace>(ConvexSection(CONVEX_SECTION_FACES) + (i) * CONVEX_FACE_BYTES)
#define PX_CV_EDGE(pool, i) \
    g_convexPool.Load<PxConvexEdge>(ConvexSection(CONVEX_SECTION_EDGES) + (i) * CONVEX_EDGE_BYTES)
#define PX_CV_LOOP(pool, i) g_convexPool.Load(ConvexSection(CONVEX_SECTION_LOOPS) + (i) * 4)

#include "common/physics_convex_contact.hlsli"

// 枠の番号(Dispatch は x を CONVEX_GRID_WIDTH で折り返す 2 次元。gpu_physics.cpp の RecordConvexPass と同じ)
static const uint32_t CONVEX_GRID_WIDTH = 1024;

uint32_t ConvexSlotOf(uint3 groupId) {
    return groupId.y * CONVEX_GRID_WIDTH + groupId.x;
}

// 物の凸包の番号(箱の物は丸めの無い凸包。CPU の PhysicsWorld の m_bodyHull と同じ番号)
uint32_t BodyHull(uint32_t body) {
    return g_convexPool.Load(ConvexSection(CONVEX_SECTION_BODY_HULLS) + body * 4);
}

// --- 接触の生成の前: 枠ごとに丸めた凸の組の当たり(Narrowphase の CollideGeometry と同じ組・同じ余裕)-------------------------
[numthreads(PX_CV_GROUP_THREADS, 1, 1)] void ConvexNarrowphase(uint3 groupId : SV_GroupID,
                                                               uint32_t lane : SV_GroupIndex) {
    const uint32_t slot = ConvexSlotOf(groupId);  // グループで一様(この後の早い戻りはバリアの前で全部のスレッドが同じ)
    if (slot >= g_bodyCount * g_slotsPerBody)
        return;

    const uint32_t owner = slot / g_slotsPerBody;
    if (slot % g_slotsPerBody >= g_slotCounts[g_currentHalf * g_bodyCount + owner])
        return;

    const uint32_t other = g_candidates[slot];
    const uint32_t a = min(owner, other);
    const uint32_t b = max(owner, other);
    const PxBody bodyA = g_bodies[a];
    const PxBody bodyB = g_bodies[b];
    if (!UsesConvexPair(bodyA, bodyB))
        return;

    const PxParameters p = g_parameters[0];
    const int64_t margin = PxPairMargin(bodyA, bodyB, p, PxStepRate(p));
    PxCollideConvexInGroup(BodyHull(a), PxShapeOf(bodyA), BodyHull(b), PxShapeOf(bodyB), margin, lane);
    if (lane == 0)
        g_geometry[slot] = g_cvContact;
}

    // --- 反復の途中の探し直しの前: 今の推定の姿勢で丸めた凸の組の当たり(RecollideSlot と同じ組・同じ条件)-----------------------
    [numthreads(PX_CV_GROUP_THREADS, 1, 1)] void ConvexRecollide(uint3 groupId : SV_GroupID,
                                                                 uint32_t lane : SV_GroupIndex) {
    const uint32_t slot = ConvexSlotOf(groupId);
    if (slot >= g_bodyCount * g_slotsPerBody || !IsLiveSlot(slot))
        return;

    const ManifoldHeader header = g_manifolds[ManifoldIndex(g_currentHalf, slot)];
    const PxBody bodyA = g_bodies[header.bodyA];
    const PxBody bodyB = g_bodies[header.bodyB];
    const PxParameters p = g_parameters[0];
    if (!UsesConvexPair(bodyA, bodyB) || !PxShouldRecollide(bodyA, bodyB, p))
        return;

    PxCollideConvexInGroup(BodyHull(header.bodyA), PxEstimatedShape(bodyA), BodyHull(header.bodyB),
                           PxEstimatedShape(bodyB), p.collisionMargin, lane);
    if (lane == 0)
        g_geometry[slot] = g_cvContact;
}
