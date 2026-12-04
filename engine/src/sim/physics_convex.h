// physics_convex.h — 丸めた凸の当たりの形の池(T-1586 = T-1555 の本 4b・D-748)。場面の凸の形(格子の点 = ボクセルの中心)から、
// 凸包(頂点・面・辺・面の頂点の輪)を整数の格子の上で厳密に作り、1 つの池に並べる。当たりの式(float。D-749)は
// shaders/common/physics_convex_contact.hlsli で、ここは整数だけ(浮動小数点は使わない)。
// 手順は試作 tools/physics_lab/convex_collision.cpp の BuildLatticeHull と同じ(頂点が多すぎる時に支えの点を選んで減らす所は
// double なので移していない = 頂点が PX_CONVEX_MAX_VERTICES を超える形は作れない。割れの道具〔T-1492〕が減らしてから渡す)。
//
// データの流れ: PhysicsScene::convexShapes → PhysicsConvexPool::AddLatticeHull(物ごと)・AddBoxHull(凸と当たる箱)→ View() を
// PxCollideConvex に渡す
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "common/physics_convex_contact.hlsli"
#include "sim/physics_scene.h"

namespace bicameral::sim {

    class PhysicsConvexPool {
    public:
        // 場面の凸の形の凸包を足し、池の番号を返す。頂点が PX_CONVEX_MAX_VERTICES を超える・平たい形は std::invalid_argument
        uint32_t AddLatticeHull(const PhysicsSceneConvex& shape);

        // 箱(半分の辺 2^-20 m)を丸めの無い凸包として足す(凸と箱の組を凸の式で当てる)
        uint32_t AddBoxHull(const physics::PxVec3& halfExtent);

        [[nodiscard]] physics::PxConvexPool View() const;
        [[nodiscard]] const physics::PxConvexHull& Hull(uint32_t index) const { return m_hulls[index]; }

    private:
        using LatticePoint = std::array<int64_t, 3>;

        // 格子の点の凸包を足す(局所の点 = toLocal の 3 軸の倍率 × 格子 + origin。倍率が軸で違うのは箱だけ = 面の法線は軸のまま)
        uint32_t AddHull(const std::vector<LatticePoint>& points, const std::array<int64_t, 3>& scale,
                         const std::array<int64_t, 3>& origin, int64_t rounding);

        std::vector<physics::PxConvexHull> m_hulls;
        std::vector<physics::PxVec3> m_vertices;
        std::vector<physics::PxConvexFace> m_faces;
        std::vector<physics::PxConvexEdge> m_edges;
        std::vector<uint32_t> m_loops;
    };

}  // namespace bicameral::sim
