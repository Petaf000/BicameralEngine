// physics_convex.cpp — 丸めた凸の当たりの形の池(physics_convex.h)。凸包は格子の整数で厳密に作る(点は 32 以下なので総当たり)。
#include "sim/physics_convex.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>

#include "core/aliases.h"

namespace bicameral::sim {

    namespace {

        using namespace bicameral::physics;
        using LatticePoint = std::array<int64_t, 3>;

        LatticePoint Subtract(const LatticePoint& a, const LatticePoint& b) {
            return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
        }

        LatticePoint CrossLattice(const LatticePoint& a, const LatticePoint& b) {
            return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        }

        int64_t DotLattice(const LatticePoint& a, const LatticePoint& b) {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        // 平面の法線を既約にする(同じ平面を 1 つの鍵にまとめる)
        LatticePoint Reduce(const LatticePoint& n) {
            const int64_t divisor = std::gcd(std::gcd(std::abs(n[0]), std::abs(n[1])), std::abs(n[2]));
            return {n[0] / divisor, n[1] / divisor, n[2] / divisor};
        }

        // 面の上の点を、面の中の 2 次元の凸包の順(法線から見て反時計回り・一直線の途中の点は除く)に並べる(Andrew の単調鎖)
        std::vector<int> OrderLoop(const std::vector<LatticePoint>& points, std::vector<int> onPlane,
                                   const LatticePoint& normal) {
            int drop = 0;  // 一番大きい成分の軸を落として 2 次元にする
            for (int k = 1; k < 3; ++k) {
                if (std::abs(normal[(size_t)k]) > std::abs(normal[(size_t)drop]))
                    drop = k;
            }

            const auto u = (size_t)((drop + 1) % 3);
            const auto v = (size_t)((drop + 2) % 3);
            const auto key = [&](int i) {
                return std::pair{points[(size_t)i][u], points[(size_t)i][v]};
            };
            rng::sort(onPlane, [&](int a, int b) { return key(a) < key(b); });

            const auto turn = [&](int o, int a, int b) {
                const auto [ou, ov] = key(o);
                const auto [au, av] = key(a);
                const auto [bu, bv] = key(b);
                return (au - ou) * (bv - ov) - (av - ov) * (bu - ou);
            };

            std::vector<int> hull(2 * onPlane.size());
            size_t count = 0;
            for (const int i : onPlane) {
                while (count >= 2 && turn(hull[count - 2], hull[count - 1], i) <= 0)
                    --count;

                hull[count++] = i;
            }

            const size_t lower = count + 1;
            for (size_t j = onPlane.size() - 1; j-- > 0;) {
                const int i = onPlane[j];
                while (count >= lower && turn(hull[count - 2], hull[count - 1], i) <= 0)
                    --count;

                hull[count++] = i;
            }

            hull.resize(count - 1);

            // 落とした軸の法線の符号で、2 次元の反時計回りが 3 次元の反時計回りか決まる
            if (normal[(size_t)drop] < 0)
                rng::reverse(hull);

            return hull;
        }

        using PlaneKey = std::tuple<int64_t, int64_t, int64_t, int64_t>;

        // 3 点で張る平面のうち、全部の点が片側にあるものが面
        std::map<PlaneKey, std::vector<int>> FindPlanes(const std::vector<LatticePoint>& points) {
            std::map<PlaneKey, std::vector<int>> planes;
            const auto count = (int)points.size();
            for (int i = 0; i < count; ++i) {
                for (int j = i + 1; j < count; ++j) {
                    for (int k = j + 1; k < count; ++k) {
                        const LatticePoint cross = CrossLattice(Subtract(points[(size_t)j], points[(size_t)i]),
                                                                Subtract(points[(size_t)k], points[(size_t)i]));
                        if (cross[0] == 0 && cross[1] == 0 && cross[2] == 0)
                            continue;

                        for (const int64_t sign : {int64_t{1}, int64_t{-1}}) {
                            const LatticePoint normal = Reduce({cross[0] * sign, cross[1] * sign, cross[2] * sign});
                            const int64_t offset = DotLattice(normal, points[(size_t)i]);
                            const PlaneKey key{normal[0], normal[1], normal[2], offset};
                            if (planes.contains(key))
                                continue;

                            bool supporting = true;
                            std::vector<int> onPlane;
                            for (int p = 0; p < count && supporting; ++p) {
                                const int64_t along = DotLattice(normal, points[(size_t)p]);
                                supporting = along <= offset;
                                if (along == offset)
                                    onPlane.push_back(p);
                            }

                            if (supporting)
                                planes.emplace(key, std::move(onPlane));
                        }
                    }
                }
            }

            return planes;
        }

    }  // namespace

    uint32_t PhysicsConvexPool::AddLatticeHull(const PhysicsSceneConvex& shape) {
        std::vector<LatticePoint> points;
        for (const std::array<int32_t, 3>& point : shape.lattice)
            points.push_back({point[0], point[1], point[2]});

        // 同じ点を 1 つに(凸包の頂点が重ならないように)
        rng::sort(points);
        points.erase(std::unique(points.begin(), points.end()), points.end());
        const std::array<int64_t, 3> scale{shape.latticeStep, shape.latticeStep, shape.latticeStep};
        return AddHull(points, scale, shape.latticeOrigin, shape.rounding);
    }

    uint32_t PhysicsConvexPool::AddBoxHull(const PxVec3& halfExtent) {
        std::vector<LatticePoint> corners;
        for (int corner = 0; corner < 8; ++corner)
            corners.push_back({corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});

        return AddHull(corners, {halfExtent.x, halfExtent.y, halfExtent.z}, {0, 0, 0}, 0);
    }

    uint32_t PhysicsConvexPool::AddHull(const std::vector<LatticePoint>& points, const std::array<int64_t, 3>& scale,
                                        const std::array<int64_t, 3>& origin, int64_t rounding) {
        const std::map<PlaneKey, std::vector<int>> planes = FindPlanes(points);

        PxConvexHull hull{};
        hull.rounding = rounding;
        hull.firstVertex = (uint32_t)m_vertices.size();
        hull.firstFace = (uint32_t)m_faces.size();
        hull.firstEdge = (uint32_t)m_edges.size();

        // --- 面の輪の順に並べ、輪に出てくる点だけを頂点にする ---
        std::vector<int> vertexOf(points.size(), -1);
        std::map<std::pair<uint32_t, uint32_t>, size_t> edgeOf;
        for (const auto& [key, onPlane] : planes) {
            const LatticePoint normal{std::get<0>(key), std::get<1>(key), std::get<2>(key)};
            const std::vector<int> loop = OrderLoop(points, onPlane, normal);
            if (loop.size() < 3)
                continue;

            PxConvexFace face{};
            face.direction = PxMakeVec3(normal[0], normal[1], normal[2]);
            face.firstLoop = (uint32_t)m_loops.size();
            face.loopCount = (uint32_t)loop.size();
            for (const int p : loop) {
                if (vertexOf[(size_t)p] < 0) {
                    vertexOf[(size_t)p] = (int)hull.vertexCount++;
                    const LatticePoint& lattice = points[(size_t)p];
                    m_vertices.push_back(PxMakeVec3(origin[0] + lattice[0] * scale[0],
                                                    origin[1] + lattice[1] * scale[1],
                                                    origin[2] + lattice[2] * scale[2]));
                }

                m_loops.push_back((uint32_t)vertexOf[(size_t)p]);
            }

            // 辺(2 つの面に挟まれる。初めに出た面が faceA)
            const uint32_t faceIndex = hull.faceCount++;
            for (size_t i = 0; i < loop.size(); ++i) {
                const auto from = (uint32_t)vertexOf[(size_t)loop[i]];
                const auto to = (uint32_t)vertexOf[(size_t)loop[(i + 1) % loop.size()]];
                const std::pair edgeKey{std::min(from, to), std::max(from, to)};
                const auto found = edgeOf.find(edgeKey);
                if (found == edgeOf.end()) {
                    edgeOf.emplace(edgeKey, m_edges.size());
                    m_edges.push_back(
                        {.from = edgeKey.first, .to = edgeKey.second, .faceA = faceIndex, .faceB = faceIndex});
                    hull.edgeCount += 1;
                    continue;
                }

                m_edges[found->second].faceB = faceIndex;
            }

            m_faces.push_back(face);
        }

        if (hull.faceCount < 4 || hull.vertexCount > PX_CONVEX_MAX_VERTICES || hull.faceCount > PX_CONVEX_MAX_FACES ||
            hull.edgeCount > PX_CONVEX_MAX_EDGES)
            throw std::invalid_argument("凸の形: 平たいか、頂点・面・辺が多すぎる(頂点 32・面 60・辺 90 まで)");

        // --- 頂点の平均と、物の中心から一番遠い頂点 ---
        PxVec3 sum = PxMakeVec3(0, 0, 0);
        int64_t farthest = 0;
        for (uint32_t i = 0; i < hull.vertexCount; ++i) {
            const PxVec3 vertex = m_vertices[hull.firstVertex + i];
            sum = PxAdd(sum, vertex);
            farthest = std::max(farthest, (int64_t)PxLength(vertex));
        }

        const auto vertexCount = (int64_t)hull.vertexCount;
        hull.middle = PxMakeVec3(sum.x / vertexCount, sum.y / vertexCount, sum.z / vertexCount);
        hull.boundingRadius = farthest + rounding;
        m_hulls.push_back(hull);
        return (uint32_t)(m_hulls.size() - 1);
    }

    PxConvexPool PhysicsConvexPool::View() const {
        return {.hulls = m_hulls, .vertices = m_vertices, .faces = m_faces, .edges = m_edges, .loops = m_loops};
    }

}  // namespace bicameral::sim
