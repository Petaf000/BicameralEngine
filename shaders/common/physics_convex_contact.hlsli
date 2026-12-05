// physics_convex_contact.hlsli — 丸めた凸どうしの当たりの式(T-1586 = T-1555 の本 4b・D-748・D-749)。HLSL と C++ の両方でコンパイルする形
// (fixed.hlsli の約束)。手順は試作(tools/physics_lab/convex_collision.cpp の CollideCores + 丸め + 4 点に減らす)と同じ:
// 分離軸(両方の面 + Gauss の地図で絞った辺の組。D. Gregorius "The Separating Axis Test between Convex Polyhedra" GDC 2013)で
// 一番浅い向きを選び、面なら参照面に相手の面を切り抜いて 4 点まで、辺どうしなら最も近い 2 点。丸めは凸包を球で掃いた形として
// 当てる(法線は凸包どうしのもの・深さと点を丸めの半径ぶんずらす)。
//
// 浮動小数点(32bit float)はこのファイルの中だけ(D-749 = 液体の圧の解き liquid_pressure と同じ扱い。shaders/CMakeLists.txt の
// BICAMERAL_FLOAT_ALLOWED)。入口は整数の姿勢(2^-20 m・Q1.30)と整数の凸包の池、出口は今の箱の当たりと同じ整数の PxContactGeometry
// なので、物の解き(AVBD)へ float は漏れない。組ごとに独立で足す順に依らないので、同じ機械・同じ入力で同じ結果は守れる
// (CPU と GPU は sqrt の丸めが違うので許容誤差つき。D-709)。
// 計算は A の中心からの相対の位置(m)で行う(float の桁を小さい値に使う)。
//
// CPU の手本(engine/src/sim/physics_world.cpp)は 1 スレッドの版(PxCollideConvex)を、GPU(sim/physics_convex.hlsl。T-1591)は
// 末尾の「凸の組 1 つ = 1 グループ」の版(PxCollideConvexInGroup。試作 convex_contact_gpu.hlsl の形)を使う。2 つは同じ順の計算で、
// 違うのは仕事の分け方だけ(sqrt などの丸めの違いは許容誤差。D-709)。池の読み方は PX_CV_* のマクロ。
#ifndef BICAMERAL_PHYSICS_CONVEX_CONTACT_HLSLI
#define BICAMERAL_PHYSICS_CONVEX_CONTACT_HLSLI

#include "physics_collision.hlsli"

#ifdef __cplusplus
#include <cmath>
#include <span>
#define PX_CV_FN inline
#define PX_CV_SQRT(x) std::sqrt(x)
#define PX_CV_FLOOR(x) std::floor(x)
#else
#define PX_CV_FN
#define PX_CV_SQRT(x) sqrt(x)
#define PX_CV_FLOOR(x) floor(x)
#endif

PX_NAMESPACE_BEGIN

// --- 凸包の池(整数。CPU の世界が場面から作る。GPU の器と同じ並び)------------------------------------------
FX_CONST uint32_t PX_CONVEX_MAX_VERTICES = 32;
FX_CONST uint32_t PX_CONVEX_MAX_FACES = 60;  // 2V − 4
FX_CONST uint32_t PX_CONVEX_MAX_EDGES = 90;  // 3V − 6
FX_CONST uint32_t PX_CONVEX_MAX_CLIP = 64;   // 相手の面の輪(32 まで)+ 切る面ごとに 1 つまで
FX_CONST uint32_t PX_CONVEX_NONE = 0xffffffffu;

// 丸めた凸の当たりの点の印(特徴の番号のビット 29。箱どうしの特徴〔physics_collision〕は使わない)。
// 転がりの行はこの印の点だけに付ける(D-748。physics_step.hlsli の PxUsesRow)
FX_CONST uint32_t PX_FEATURE_ROUNDED = 1u << 29;

struct PxConvexHull {
    PxVec3 middle;           // 頂点の平均(局所 2^-20 m。辺の軸の外向きを決める内側の点。centroid は HLSL の予約語)
    int64_t rounding;        // 丸めの半径(2^-20 m。0 = 角のある凸)
    int64_t boundingRadius;  // 物の中心から一番遠い頂点まで + 丸め(2^-20 m)
    uint32_t firstVertex;
    uint32_t vertexCount;
    uint32_t firstFace;
    uint32_t faceCount;
    uint32_t firstEdge;
    uint32_t edgeCount;
    uint32_t unused0;
    uint32_t unused1;
};

struct PxConvexFace {
    PxVec3 direction;    // 外向きの法線の向き(局所。長さは 1 とは限らない = 格子の既約の法線)
    uint32_t firstLoop;  // 輪の池の始まり(輪の値は凸包の中の頂点の番号。法線から見て反時計回り)
    uint32_t loopCount;
};

struct PxConvexEdge {
    uint32_t from;  // 凸包の中の頂点の番号
    uint32_t to;
    uint32_t faceA;  // 辺を挟む 2 つの面(凸包の中の番号)
    uint32_t faceB;
};

#ifdef __cplusplus
struct PxConvexPool {
    std::span<const PxConvexHull> hulls;
    std::span<const PxVec3> vertices;
    std::span<const PxConvexFace> faces;
    std::span<const PxConvexEdge> edges;
    std::span<const uint32_t> loops;
};
#define PX_CV_HULL(pool, i) (pool).hulls[i]
#define PX_CV_VERTEX(pool, i) (pool).vertices[i]
#define PX_CV_FACE(pool, i) (pool).faces[i]
#define PX_CV_EDGE(pool, i) (pool).edges[i]
#define PX_CV_LOOP(pool, i) (pool).loops[i]
#else
struct PxConvexPool {
    uint32_t unused;
};
// GPU: 池の読み方は include する側が先に PX_CV_HULL などを定義してよい(sim/physics_convex.hlsl は 1 つの ByteAddressBuffer から
// 読む = ルート署名の語を 1 つの SRV に収める。T-1591)。定義が無ければ g_convex* の器
#ifndef PX_CV_HULL
#define PX_CV_HULL(pool, i) g_convexHulls[i]
#define PX_CV_VERTEX(pool, i) g_convexVertices[i]
#define PX_CV_FACE(pool, i) g_convexFaces[i]
#define PX_CV_EDGE(pool, i) g_convexEdges[i]
#define PX_CV_LOOP(pool, i) g_convexLoops[i]
#endif
#endif

// --- float の 3 次元のベクトル(両方の言語で同じ書き方にするため関数で)------------------------------------
FX_CONST float PX_CV_METERS_PER_UNIT = 1.0f / 1048576.0f;       // 2^-20 m
FX_CONST float PX_CV_UNITS_PER_METER = 1048576.0f;              // 2^20
FX_CONST float PX_CV_PER_ROTATION_UNIT = 1.0f / 1073741824.0f;  // Q1.30
FX_CONST float PX_CV_ROTATION_UNIT = 1073741824.0f;
FX_CONST float PX_CV_EDGE_PREFERENCE = 0.002f;   // 辺の軸を面より選ぶのは、これ(m)以上浅い時だけ(面の多点接触を好む)
FX_CONST float PX_CV_FACE_PREFERENCE = 0.0005f;  // A の面を B の面より好む幅(m。刻みをまたいで参照面が揺れないように)
FX_CONST float PX_CV_PARALLEL_EPSILON = 1e-6f;   // 辺の組の外積がこれ × 長さの積より短ければ平行
FX_CONST float PX_CV_FAR = 1e30f;

struct PxCvVec {
    float x;
    float y;
    float z;
};

PX_CV_FN PxCvVec PxCvMake(float x, float y, float z) {
    PxCvVec v;
    v.x = x;
    v.y = y;
    v.z = z;
    return v;
}

PX_CV_FN PxCvVec PxCvAdd(PxCvVec a, PxCvVec b) {
    return PxCvMake(a.x + b.x, a.y + b.y, a.z + b.z);
}

PX_CV_FN PxCvVec PxCvSub(PxCvVec a, PxCvVec b) {
    return PxCvMake(a.x - b.x, a.y - b.y, a.z - b.z);
}

PX_CV_FN PxCvVec PxCvScale(PxCvVec v, float s) {
    return PxCvMake(v.x * s, v.y * s, v.z * s);
}

PX_CV_FN float PxCvDot(PxCvVec a, PxCvVec b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

PX_CV_FN PxCvVec PxCvCross(PxCvVec a, PxCvVec b) {
    return PxCvMake(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

PX_CV_FN float PxCvLength(PxCvVec v) {
    return PX_CV_SQRT(PxCvDot(v, v));
}

// 条件で 2 つの向きの片方(HLSL の ?: は構造体に使えないので成分ごとに)
PX_CV_FN PxCvVec PxCvSelect(bool condition, PxCvVec whenTrue, PxCvVec whenFalse) {
    return PxCvMake(condition ? whenTrue.x : whenFalse.x, condition ? whenTrue.y : whenFalse.y,
                    condition ? whenTrue.z : whenFalse.z);
}

PX_CV_FN PxCvVec PxCvNormalize(PxCvVec v) {
    const float magnitude = PxCvLength(v);
    return PxCvSelect(magnitude > 0.0f, PxCvScale(v, 1.0f / magnitude), v);
}

PX_CV_FN float PxCvClamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

// --- 整数 ↔ float(入口と出口。最も近い整数へ・同じ距離なら +∞ の方へ)------------------------------------
PX_CV_FN PxCvVec PxCvFromUnits(PxVec3 v) {
    return PxCvMake((float)v.x * PX_CV_METERS_PER_UNIT, (float)v.y * PX_CV_METERS_PER_UNIT,
                    (float)v.z * PX_CV_METERS_PER_UNIT);
}

PX_CV_FN PxCvVec PxCvFromRotation(PxVec3 v) {
    return PxCvMake((float)v.x * PX_CV_PER_ROTATION_UNIT, (float)v.y * PX_CV_PER_ROTATION_UNIT,
                    (float)v.z * PX_CV_PER_ROTATION_UNIT);
}

PX_CV_FN int64_t PxCvToInteger(float v, float scale) {
    return (int64_t)PX_CV_FLOOR(v * scale + 0.5f);
}

PX_CV_FN PxVec3 PxCvToUnits(PxCvVec v) {
    return PxMakeVec3(PxCvToInteger(v.x, PX_CV_UNITS_PER_METER), PxCvToInteger(v.y, PX_CV_UNITS_PER_METER),
                      PxCvToInteger(v.z, PX_CV_UNITS_PER_METER));
}

PX_CV_FN PxVec3 PxCvToRotation(PxCvVec v) {
    return PxMakeVec3(PxCvToInteger(v.x, PX_CV_ROTATION_UNIT), PxCvToInteger(v.y, PX_CV_ROTATION_UNIT),
                      PxCvToInteger(v.z, PX_CV_ROTATION_UNIT));
}

// --- 置いた凸(姿勢 + 凸包の番号。頂点と面はその都度置く = 局所の配列を持たない)------------------------------
struct PxCvPlaced {
    uint32_t hull;
    PxCvVec position;  // 物の中心(原点 = A の中心からの相対。m)
    PxCvVec row0;      // 回転の行(局所 → 世界)
    PxCvVec row1;
    PxCvVec row2;
};

PX_CV_FN PxCvPlaced PxCvPlace(uint32_t hull, PxBox pose, PxVec3 origin) {
    PxCvPlaced placed;
    placed.hull = hull;
    placed.position = PxCvFromUnits(PxSub(pose.center, origin));
    placed.row0 = PxCvFromRotation(pose.rotation.row0);
    placed.row1 = PxCvFromRotation(pose.rotation.row1);
    placed.row2 = PxCvFromRotation(pose.rotation.row2);
    return placed;
}

PX_CV_FN PxCvVec PxCvRotate(PxCvPlaced placed, PxCvVec v) {
    return PxCvMake(PxCvDot(placed.row0, v), PxCvDot(placed.row1, v), PxCvDot(placed.row2, v));
}

PX_CV_FN PxCvVec PxCvVertex(FX_IN(PxConvexPool) pool, PxCvPlaced placed, uint32_t i) {
    const PxConvexHull hull = PX_CV_HULL(pool, placed.hull);
    return PxCvAdd(placed.position, PxCvRotate(placed, PxCvFromUnits(PX_CV_VERTEX(pool, hull.firstVertex + i))));
}

PX_CV_FN PxCvVec PxCvMiddle(FX_IN(PxConvexPool) pool, PxCvPlaced placed) {
    return PxCvAdd(placed.position, PxCvRotate(placed, PxCvFromUnits(PX_CV_HULL(pool, placed.hull).middle)));
}

PX_CV_FN PxCvVec PxCvFaceNormal(FX_IN(PxConvexPool) pool, PxCvPlaced placed, uint32_t f) {
    const PxConvexFace face = PX_CV_FACE(pool, PX_CV_HULL(pool, placed.hull).firstFace + f);
    const PxCvVec direction = PxCvMake((float)face.direction.x, (float)face.direction.y, (float)face.direction.z);
    return PxCvNormalize(PxCvRotate(placed, direction));
}

PX_CV_FN uint32_t PxCvLoopVertex(FX_IN(PxConvexPool) pool, PxCvPlaced placed, uint32_t f, uint32_t i) {
    const PxConvexFace face = PX_CV_FACE(pool, PX_CV_HULL(pool, placed.hull).firstFace + f);
    return PX_CV_LOOP(pool, face.firstLoop + i);
}

PX_CV_FN uint32_t PxCvLoopCount(FX_IN(PxConvexPool) pool, PxCvPlaced placed, uint32_t f) {
    return PX_CV_FACE(pool, PX_CV_HULL(pool, placed.hull).firstFace + f).loopCount;
}

PX_CV_FN float PxCvFaceOffset(FX_IN(PxConvexPool) pool, PxCvPlaced placed, uint32_t f, PxCvVec normal) {
    return PxCvDot(normal, PxCvVertex(pool, placed, PxCvLoopVertex(pool, placed, f, 0)));
}

// --- 面の問い: A の面ごとに B の一番深い頂点までの距離。一番大きいもの(同じなら番号の小さい面)------------------
struct PxCvFaceQuery {
    uint32_t face;
    float separation;
};

PX_CV_FN PxCvFaceQuery PxCvQueryFaces(FX_IN(PxConvexPool) pool, PxCvPlaced a, PxCvPlaced b) {
    PxCvFaceQuery best;
    best.face = PX_CONVEX_NONE;
    best.separation = -PX_CV_FAR;
    const uint32_t faceCount = PX_CV_HULL(pool, a.hull).faceCount;
    const uint32_t vertexCount = PX_CV_HULL(pool, b.hull).vertexCount;
    for (uint32_t f = 0; f < faceCount; ++f) {
        const PxCvVec normal = PxCvFaceNormal(pool, a, f);
        const float offset = PxCvFaceOffset(pool, a, f, normal);
        float deepest = PX_CV_FAR;
        for (uint32_t v = 0; v < vertexCount; ++v) {
            const float along = PxCvDot(normal, PxCvVertex(pool, b, v)) - offset;
            deepest = along < deepest ? along : deepest;
        }

        if (deepest > best.separation) {
            best.separation = deepest;
            best.face = f;
        }
    }

    return best;
}

// --- 辺の問い -----------------------------------------------------------------------------------------------
struct PxCvEdgeQuery {
    uint32_t edgeA;
    uint32_t edgeB;
    PxCvVec axis;  // A → B
    float separation;
};

// 2 本の辺の Gauss の地図の弧が交わる(= 辺の組が Minkowski の差の面を作る)か。c・d は B の面の法線を裏返したもの
PX_CV_FN bool PxCvIsMinkowskiFace(PxCvVec a, PxCvVec b, PxCvVec c, PxCvVec d) {
    const PxCvVec bxa = PxCvCross(b, a);
    const PxCvVec dxc = PxCvCross(d, c);
    const float cba = PxCvDot(c, bxa);
    const float dba = PxCvDot(d, bxa);
    const float adc = PxCvDot(a, dxc);
    const float bdc = PxCvDot(b, dxc);
    return cba * dba < 0.0f && adc * bdc < 0.0f && cba * bdc > 0.0f;
}

PX_CV_FN PxCvEdgeQuery PxCvQueryEdges(FX_IN(PxConvexPool) pool, PxCvPlaced a, PxCvPlaced b) {
    PxCvEdgeQuery best;
    best.edgeA = PX_CONVEX_NONE;
    best.edgeB = PX_CONVEX_NONE;
    best.axis = PxCvMake(0.0f, 0.0f, 0.0f);
    best.separation = -PX_CV_FAR;
    const PxConvexHull hullA = PX_CV_HULL(pool, a.hull);
    const PxConvexHull hullB = PX_CV_HULL(pool, b.hull);
    const PxCvVec middleA = PxCvMiddle(pool, a);
    for (uint32_t i = 0; i < hullA.edgeCount; ++i) {
        const PxConvexEdge edgeA = PX_CV_EDGE(pool, hullA.firstEdge + i);
        const PxCvVec startA = PxCvVertex(pool, a, edgeA.from);
        const PxCvVec directionA = PxCvSub(PxCvVertex(pool, a, edgeA.to), startA);
        const PxCvVec normalA0 = PxCvFaceNormal(pool, a, edgeA.faceA);
        const PxCvVec normalA1 = PxCvFaceNormal(pool, a, edgeA.faceB);
        for (uint32_t j = 0; j < hullB.edgeCount; ++j) {
            const PxConvexEdge edgeB = PX_CV_EDGE(pool, hullB.firstEdge + j);
            const PxCvVec normalB0 = PxCvScale(PxCvFaceNormal(pool, b, edgeB.faceA), -1.0f);
            const PxCvVec normalB1 = PxCvScale(PxCvFaceNormal(pool, b, edgeB.faceB), -1.0f);
            if (!PxCvIsMinkowskiFace(normalA0, normalA1, normalB0, normalB1))
                continue;

            const PxCvVec startB = PxCvVertex(pool, b, edgeB.from);
            const PxCvVec directionB = PxCvSub(PxCvVertex(pool, b, edgeB.to), startB);
            PxCvVec axis = PxCvCross(directionA, directionB);
            const float magnitude = PxCvLength(axis);
            if (magnitude < PX_CV_PARALLEL_EPSILON * PxCvLength(directionA) * PxCvLength(directionB))
                continue;

            axis = PxCvScale(axis, 1.0f / magnitude);
            if (PxCvDot(axis, PxCvSub(startA, middleA)) < 0.0f)
                axis = PxCvScale(axis, -1.0f);

            const float separation = PxCvDot(axis, PxCvSub(startB, startA));
            if (separation > best.separation) {
                best.edgeA = i;
                best.edgeB = j;
                best.axis = axis;
                best.separation = separation;
            }
        }
    }

    return best;
}

// --- 接触の候補(4 点に減らす前)--------------------------------------------------------------------------
struct PxCvCandidate {
    PxCvVec pointA;
    PxCvVec pointB;
    float separation;  // normal · (pointB − pointA)(m)
    uint32_t feature;
};

struct PxCvCandidates {
    PxCvVec normal;  // A → B(単位)
    PxCvCandidate items[PX_CONVEX_MAX_CLIP];
    uint32_t count;
};

// 2 本の線分の一番近い点(Ericson "Real-Time Collision Detection" 5.1.9)
PX_CV_FN PxCvCandidate PxCvClosestOnSegments(PxCvVec p1, PxCvVec q1, PxCvVec p2, PxCvVec q2) {
    const PxCvVec d1 = PxCvSub(q1, p1);
    const PxCvVec d2 = PxCvSub(q2, p2);
    const PxCvVec r = PxCvSub(p1, p2);
    const float a = PxCvDot(d1, d1);
    const float e = PxCvDot(d2, d2);
    const float f = PxCvDot(d2, r);
    const float c = PxCvDot(d1, r);
    const float b = PxCvDot(d1, d2);
    const float denominator = a * e - b * b;
    float s = denominator > 1e-12f ? PxCvClamp01((b * f - c * e) / denominator) : 0.0f;
    float t = e > 0.0f ? (b * s + f) / e : 0.0f;
    if (t < 0.0f) {
        t = 0.0f;
        s = a > 0.0f ? PxCvClamp01(-c / a) : 0.0f;
    } else if (t > 1.0f) {
        t = 1.0f;
        s = a > 0.0f ? PxCvClamp01((b - c) / a) : 0.0f;
    }

    PxCvCandidate candidate;
    candidate.pointA = PxCvAdd(p1, PxCvScale(d1, s));
    candidate.pointB = PxCvAdd(p2, PxCvScale(d2, t));
    candidate.separation = 0.0f;
    candidate.feature = 0;
    return candidate;
}

// --- 面の切り抜き(Sutherland–Hodgman)-----------------------------------------------------------------------
struct PxCvPolygon {
    PxCvVec position[PX_CONVEX_MAX_CLIP];
    uint32_t tag[PX_CONVEX_MAX_CLIP];
    uint32_t count;
};

PX_CV_FN PxCvPolygon PxCvClipPolygon(PxCvPolygon polygon, PxCvVec planeNormal, float planeOffset, uint32_t clipIndex) {
    PxCvPolygon result;
    result.count = 0;
    for (uint32_t i = 0; i < polygon.count; ++i) {
        const uint32_t next = i + 1 == polygon.count ? 0 : i + 1;
        const PxCvVec start = polygon.position[i];
        const PxCvVec end = polygon.position[next];
        const float distanceStart = PxCvDot(planeNormal, start) - planeOffset;
        const float distanceEnd = PxCvDot(planeNormal, end) - planeOffset;
        if (distanceStart <= 0.0f && result.count < PX_CONVEX_MAX_CLIP) {
            result.position[result.count] = start;
            result.tag[result.count] = polygon.tag[i];
            result.count += 1;
        }

        if ((distanceStart < 0.0f) != (distanceEnd < 0.0f) && result.count < PX_CONVEX_MAX_CLIP) {
            const float t = distanceStart / (distanceStart - distanceEnd);
            result.position[result.count] = PxCvAdd(start, PxCvScale(PxCvSub(end, start), t));
            result.tag[result.count] = 0x100u | (clipIndex << 9) | (polygon.tag[i] & 0xffu);
            result.count += 1;
        }
    }

    return result;
}

// 面の接触: 参照面(reference の面 referenceFace)に相手(incident)の一番向かい合う面を切り抜く。referenceIsA なら参照が A
PX_CV_FN PxCvCandidates PxCvFaceContact(FX_IN(PxConvexPool) pool, PxCvPlaced reference, uint32_t referenceFace,
                                        PxCvPlaced incident, bool referenceIsA, float margin) {
    const PxCvVec normal = PxCvFaceNormal(pool, reference, referenceFace);
    const float offset = PxCvFaceOffset(pool, reference, referenceFace, normal);
    uint32_t incidentFace = 0;
    float mostOpposed = PX_CV_FAR;
    const uint32_t incidentFaces = PX_CV_HULL(pool, incident.hull).faceCount;
    for (uint32_t f = 0; f < incidentFaces; ++f) {
        const float along = PxCvDot(PxCvFaceNormal(pool, incident, f), normal);
        if (along < mostOpposed) {
            mostOpposed = along;
            incidentFace = f;
        }
    }

    PxCvPolygon polygon;
    polygon.count = PxCvLoopCount(pool, incident, incidentFace);
    for (uint32_t i = 0; i < polygon.count; ++i) {
        const uint32_t vertex = PxCvLoopVertex(pool, incident, incidentFace, i);
        polygon.position[i] = PxCvVertex(pool, incident, vertex);
        polygon.tag[i] = vertex;
    }

    const uint32_t sides = PxCvLoopCount(pool, reference, referenceFace);
    for (uint32_t i = 0; i < sides && polygon.count > 0; ++i) {
        const uint32_t next = i + 1 == sides ? 0 : i + 1;
        const PxCvVec start = PxCvVertex(pool, reference, PxCvLoopVertex(pool, reference, referenceFace, i));
        const PxCvVec end = PxCvVertex(pool, reference, PxCvLoopVertex(pool, reference, referenceFace, next));
        const PxCvVec side = PxCvNormalize(PxCvCross(PxCvSub(end, start), normal));
        polygon = PxCvClipPolygon(polygon, side, PxCvDot(side, start), i);
    }

    // 特徴の番号: 参照が A か(31)・丸め(29。呼ぶ側で付ける)・参照面(23〜28)・相手の面(17〜22)・頂点か切り抜きの点(0〜16)
    const uint32_t featureBase = (referenceIsA ? 1u << 31 : 0u) | ((referenceFace & 0x3fu) << 23) |
                                 ((incidentFace & 0x3fu) << 17);
    PxCvCandidates candidates;
    candidates.normal = PxCvSelect(referenceIsA, normal, PxCvScale(normal, -1.0f));
    candidates.count = 0;
    for (uint32_t i = 0; i < polygon.count; ++i) {
        const float separation = PxCvDot(normal, polygon.position[i]) - offset;
        if (separation > margin)
            continue;

        const PxCvVec onReference = PxCvSub(polygon.position[i], PxCvScale(normal, separation));
        PxCvCandidate candidate;
        candidate.pointA = PxCvSelect(referenceIsA, onReference, polygon.position[i]);
        candidate.pointB = PxCvSelect(referenceIsA, polygon.position[i], onReference);
        candidate.separation = separation;
        candidate.feature = featureBase | (polygon.tag[i] & 0x1ffffu);
        candidates.items[candidates.count] = candidate;
        candidates.count += 1;
    }

    if (candidates.count > 0)
        return candidates;

    // 切り抜きで点が残らなかった時(数値の端): 参照面へ一番深く入った相手の頂点 1 つ
    const uint32_t vertexCount = PX_CV_HULL(pool, incident.hull).vertexCount;
    uint32_t deepest = 0;
    float deepestAlong = PX_CV_FAR;
    for (uint32_t v = 0; v < vertexCount; ++v) {
        const float along = PxCvDot(normal, PxCvVertex(pool, incident, v));
        if (along < deepestAlong) {
            deepestAlong = along;
            deepest = v;
        }
    }

    const PxCvVec corner = PxCvVertex(pool, incident, deepest);
    const float separation = deepestAlong - offset;
    if (separation > margin)
        return candidates;

    const PxCvVec onReference = PxCvSub(corner, PxCvScale(normal, separation));
    PxCvCandidate candidate;
    candidate.pointA = PxCvSelect(referenceIsA, onReference, corner);
    candidate.pointB = PxCvSelect(referenceIsA, corner, onReference);
    candidate.separation = separation;
    candidate.feature = featureBase | 0xffffu;
    candidates.items[0] = candidate;
    candidates.count = 1;
    return candidates;
}

// 芯(凸包)どうしの当たり。margin は丸めを足した余裕(m)
PX_CV_FN PxCvCandidates PxCvCollideCores(FX_IN(PxConvexPool) pool, PxCvPlaced a, PxCvPlaced b, float margin) {
    PxCvCandidates none;
    none.normal = PxCvMake(0.0f, 0.0f, 0.0f);
    none.count = 0;

    const PxCvFaceQuery faceA = PxCvQueryFaces(pool, a, b);
    if (faceA.separation > margin)
        return none;

    const PxCvFaceQuery faceB = PxCvQueryFaces(pool, b, a);
    if (faceB.separation > margin)
        return none;

    const PxCvEdgeQuery edge = PxCvQueryEdges(pool, a, b);
    if (edge.separation > margin)
        return none;

    const float faceSeparation = faceA.separation > faceB.separation ? faceA.separation : faceB.separation;
    if (edge.edgeA != PX_CONVEX_NONE && edge.separation > faceSeparation + PX_CV_EDGE_PREFERENCE) {
        const PxConvexEdge edgeA = PX_CV_EDGE(pool, PX_CV_HULL(pool, a.hull).firstEdge + edge.edgeA);
        const PxConvexEdge edgeB = PX_CV_EDGE(pool, PX_CV_HULL(pool, b.hull).firstEdge + edge.edgeB);
        PxCvCandidate candidate = PxCvClosestOnSegments(PxCvVertex(pool, a, edgeA.from), PxCvVertex(pool, a, edgeA.to),
                                                        PxCvVertex(pool, b, edgeB.from), PxCvVertex(pool, b, edgeB.to));
        candidate.separation = PxCvDot(edge.axis, PxCvSub(candidate.pointB, candidate.pointA));
        candidate.feature = 0x40000000u | ((edge.edgeA & 0x7fu) << 12) | (edge.edgeB & 0x7fu);
        PxCvCandidates result;
        result.normal = edge.axis;
        result.items[0] = candidate;
        result.count = 1;
        return result;
    }

    if (faceA.separation + PX_CV_FACE_PREFERENCE >= faceB.separation)
        return PxCvFaceContact(pool, a, faceA.face, b, true, margin);

    return PxCvFaceContact(pool, b, faceB.face, a, false, margin);
}

// --- 4 点に減らす: 一番深い点・そこから一番遠い点・三角形を一番広げる点・三角形の外へ一番出る点(試作の ReducePoints)-----
PX_CV_FN float PxCvSignedArea(PxCvVec normal, PxCvVec a, PxCvVec b, PxCvVec c) {
    return PxCvDot(normal, PxCvCross(PxCvSub(b, a), PxCvSub(c, a)));
}

PX_CV_FN PxCvCandidates PxCvReduce(PxCvCandidates candidates) {
    if (candidates.count <= PX_MAX_CONTACT_POINTS)
        return candidates;

    uint32_t first = 0;
    for (uint32_t i = 1; i < candidates.count; ++i) {
        if (candidates.items[i].separation < candidates.items[first].separation)
            first = i;
    }

    const PxCvVec origin = candidates.items[first].pointA;
    uint32_t second = first;
    float farthest = -1.0f;
    for (uint32_t i = 0; i < candidates.count; ++i) {
        const PxCvVec offset = PxCvSub(candidates.items[i].pointA, origin);
        if (PxCvDot(offset, offset) > farthest) {
            farthest = PxCvDot(offset, offset);
            second = i;
        }
    }

    const PxCvVec normal = candidates.normal;
    const PxCvVec secondPoint = candidates.items[second].pointA;
    uint32_t third = first;
    float widest = 0.0f;
    for (uint32_t i = 0; i < candidates.count; ++i) {
        float area = PxCvSignedArea(normal, origin, secondPoint, candidates.items[i].pointA);
        area = area < 0.0f ? -area : area;
        if (area > widest) {
            widest = area;
            third = i;
        }
    }

    PxCvCandidates reduced;
    reduced.normal = normal;
    reduced.items[0] = candidates.items[first];
    reduced.items[1] = candidates.items[second];
    reduced.count = 2;
    if (third == first)
        return reduced;

    reduced.items[2] = candidates.items[third];
    reduced.count = 3;
    const PxCvVec thirdPoint = candidates.items[third].pointA;
    const float orientation = PxCvSignedArea(normal, origin, secondPoint, thirdPoint) > 0.0f ? 1.0f : -1.0f;
    uint32_t fourth = first;
    float outside = 0.0f;
    for (uint32_t i = 0; i < candidates.count; ++i) {
        const PxCvVec at = candidates.items[i].pointA;
        const float sideA = PxCvSignedArea(normal, origin, secondPoint, at) * orientation;
        const float sideB = PxCvSignedArea(normal, secondPoint, thirdPoint, at) * orientation;
        const float sideC = PxCvSignedArea(normal, thirdPoint, origin, at) * orientation;
        float least = sideA < sideB ? sideA : sideB;
        least = sideC < least ? sideC : least;
        if (least < outside) {
            outside = least;
            fourth = i;
        }
    }

    if (fourth != first) {
        reduced.items[3] = candidates.items[fourth];
        reduced.count = 4;
    }

    return reduced;
}

// --- 入口: 丸めた凸どうしの当たり(凸包の番号・整数の姿勢・余裕 2^-20 m)→ 整数の接触(箱どうしと同じ形)---------------
// 丸めのある組(丸めの和 > 0)の点には PX_FEATURE_ROUNDED を付ける(転がりの行はその点だけ。D-748)
PX_CV_FN PxContactGeometry PxCollideConvex(FX_IN(PxConvexPool) pool, uint32_t hullA, PxBox poseA, uint32_t hullB,
                                           PxBox poseB, int64_t margin) {
    PxContactGeometry contact = PX_ZERO(PxContactGeometry);
    const PxVec3 origin = poseA.center;
    const PxCvPlaced a = PxCvPlace(hullA, poseA, origin);
    const PxCvPlaced b = PxCvPlace(hullB, poseB, origin);
    const int64_t roundingUnits = PX_CV_HULL(pool, hullA).rounding + PX_CV_HULL(pool, hullB).rounding;
    const float roundingA = (float)PX_CV_HULL(pool, hullA).rounding * PX_CV_METERS_PER_UNIT;
    const float roundingB = (float)PX_CV_HULL(pool, hullB).rounding * PX_CV_METERS_PER_UNIT;
    const float marginMeters = (float)margin * PX_CV_METERS_PER_UNIT;
    const PxCvCandidates candidates = PxCvReduce(PxCvCollideCores(pool, a, b, marginMeters + roundingA + roundingB));
    if (candidates.count == 0)
        return contact;

    const uint32_t roundedBit = roundingUnits > 0 ? PX_FEATURE_ROUNDED : 0u;
    const PxCvVec normal = candidates.normal;
    contact.normal = PxCvToRotation(normal);
    for (uint32_t k = 0; k < candidates.count; ++k) {
        const PxCvCandidate candidate = candidates.items[k];
        const PxCvVec pointA = PxCvAdd(candidate.pointA, PxCvScale(normal, roundingA));
        const PxCvVec pointB = PxCvSub(candidate.pointB, PxCvScale(normal, roundingB));
        contact.points[k].pointA = PxAdd(PxCvToUnits(pointA), origin);
        contact.points[k].pointB = PxAdd(PxCvToUnits(pointB), origin);
        contact.points[k].separation = PxCvToInteger(candidate.separation - roundingA - roundingB,
                                                     PX_CV_UNITS_PER_METER);
        contact.points[k].feature = (candidate.feature & ~PX_FEATURE_ROUNDED) | roundedBit;
    }

    contact.count = candidates.count;
    return contact;
}

// =================================================================================================================
// --- GPU: 凸の組 1 つ = 1 グループ(T-1591。試作 tools/physics_lab/convex_contact_gpu.hlsl の形)-------------------------
// 置く・面の問い・辺の問いはスレッドで分け、選ぶ所は groupshared に並べたスレッドごとの一番を全部のスレッドが同じ順に見る
// (ウェーブの大きさに依らない・同じ値なら番号の小さい方 = 上の 1 スレッドの版と同じ選び)。切り抜き・4 点に減らす・整数へ戻すは
// スレッド 0 だけが groupshared の上で(局所の配列を作らない = DXIL の alloca を増やさない)。計算の順は上の 1 スレッドの版と同じ。
// バリアはグループで一様な所だけ(飛ばす問いは仕事の数を 0 にして、バリアは全部のスレッドが通る)。
// 池のマクロの pool の引数は GPU では使わない(0u を渡す)。
#ifndef __cplusplus
static const uint32_t PX_CV_GROUP_THREADS = 32;

groupshared PxCvVec g_cvVertices[2][PX_CONVEX_MAX_VERTICES];  // [0] A・[1] B(A の中心からの相対。m)
groupshared PxCvVec g_cvNormals[2][PX_CONVEX_MAX_FACES];
groupshared float g_cvOffsets[2][PX_CONVEX_MAX_FACES];
groupshared PxConvexEdge g_cvEdges[2][PX_CONVEX_MAX_EDGES];
groupshared float g_cvBestSeparation[PX_CV_GROUP_THREADS];  // スレッドごとの一番(面の問い・辺の問い)
groupshared uint32_t g_cvBestKey[PX_CV_GROUP_THREADS];
groupshared PxCvVec g_cvBestAxis[PX_CV_GROUP_THREADS];
groupshared PxCvVec g_cvPolygon[2][PX_CONVEX_MAX_CLIP];  // 切り抜きの 2 枚(交互に)
groupshared uint32_t g_cvPolygonTag[2][PX_CONVEX_MAX_CLIP];
groupshared PxCvCandidate g_cvCandidates[PX_CONVEX_MAX_CLIP];
groupshared PxContactGeometry g_cvContact;  // 出口(スレッド 0 が書く)

// --- 置く(頂点・辺 → バリア → 面)-------------------------------------------------------------------------------
void PxCvPlaceVerticesInGroup(uint32_t side, PxCvPlaced placed, PxConvexHull hull, uint32_t lane) {
    PxConvexPool pool;
    pool.unused = 0;
    for (uint32_t v = lane; v < hull.vertexCount; v += PX_CV_GROUP_THREADS)
        g_cvVertices[side][v] = PxCvVertex(pool, placed, v);

    for (uint32_t e = lane; e < hull.edgeCount; e += PX_CV_GROUP_THREADS)
        g_cvEdges[side][e] = PX_CV_EDGE(0u, hull.firstEdge + e);
}

void PxCvPlaceFacesInGroup(uint32_t side, PxCvPlaced placed, PxConvexHull hull, uint32_t lane) {
    PxConvexPool pool;
    pool.unused = 0;
    for (uint32_t f = lane; f < hull.faceCount; f += PX_CV_GROUP_THREADS) {
        const PxCvVec normal = PxCvFaceNormal(pool, placed, f);
        g_cvNormals[side][f] = normal;
        g_cvOffsets[side][f] = PxCvDot(normal, g_cvVertices[side][PxCvLoopVertex(pool, placed, f, 0)]);
    }
}

// --- スレッドごとの一番から 1 つ選ぶ(一番大きい離れ・同じなら小さい番号。全部のスレッドが同じ答え)-------------------
struct PxCvPick {
    float separation;
    uint32_t key;
    uint32_t lane;
};

PxCvPick PxCvPickInGroup() {
    PxCvPick pick;
    pick.separation = -PX_CV_FAR;
    pick.key = PX_CONVEX_NONE;
    pick.lane = 0;
    for (uint32_t l = 0; l < PX_CV_GROUP_THREADS; ++l) {
        const float separation = g_cvBestSeparation[l];
        const uint32_t key = g_cvBestKey[l];
        if (separation > pick.separation || (separation == pick.separation && key < pick.key)) {
            pick.separation = separation;
            pick.key = key;
            pick.lane = l;
        }
    }

    return pick;
}

// --- 面の問い(PxCvQueryFaces と同じ。self の面ごとに相手の一番深い頂点)。faceCount = 0 なら問わない --------------------
PxCvFaceQuery PxCvQueryFacesInGroup(uint32_t self, uint32_t faceCount, uint32_t vertexCount, uint32_t lane) {
    const uint32_t other = 1 - self;
    float best = -PX_CV_FAR;
    uint32_t bestFace = PX_CONVEX_NONE;
    for (uint32_t f = lane; f < faceCount; f += PX_CV_GROUP_THREADS) {
        const PxCvVec normal = g_cvNormals[self][f];
        const float offset = g_cvOffsets[self][f];
        float deepest = PX_CV_FAR;
        for (uint32_t v = 0; v < vertexCount; ++v) {
            const float along = PxCvDot(normal, g_cvVertices[other][v]) - offset;
            deepest = along < deepest ? along : deepest;
        }

        if (deepest > best) {
            best = deepest;
            bestFace = f;
        }
    }

    g_cvBestSeparation[lane] = best;
    g_cvBestKey[lane] = bestFace;
    GroupMemoryBarrierWithGroupSync();

    const PxCvPick pick = PxCvPickInGroup();
    GroupMemoryBarrierWithGroupSync();  // 次の問いが一番の並びを書く前に、全部のスレッドが読み終える

    PxCvFaceQuery query;
    query.face = pick.key;
    query.separation = pick.separation;
    return query;
}

// --- 辺の問い(PxCvQueryEdges と同じ。A の辺 × B の辺を番号 i × countB + j で分ける)。edgeCountA = 0 なら問わない ------
PxCvEdgeQuery PxCvQueryEdgesInGroup(PxCvVec middleA, uint32_t edgeCountA, uint32_t edgeCountB, uint32_t lane) {
    float best = -PX_CV_FAR;
    uint32_t bestKey = PX_CONVEX_NONE;
    PxCvVec bestAxis = PxCvMake(0.0f, 0.0f, 0.0f);
    const uint32_t pairCount = edgeCountA * edgeCountB;
    for (uint32_t key = lane; key < pairCount; key += PX_CV_GROUP_THREADS) {
        const uint32_t i = key / edgeCountB;
        const PxConvexEdge edgeA = g_cvEdges[0][i];
        const PxConvexEdge edgeB = g_cvEdges[1][key - i * edgeCountB];
        const PxCvVec normalA0 = g_cvNormals[0][edgeA.faceA];
        const PxCvVec normalA1 = g_cvNormals[0][edgeA.faceB];
        const PxCvVec normalB0 = PxCvScale(g_cvNormals[1][edgeB.faceA], -1.0f);
        const PxCvVec normalB1 = PxCvScale(g_cvNormals[1][edgeB.faceB], -1.0f);
        if (!PxCvIsMinkowskiFace(normalA0, normalA1, normalB0, normalB1))
            continue;

        const PxCvVec startA = g_cvVertices[0][edgeA.from];
        const PxCvVec directionA = PxCvSub(g_cvVertices[0][edgeA.to], startA);
        const PxCvVec startB = g_cvVertices[1][edgeB.from];
        const PxCvVec directionB = PxCvSub(g_cvVertices[1][edgeB.to], startB);
        PxCvVec axis = PxCvCross(directionA, directionB);
        const float magnitude = PxCvLength(axis);
        if (magnitude < PX_CV_PARALLEL_EPSILON * PxCvLength(directionA) * PxCvLength(directionB))
            continue;

        axis = PxCvScale(axis, 1.0f / magnitude);
        if (PxCvDot(axis, PxCvSub(startA, middleA)) < 0.0f)
            axis = PxCvScale(axis, -1.0f);

        const float separation = PxCvDot(axis, PxCvSub(startB, startA));
        if (separation > best) {
            best = separation;
            bestKey = key;
            bestAxis = axis;
        }
    }

    g_cvBestSeparation[lane] = best;
    g_cvBestKey[lane] = bestKey;
    g_cvBestAxis[lane] = bestAxis;
    GroupMemoryBarrierWithGroupSync();

    const PxCvPick pick = PxCvPickInGroup();
    PxCvEdgeQuery query;
    query.edgeA = PX_CONVEX_NONE;
    query.edgeB = PX_CONVEX_NONE;
    query.axis = g_cvBestAxis[pick.lane];
    query.separation = pick.separation;
    if (pick.key != PX_CONVEX_NONE) {
        query.edgeA = pick.key / edgeCountB;
        query.edgeB = pick.key - query.edgeA * edgeCountB;
    }

    GroupMemoryBarrierWithGroupSync();
    return query;
}

// --- スレッド 0: 面の切り抜きの 1 回(PxCvClipPolygon と同じ。g_cvPolygon の from → 1 − from)。残った点の数 ------------------
uint32_t PxCvClipInGroup(uint32_t from, uint32_t count, PxCvVec planeNormal, float planeOffset, uint32_t clipIndex) {
    const uint32_t to = 1 - from;
    uint32_t written = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t next = i + 1 == count ? 0 : i + 1;
        const PxCvVec start = g_cvPolygon[from][i];
        const PxCvVec end = g_cvPolygon[from][next];
        const float distanceStart = PxCvDot(planeNormal, start) - planeOffset;
        const float distanceEnd = PxCvDot(planeNormal, end) - planeOffset;
        if (distanceStart <= 0.0f && written < PX_CONVEX_MAX_CLIP) {
            g_cvPolygon[to][written] = start;
            g_cvPolygonTag[to][written] = g_cvPolygonTag[from][i];
            written += 1;
        }

        if ((distanceStart < 0.0f) != (distanceEnd < 0.0f) && written < PX_CONVEX_MAX_CLIP) {
            const float t = distanceStart / (distanceStart - distanceEnd);
            g_cvPolygon[to][written] = PxCvAdd(start, PxCvScale(PxCvSub(end, start), t));
            g_cvPolygonTag[to][written] = 0x100u | (clipIndex << 9) | (g_cvPolygonTag[from][i] & 0xffu);
            written += 1;
        }
    }

    return written;
}

// --- スレッド 0: 面の接触(PxCvFaceContact と同じ)。候補を g_cvCandidates に書き、数を返す。normalOut は A → B ---------------
uint32_t PxCvFaceContactInGroup(uint32_t referenceSide, uint32_t referenceFace, PxConvexHull referenceHull,
                                PxConvexHull incidentHull, float margin, out PxCvVec normalOut) {
    const bool referenceIsA = referenceSide == 0;
    const uint32_t incidentSide = 1 - referenceSide;
    const PxCvVec normal = g_cvNormals[referenceSide][referenceFace];
    const float offset = g_cvOffsets[referenceSide][referenceFace];
    normalOut = PxCvSelect(referenceIsA, normal, PxCvScale(normal, -1.0f));

    uint32_t incidentFace = 0;
    float mostOpposed = PX_CV_FAR;
    for (uint32_t f = 0; f < incidentHull.faceCount; ++f) {
        const float along = PxCvDot(g_cvNormals[incidentSide][f], normal);
        if (along < mostOpposed) {
            mostOpposed = along;
            incidentFace = f;
        }
    }

    const PxConvexFace incident = PX_CV_FACE(0u, incidentHull.firstFace + incidentFace);
    uint32_t count = incident.loopCount;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t vertex = PX_CV_LOOP(0u, incident.firstLoop + i);
        g_cvPolygon[0][i] = g_cvVertices[incidentSide][vertex];
        g_cvPolygonTag[0][i] = vertex;
    }

    const PxConvexFace reference = PX_CV_FACE(0u, referenceHull.firstFace + referenceFace);
    uint32_t current = 0;
    for (uint32_t i = 0; i < reference.loopCount && count > 0; ++i) {
        const uint32_t next = i + 1 == reference.loopCount ? 0 : i + 1;
        const PxCvVec start = g_cvVertices[referenceSide][PX_CV_LOOP(0u, reference.firstLoop + i)];
        const PxCvVec end = g_cvVertices[referenceSide][PX_CV_LOOP(0u, reference.firstLoop + next)];
        const PxCvVec side = PxCvNormalize(PxCvCross(PxCvSub(end, start), normal));
        count = PxCvClipInGroup(current, count, side, PxCvDot(side, start), i);
        current = 1 - current;
    }

    // 特徴の番号は PxCvFaceContact と同じ並び
    const uint32_t featureBase = (referenceIsA ? 1u << 31 : 0u) | ((referenceFace & 0x3fu) << 23) |
                                 ((incidentFace & 0x3fu) << 17);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const PxCvVec at = g_cvPolygon[current][i];
        const float separation = PxCvDot(normal, at) - offset;
        if (separation > margin)
            continue;

        const PxCvVec onReference = PxCvSub(at, PxCvScale(normal, separation));
        PxCvCandidate candidate;
        candidate.pointA = PxCvSelect(referenceIsA, onReference, at);
        candidate.pointB = PxCvSelect(referenceIsA, at, onReference);
        candidate.separation = separation;
        candidate.feature = featureBase | (g_cvPolygonTag[current][i] & 0x1ffffu);
        g_cvCandidates[kept] = candidate;
        kept += 1;
    }

    if (kept > 0)
        return kept;

    // 切り抜きで点が残らなかった時(数値の端): 参照面へ一番深く入った相手の頂点 1 つ
    uint32_t deepest = 0;
    float deepestAlong = PX_CV_FAR;
    for (uint32_t v = 0; v < incidentHull.vertexCount; ++v) {
        const float along = PxCvDot(normal, g_cvVertices[incidentSide][v]);
        if (along < deepestAlong) {
            deepestAlong = along;
            deepest = v;
        }
    }

    const PxCvVec corner = g_cvVertices[incidentSide][deepest];
    const float separation = deepestAlong - offset;
    if (separation > margin)
        return 0;

    const PxCvVec onReference = PxCvSub(corner, PxCvScale(normal, separation));
    PxCvCandidate candidate;
    candidate.pointA = PxCvSelect(referenceIsA, onReference, corner);
    candidate.pointB = PxCvSelect(referenceIsA, corner, onReference);
    candidate.separation = separation;
    candidate.feature = featureBase | 0xffffu;
    g_cvCandidates[0] = candidate;
    return 1;
}

// --- スレッド 0: 4 点に減らす(PxCvReduce と同じ選び・同じ並び)。選んだ候補の番号を chosen0〜3 に、数を返す -----------------
struct PxCvChosen {
    uint32_t count;
    uint32_t index0;
    uint32_t index1;
    uint32_t index2;
    uint32_t index3;
};

PxCvChosen PxCvReduceInGroup(uint32_t count, PxCvVec normal) {
    PxCvChosen chosen;
    chosen.count = count;
    chosen.index0 = 0;
    chosen.index1 = 1;
    chosen.index2 = 2;
    chosen.index3 = 3;
    if (count <= PX_MAX_CONTACT_POINTS)
        return chosen;

    uint32_t first = 0;
    for (uint32_t i = 1; i < count; ++i) {
        if (g_cvCandidates[i].separation < g_cvCandidates[first].separation)
            first = i;
    }

    const PxCvVec origin = g_cvCandidates[first].pointA;
    uint32_t second = first;
    float farthest = -1.0f;
    for (uint32_t i = 0; i < count; ++i) {
        const PxCvVec offset = PxCvSub(g_cvCandidates[i].pointA, origin);
        if (PxCvDot(offset, offset) > farthest) {
            farthest = PxCvDot(offset, offset);
            second = i;
        }
    }

    const PxCvVec secondPoint = g_cvCandidates[second].pointA;
    uint32_t third = first;
    float widest = 0.0f;
    for (uint32_t i = 0; i < count; ++i) {
        float area = PxCvSignedArea(normal, origin, secondPoint, g_cvCandidates[i].pointA);
        area = area < 0.0f ? -area : area;
        if (area > widest) {
            widest = area;
            third = i;
        }
    }

    chosen.index0 = first;
    chosen.index1 = second;
    chosen.count = 2;
    if (third == first)
        return chosen;

    chosen.index2 = third;
    chosen.count = 3;
    const PxCvVec thirdPoint = g_cvCandidates[third].pointA;
    const float orientation = PxCvSignedArea(normal, origin, secondPoint, thirdPoint) > 0.0f ? 1.0f : -1.0f;
    uint32_t fourth = first;
    float outside = 0.0f;
    for (uint32_t i = 0; i < count; ++i) {
        const PxCvVec at = g_cvCandidates[i].pointA;
        const float sideA = PxCvSignedArea(normal, origin, secondPoint, at) * orientation;
        const float sideB = PxCvSignedArea(normal, secondPoint, thirdPoint, at) * orientation;
        const float sideC = PxCvSignedArea(normal, thirdPoint, origin, at) * orientation;
        float least = sideA < sideB ? sideA : sideB;
        least = sideC < least ? sideC : least;
        if (least < outside) {
            outside = least;
            fourth = i;
        }
    }

    if (fourth != first) {
        chosen.index3 = fourth;
        chosen.count = 4;
    }

    return chosen;
}

// --- スレッド 0: 選んだ候補を整数の接触へ(PxCollideConvex の出口と同じ)-------------------------------------------------
void PxCvWriteContactInGroup(PxCvChosen chosen, PxCvVec normal, float roundingA, float roundingB, PxVec3 origin,
                             uint32_t roundedBit) {
    g_cvContact.normal = PxCvToRotation(normal);
    for (uint32_t k = 0; k < chosen.count; ++k) {
        const uint32_t index = k == 0 ? chosen.index0
                                      : (k == 1 ? chosen.index1 : (k == 2 ? chosen.index2 : chosen.index3));
        const PxCvCandidate candidate = g_cvCandidates[index];
        const PxCvVec pointA = PxCvAdd(candidate.pointA, PxCvScale(normal, roundingA));
        const PxCvVec pointB = PxCvSub(candidate.pointB, PxCvScale(normal, roundingB));
        g_cvContact.points[k].pointA = PxAdd(PxCvToUnits(pointA), origin);
        g_cvContact.points[k].pointB = PxAdd(PxCvToUnits(pointB), origin);
        g_cvContact.points[k].separation = PxCvToInteger(candidate.separation - roundingA - roundingB,
                                                         PX_CV_UNITS_PER_METER);
        g_cvContact.points[k].feature = (candidate.feature & ~PX_FEATURE_ROUNDED) | roundedBit;
    }

    g_cvContact.count = chosen.count;
}

// --- 入口(GPU): 丸めた凸どうしの当たり(PxCollideConvex と同じ形の接触)を g_cvContact へ。グループの全部のスレッドが呼ぶ。
// 書くのはスレッド 0 で、呼んだ側はスレッド 0 が g_cvContact を読む(同じスレッドなのでバリアは要らない)---------------------
void PxCollideConvexInGroup(uint32_t hullA, PxBox poseA, uint32_t hullB, PxBox poseB, int64_t margin, uint32_t lane) {
    const PxVec3 origin = poseA.center;
    const PxCvPlaced a = PxCvPlace(hullA, poseA, origin);
    const PxCvPlaced b = PxCvPlace(hullB, poseB, origin);
    const PxConvexHull shapeA = PX_CV_HULL(0u, hullA);
    const PxConvexHull shapeB = PX_CV_HULL(0u, hullB);
    PxCvPlaceVerticesInGroup(0, a, shapeA, lane);
    PxCvPlaceVerticesInGroup(1, b, shapeB, lane);
    GroupMemoryBarrierWithGroupSync();
    PxCvPlaceFacesInGroup(0, a, shapeA, lane);
    PxCvPlaceFacesInGroup(1, b, shapeB, lane);
    GroupMemoryBarrierWithGroupSync();

    // --- 問い(PxCvCollideCores と同じ順。離れていれば後ろの問いは仕事 0 で通す)---
    const float roundingA = (float)shapeA.rounding * PX_CV_METERS_PER_UNIT;
    const float roundingB = (float)shapeB.rounding * PX_CV_METERS_PER_UNIT;
    const float coreMargin = (float)margin * PX_CV_METERS_PER_UNIT + roundingA + roundingB;
    const PxCvFaceQuery faceA = PxCvQueryFacesInGroup(0, shapeA.faceCount, shapeB.vertexCount, lane);
    const bool nearA = faceA.separation <= coreMargin;
    const PxCvFaceQuery faceB = PxCvQueryFacesInGroup(1, nearA ? shapeB.faceCount : 0, shapeA.vertexCount, lane);
    const bool nearB = nearA && faceB.separation <= coreMargin;
    PxConvexPool pool;
    pool.unused = 0;
    const PxCvEdgeQuery edge = PxCvQueryEdgesInGroup(PxCvMiddle(pool, a), nearB ? shapeA.edgeCount : 0,
                                                     shapeB.edgeCount, lane);
    if (lane != 0)
        return;

    g_cvContact = PX_ZERO(PxContactGeometry);
    if (!nearB || edge.separation > coreMargin)
        return;

    // --- スレッド 0: 辺どうしなら一番近い 2 点、面なら切り抜き → 4 点に減らす → 整数へ ---
    const float faceSeparation = faceA.separation > faceB.separation ? faceA.separation : faceB.separation;
    uint32_t count = 0;
    PxCvVec normal = PxCvMake(0.0f, 0.0f, 0.0f);
    if (edge.edgeA != PX_CONVEX_NONE && edge.separation > faceSeparation + PX_CV_EDGE_PREFERENCE) {
        const PxConvexEdge edgeA = g_cvEdges[0][edge.edgeA];
        const PxConvexEdge edgeB = g_cvEdges[1][edge.edgeB];
        PxCvCandidate candidate = PxCvClosestOnSegments(g_cvVertices[0][edgeA.from], g_cvVertices[0][edgeA.to],
                                                        g_cvVertices[1][edgeB.from], g_cvVertices[1][edgeB.to]);
        candidate.separation = PxCvDot(edge.axis, PxCvSub(candidate.pointB, candidate.pointA));
        candidate.feature = 0x40000000u | ((edge.edgeA & 0x7fu) << 12) | (edge.edgeB & 0x7fu);
        g_cvCandidates[0] = candidate;
        count = 1;
        normal = edge.axis;
    } else if (faceA.separation + PX_CV_FACE_PREFERENCE >= faceB.separation) {
        count = PxCvFaceContactInGroup(0, faceA.face, shapeA, shapeB, coreMargin, normal);
    } else {
        count = PxCvFaceContactInGroup(1, faceB.face, shapeB, shapeA, coreMargin, normal);
    }

    if (count == 0)
        return;

    const uint32_t roundedBit = shapeA.rounding + shapeB.rounding > 0 ? PX_FEATURE_ROUNDED : 0u;
    PxCvWriteContactInGroup(PxCvReduceInGroup(count, normal), normal, roundingA, roundingB, origin, roundedBit);
}
#endif  // !__cplusplus

PX_NAMESPACE_END

#endif  // BICAMERAL_PHYSICS_CONVEX_CONTACT_HLSLI
