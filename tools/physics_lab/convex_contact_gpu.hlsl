// convex_contact_gpu.hlsl — 丸めた凸の当たり(T-1503 の roundedpc)の GPU の費用の測り(T-1546。捨てる試作)。
// convex_collision.cpp の CollideCores + 丸め + 4 点に減らすを、凸の組 1 つ = 1 ウェーブ(32 スレッド)で走らせる。
// 入力: 凸の表(局所の頂点・面・辺・面の頂点の輪)と、凸の組(置き方・余裕)。出力: 組ごとの接触(法線・点 4 つまで・一番深い離れ)。
// 浮動小数点(float)で書く(ツールなので float_check の外)。エンジンの本番は整数で書く(費用の換算は T-1546 のチケット)。
// 1 ウェーブの中の仕事: ① 頂点と面を置く(頂点・面ごと)② A の面の問い ③ B の面の問い(面ごとに相手の頂点を全部)
// ④ 辺の組の問い(Gauss の地図で絞る。A の辺 × B の辺をウェーブで分ける)⑤ 面の切り抜きと 4 点に減らすはレーン 0 だけ

#define LANES 32
#define MAX_VERTICES 32
#define MAX_FACES 64
#define MAX_EDGES 96
#define MAX_POLYGON 96
#define NO_FACE 0xffffffffu

static const float EDGE_PREFERENCE = 0.002f;
static const float FACE_PREFERENCE = 0.0005f;
static const float PARALLEL_EPSILON = 1e-6f;

struct HullInfo {
    uint vertexStart;
    uint vertexCount;
    uint faceStart;
    uint faceCount;
    uint edgeStart;
    uint edgeCount;
    uint pad0;
    uint pad1;
    float3 center;  // 頂点の平均(局所。centroid は HLSL の予約語)
    float rounding;
};

struct Face {
    float3 normal;
    float offset;
    uint loopStart;
    uint loopCount;
    uint pad0;
    uint pad1;
};

struct Pair {
    uint hullA;
    uint hullB;
    float margin;
    float pad;
    float4 positionA;
    float4 rotationA[3];
    float4 positionB;
    float4 rotationB[3];
};

struct Contact {
    float4 normalCount;  // xyz 法線(A → B)・w 点の数
    float4 deepest;      // x 一番深い離れ・y 選んだ形(0 なし・1 A の面・2 B の面・3 辺)
    float4 pointA[4];    // xyz A の表面の点・w 離れ
    float4 pointB[4];
};

RWStructuredBuffer<float4> g_vertices : register(u0);
RWStructuredBuffer<Face> g_faces : register(u1);
RWStructuredBuffer<uint4> g_edges : register(u2);  // from・to・faceA・faceB(faceB = NO_FACE なら飛ばす)
RWStructuredBuffer<uint> g_loops : register(u3);
RWStructuredBuffer<HullInfo> g_hulls : register(u4);
RWStructuredBuffer<Pair> g_pairs : register(u5);
RWStructuredBuffer<Contact> g_contacts : register(u6);

cbuffer Constants : register(b0) {
    uint g_pairCount;
    uint g_pairStride;  // 組の表を何回くり返して並べるか(同じ組を並べて数を増やす)
};

groupshared float3 gs_vertices[2][MAX_VERTICES];
groupshared float4 gs_planes[2][MAX_FACES];
groupshared uint4 gs_edges[2][MAX_EDGES];
groupshared float3 gs_polygon[2][MAX_POLYGON];
groupshared uint gs_polygonCount[2];

float3 Rotate(float4 rotation[3], float3 v) {
    return float3(dot(rotation[0].xyz, v), dot(rotation[1].xyz, v), dot(rotation[2].xyz, v));
}

// --- ① 置く ---
void PlaceHull(uint side, HullInfo hull, float4 position, float4 rotation[3], uint lane) {
    for (uint v = lane; v < hull.vertexCount; v += LANES)
        gs_vertices[side][v] = position.xyz + Rotate(rotation, g_vertices[hull.vertexStart + v].xyz);
    for (uint e = lane; e < hull.edgeCount; e += LANES)
        gs_edges[side][e] = g_edges[hull.edgeStart + e];
    GroupMemoryBarrierWithGroupSync();

    for (uint f = lane; f < hull.faceCount; f += LANES) {
        const Face face = g_faces[hull.faceStart + f];
        const float3 normal = Rotate(rotation, face.normal);
        gs_planes[side][f] = float4(normal, dot(normal, gs_vertices[side][g_loops[face.loopStart]]));
    }
}

// --- ②③ 面の問い: side の面ごとに相手の一番深い頂点。一番大きい離れと、その面(同じ値なら番号の小さい方)---
void QueryFaces(uint side, HullInfo self, HullInfo other, uint lane, out float separation, out uint face) {
    float best = -1e30f;
    uint bestFace = NO_FACE;
    for (uint f = lane; f < self.faceCount; f += LANES) {
        const float4 plane = gs_planes[side][f];
        float deepest = 1e30f;
        for (uint v = 0; v < other.vertexCount; ++v)
            deepest = min(deepest, dot(plane.xyz, gs_vertices[1 - side][v]) - plane.w);
        if (deepest > best) {
            best = deepest;
            bestFace = f;
        }
    }

    separation = WaveActiveMax(best);
    face = WaveActiveMin(best == separation ? bestFace : NO_FACE);
}

bool IsMinkowskiFace(float3 a, float3 b, float3 c, float3 d) {
    const float3 bxa = cross(b, a);
    const float3 dxc = cross(d, c);
    const float cba = dot(c, bxa);
    const float dba = dot(d, bxa);
    const float adc = dot(a, dxc);
    const float bdc = dot(b, dxc);
    return cba * dba < 0 && adc * bdc < 0 && cba * bdc > 0;
}

// --- ④ 辺の組の問い ---
void QueryEdges(HullInfo a, HullInfo b, float3 centerA, uint lane, out float separation, out uint key,
                out float3 axisOut) {
    float best = -1e30f;
    uint bestKey = NO_FACE;
    float3 bestAxis = 0;
    for (uint i = 0; i < a.edgeCount; ++i) {
        const uint4 edgeA = gs_edges[0][i];
        if (edgeA.w == NO_FACE)
            continue;

        const float3 normalA0 = gs_planes[0][edgeA.z].xyz;
        const float3 normalA1 = gs_planes[0][edgeA.w].xyz;
        const float3 pointA = gs_vertices[0][edgeA.x];
        const float3 directionA = gs_vertices[0][edgeA.y] - pointA;
        for (uint j = lane; j < b.edgeCount; j += LANES) {
            const uint4 edgeB = gs_edges[1][j];
            if (edgeB.w == NO_FACE)
                continue;

            if (!IsMinkowskiFace(normalA0, normalA1, -gs_planes[1][edgeB.z].xyz, -gs_planes[1][edgeB.w].xyz))
                continue;

            const float3 pointB = gs_vertices[1][edgeB.x];
            const float3 directionB = gs_vertices[1][edgeB.y] - pointB;
            float3 axis = cross(directionA, directionB);
            const float axisLength = length(axis);
            if (axisLength < PARALLEL_EPSILON * length(directionA) * length(directionB))
                continue;

            axis /= axisLength;
            if (dot(axis, pointA - centerA) < 0)
                axis = -axis;

            const float candidate = dot(axis, pointB - pointA);
            if (candidate > best) {
                best = candidate;
                bestKey = i * MAX_EDGES + j;
                bestAxis = axis;
            }
        }
    }

    separation = WaveActiveMax(best);
    key = WaveActiveMin(best == separation ? bestKey : NO_FACE);
    const uint winner = WaveActiveMin(best == separation && bestKey == key ? lane : LANES);
    axisOut = WaveReadLaneAt(bestAxis, winner < LANES ? winner : 0);
}

// --- ⑤ 2 本の線分の一番近い点(レーン 0)---
void ClosestOnSegments(float3 p1, float3 q1, float3 p2, float3 q2, out float3 onFirst, out float3 onSecond) {
    const float3 d1 = q1 - p1;
    const float3 d2 = q2 - p2;
    const float3 r = p1 - p2;
    const float a = dot(d1, d1);
    const float e = dot(d2, d2);
    const float f = dot(d2, r);
    const float c = dot(d1, r);
    const float b = dot(d1, d2);
    const float denominator = a * e - b * b;
    float s = denominator > 1e-18f ? saturate((b * f - c * e) / denominator) : 0;
    float t = (b * s + f) / e;
    if (t < 0) {
        t = 0;
        s = saturate(-c / a);
    } else if (t > 1) {
        t = 1;
        s = saturate((b - c) / a);
    }

    onFirst = p1 + d1 * s;
    onSecond = p2 + d2 * t;
}

// --- ⑤ 面の切り抜き(レーン 0。Sutherland–Hodgman を groupshared の 2 枚で交互に)---
uint ClipAgainst(uint from, float3 planeNormal, float planeOffset) {
    const uint to = 1 - from;
    const uint count = gs_polygonCount[from];
    uint written = 0;
    for (uint i = 0; i < count; ++i) {
        const float3 start = gs_polygon[from][i];
        const float3 end = gs_polygon[from][i + 1 < count ? i + 1 : 0];
        const float distanceStart = dot(planeNormal, start) - planeOffset;
        const float distanceEnd = dot(planeNormal, end) - planeOffset;
        if (distanceStart <= 0 && written < MAX_POLYGON)
            gs_polygon[to][written++] = start;
        if ((distanceStart < 0) != (distanceEnd < 0) && written < MAX_POLYGON)
            gs_polygon[to][written++] = start + (end - start) * (distanceStart / (distanceStart - distanceEnd));
    }

    gs_polygonCount[to] = written;
    return to;
}

void FaceContact(uint refSide, uint refFace, HullInfo refHull, HullInfo incidentHull, float coreMargin, float roundingA,
                 float roundingB, inout Contact contact) {
    const float3 normal = gs_planes[refSide][refFace].xyz;
    const float offset = gs_planes[refSide][refFace].w;
    const uint incidentSide = 1 - refSide;
    uint incidentFace = 0;
    float mostOpposed = 1e30f;
    for (uint f = 0; f < incidentHull.faceCount; ++f) {
        const float along = dot(gs_planes[incidentSide][f].xyz, normal);
        if (along < mostOpposed) {
            mostOpposed = along;
            incidentFace = f;
        }
    }

    const Face incident = g_faces[incidentHull.faceStart + incidentFace];
    for (uint k = 0; k < incident.loopCount; ++k)
        gs_polygon[0][k] = gs_vertices[incidentSide][g_loops[incident.loopStart + k]];
    gs_polygonCount[0] = incident.loopCount;

    const Face reference = g_faces[refHull.faceStart + refFace];
    uint current = 0;
    for (uint s = 0; s < reference.loopCount && gs_polygonCount[current] > 0; ++s) {
        const float3 start = gs_vertices[refSide][g_loops[reference.loopStart + s]];
        const uint next = s + 1 < reference.loopCount ? s + 1 : 0;
        const float3 end = gs_vertices[refSide][g_loops[reference.loopStart + next]];
        const float3 side = normalize(cross(end - start, normal));
        current = ClipAgainst(current, side, dot(side, start));
    }

    // --- 余裕の内の点を残す(多角形の場所をそのまま使う)---
    const bool refIsA = refSide == 0;
    const float sign = refIsA ? 1.0f : -1.0f;
    uint kept = 0;
    const uint count = gs_polygonCount[current];
    for (uint i = 0; i < count; ++i) {
        const float3 p = gs_polygon[current][i];
        const float separation = dot(normal, p) - offset;
        if (separation > coreMargin)
            continue;

        const float3 onRef = p - normal * separation;
        gs_polygon[1 - current][kept] = refIsA ? onRef : p;    // A の側の点(4 点に減らす場所)
        gs_polygon[current][kept] = float3(separation, 0, 0);  // 読み終えた所に離れを詰める(i ≥ kept)
        ++kept;
    }

    // 切り抜きで点が残らなかった時: 参照面へ一番深く入った相手の頂点 1 つ
    if (kept == 0) {
        uint deepest = 0;
        for (uint v = 1; v < incidentHull.vertexCount; ++v) {
            if (dot(normal, gs_vertices[incidentSide][v]) < dot(normal, gs_vertices[incidentSide][deepest]))
                deepest = v;
        }

        const float3 p = gs_vertices[incidentSide][deepest];
        const float separation = dot(normal, p) - offset;
        if (separation > coreMargin)
            return;

        gs_polygon[1 - current][0] = refIsA ? p - normal * separation : p;
        gs_polygon[current][0] = float3(separation, 0, 0);
        kept = 1;
    }

    // --- 4 点に減らす: 一番深い・そこから一番遠い・三角形を一番広げる・三角形の外へ一番出る ---
    const uint where = 1 - current;
    uint chosen[4] = {0, 0, 0, 0};
    uint chosenCount = 0;
    uint first = 0;
    for (uint i = 1; i < kept; ++i) {
        if (gs_polygon[current][i].x < gs_polygon[current][first].x)
            first = i;
    }

    if (kept <= 4) {
        for (uint i = 0; i < kept; ++i)
            chosen[chosenCount++] = i;
    } else {
        chosen[chosenCount++] = first;
        uint second = first;
        float farthest = -1;
        for (uint i = 0; i < kept; ++i) {
            const float3 offsetFromFirst = gs_polygon[where][i] - gs_polygon[where][first];
            if (dot(offsetFromFirst, offsetFromFirst) > farthest) {
                farthest = dot(offsetFromFirst, offsetFromFirst);
                second = i;
            }
        }
        chosen[chosenCount++] = second;

        const float3 p0 = gs_polygon[where][first];
        const float3 p1 = gs_polygon[where][second];
        uint third = first;
        float widest = 0;
        for (uint i = 0; i < kept; ++i) {
            const float area = abs(dot(normal, cross(p1 - p0, gs_polygon[where][i] - p0)));
            if (area > widest) {
                widest = area;
                third = i;
            }
        }

        if (third != first) {
            chosen[chosenCount++] = third;
            const float3 p2 = gs_polygon[where][third];
            const float orientation = dot(normal, cross(p1 - p0, p2 - p0)) > 0 ? 1.0f : -1.0f;
            uint fourth = first;
            float outside = 0;
            for (uint i = 0; i < kept; ++i) {
                const float3 q = gs_polygon[where][i];
                const float area = min(min(dot(normal, cross(p1 - p0, q - p0)) * orientation,
                                           dot(normal, cross(p2 - p1, q - p1)) * orientation),
                                       dot(normal, cross(p0 - p2, q - p2)) * orientation);
                if (area < outside) {
                    outside = area;
                    fourth = i;
                }
            }

            if (fourth != first)
                chosen[chosenCount++] = fourth;
        }
    }

    // --- 書く(丸めの分ずらす)---
    const float3 contactNormal = normal * sign;
    contact.normalCount = float4(contactNormal, chosenCount);
    contact.deepest.x = gs_polygon[current][first].x - (roundingA + roundingB);
    for (uint c = 0; c < chosenCount; ++c) {
        const uint index = chosen[c];
        const float separation = gs_polygon[current][index].x;
        const float3 onA = gs_polygon[where][index];
        const float3 onB = onA + contactNormal * separation;
        contact.pointA[c] = float4(onA + contactNormal * roundingA, separation - (roundingA + roundingB));
        contact.pointB[c] = float4(onB - contactNormal * roundingB, 0);
    }
}

[numthreads(LANES, 1, 1)][WaveSize(LANES)] void CollidePass(uint3 groupId : SV_GroupID, uint lane : SV_GroupThreadID) {
    const uint index = groupId.x;
    if (index >= g_pairCount)
        return;

    const Pair pair = g_pairs[index % g_pairStride];
    const HullInfo a = g_hulls[pair.hullA];
    const HullInfo b = g_hulls[pair.hullB];
    const float roundingA = a.rounding;
    const float roundingB = b.rounding;
    const float coreMargin = pair.margin + roundingA + roundingB;

    Contact contact = (Contact)0;
    contact.deepest = float4(1e30f, 0, 0, 0);

    PlaceHull(0, a, pair.positionA, pair.rotationA, lane);
    PlaceHull(1, b, pair.positionB, pair.rotationB, lane);
    GroupMemoryBarrierWithGroupSync();

    float faceSeparationA;
    uint faceA;
    QueryFaces(0, a, b, lane, faceSeparationA, faceA);
    float faceSeparationB = 1e30f;
    uint faceB = NO_FACE;
    if (faceSeparationA <= coreMargin)
        QueryFaces(1, b, a, lane, faceSeparationB, faceB);

    float edgeSeparation = 1e30f;
    uint edgeKey = NO_FACE;
    float3 edgeAxis = 0;
    if (faceSeparationA <= coreMargin && faceSeparationB <= coreMargin)
        QueryEdges(a, b, pair.positionA.xyz + Rotate(pair.rotationA, a.center), lane, edgeSeparation, edgeKey,
                   edgeAxis);

    if (lane == 0 && edgeSeparation <= coreMargin) {
        const float faceSeparation = max(faceSeparationA, faceSeparationB);
        if (edgeKey != NO_FACE && edgeSeparation > faceSeparation + EDGE_PREFERENCE) {
            const uint4 edgeA = gs_edges[0][edgeKey / MAX_EDGES];
            const uint4 edgeB = gs_edges[1][edgeKey % MAX_EDGES];
            float3 onA;
            float3 onB;
            ClosestOnSegments(gs_vertices[0][edgeA.x], gs_vertices[0][edgeA.y], gs_vertices[1][edgeB.x],
                              gs_vertices[1][edgeB.y], onA, onB);
            const float separation = dot(edgeAxis, onB - onA);
            contact.normalCount = float4(edgeAxis, 1);
            contact.deepest = float4(separation - (roundingA + roundingB), 3, 0, 0);
            contact.pointA[0] = float4(onA + edgeAxis * roundingA, contact.deepest.x);
            contact.pointB[0] = float4(onB - edgeAxis * roundingB, 0);
        } else if (faceSeparationA + FACE_PREFERENCE >= faceSeparationB) {
            FaceContact(0, faceA, a, b, coreMargin, roundingA, roundingB, contact);
            contact.deepest.y = 1;
        } else {
            FaceContact(1, faceB, b, a, coreMargin, roundingA, roundingB, contact);
            contact.deepest.y = 2;
        }
    }

    if (lane == 0)
        g_contacts[index] = contact;
}
