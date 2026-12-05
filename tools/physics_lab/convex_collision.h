// convex_collision.h — 凸の形どうしの接触(試作、double。T-1503・design-objects §1.3 の二段目)。
// 割れた塊の当たりを、ボクセルの角の点の凸包(頂点 ≤ 32)で取る。分離軸(両方の面 + Gauss の地図で絞った辺の組。
// D. Gregorius "The Separating Axis Test between Convex Polyhedra" GDC 2013)で一番浅い向きを選び、
// 面なら参照面に相手の面を切り抜いて 4 点まで、辺どうしなら最も近い 2 点を返す(box_collision と同じ形の結果)。
// 凸のまとまり(ConvexCompound)は、寄せて凹んだ塊を寄せる前の塊ごとの凸で当てる形(点ごとに法線を持つ)。
// 丸め(rounding)のある凸は、凸包を球で掃いた形として当てる(法線は凸包どうしのもの・深さと点を半径ぶんずらす)。
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "box_collision.h"
#include "lab_math.h"

namespace bicameral::lab {

    struct ConvexHull {
        struct Face {
            Vec3 normal;            // 外向き(局所)
            double offset = 0;      // normal · 面の点
            std::vector<int> loop;  // 頂点の番号(normal から見て反時計回り・一直線の途中の点は除く)
        };

        struct Edge {
            int from = 0;
            int to = 0;
            int faceA = -1;  // 辺を挟む 2 つの面
            int faceB = -1;
        };

        std::vector<Vec3> vertices;  // 局所
        std::vector<Face> faces;
        std::vector<Edge> edges;
        Vec3 centroid;      // 頂点の平均(局所。辺の軸の外向きを決める内側の点)
        double radius = 0;  // centroid からの一番遠い頂点までの距離(丸めを含む)
        double rounding =
            0;  // 丸め: 凸包を半径これの球で掃いた形として当てる(ボクセルの中心の凸包 + ボクセルの半分。T-1503)
    };

    using ConvexCompound = std::vector<ConvexHull>;
    using LatticePoint = std::array<int64_t, 3>;

    // 整数の格子の点(ボクセルの角)の凸包を、格子の上で厳密に作る。頂点が maxVertices を超えたら、
    // 多くの向きで支えになる点(法線の錐の広い角)から残す(残りは捨てるので、形は少し内側に縮む)。toLocal で局所の座標へ移す
    ConvexHull BuildLatticeHull(std::span<const LatticePoint> points, int maxVertices,
                                const std::function<Vec3(const LatticePoint&)>& toLocal);
    ConvexHull BoxHull(Vec3 halfExtent);

    // BuildLatticeHull が頂点を減らす時に残す格子の点(多くの向きで支えになる点。maxVertices まで)。
    // エンジンの場面へ書き出す時に、凸包を作る前の点として使う(T-1592。エンジンの池は格子の点から凸包を作り直す)
    std::vector<LatticePoint> SelectLatticeSupportPoints(std::span<const LatticePoint> points, int maxVertices);

    // 離れている距離が margin 以下なら接触を作って true(法線は A → B)
    bool CollideConvex(const ConvexHull& a, const Vec3& positionA, const Mat3& rotationA, const ConvexHull& b,
                       const Vec3& positionB, const Mat3& rotationB, double margin, ContactGeometry& contact);

    // --- 測り用の記録(T-1546。丸めた凸の当たりの GPU の費用を、CPU の手本が実際に当てた凸の組で測る)---
    // 凸の組を 1 つ当てるたび(CollideConvex・CollideCompounds の外接球を通った組)に呼ぶ。既定は無し(結果は変えない)
    struct ConvexPairQuery {
        const ConvexHull* a = nullptr;
        Vec3 positionA;
        Mat3 rotationA;
        const ConvexHull* b = nullptr;
        Vec3 positionB;
        Mat3 rotationB;
        double margin = 0;  // 丸めを足す前の余裕(m)
        int tick = 0;       // SetConvexRecorderTick で渡された今のティック

        // --- CPU の結果(GPU と比べる用)---
        int pointCount = 0;     // 丸めの後・4 点に減らす前の点の数(0 = 当たり無し)
        Vec3 normal;            // 一番深い点の法線(A → B)
        double separation = 0;  // 一番深い点の離れ(丸めの後)
    };

    using ConvexPairRecorder = std::function<void(const ConvexPairQuery&)>;

    // 記録の受け手を付ける(空の関数で外す)。1 スレッドの手本の測り専用
    void SetConvexPairRecorder(ConvexPairRecorder recorder);
    void SetConvexRecorderTick(int tick);  // 記録に付けるティック(impact_lab の欠片のティックの頭で呼ぶ)

    // 凸のまとまりどうし: 凸の組ごとに接触を作り、点を 4 つまでに減らす(点ごとに法線を持つ)
    bool CollideCompounds(const ConvexCompound& a, const Vec3& positionA, const Mat3& rotationA,
                          const ConvexCompound& b, const Vec3& positionB, const Mat3& rotationB, double margin,
                          ContactGeometry& contact);

}  // namespace bicameral::lab
