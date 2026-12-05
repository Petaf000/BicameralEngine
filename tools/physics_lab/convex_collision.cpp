// convex_collision.cpp — 凸の形どうしの接触(T-1503)。凸包の作りと、分離軸の当たり。説明は convex_collision.h。
#include "convex_collision.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <numeric>
#include <tuple>

#include "core/aliases.h"

namespace bicameral::lab {

    namespace {

        constexpr int DIRECTION_COUNT = 256;       // 支えの点を探す向きの数(Fibonacci の球)
        constexpr double EDGE_PREFERENCE = 0.002;  // 辺の軸を面より選ぶのは、これ(m)以上浅い時だけ(面の多点接触を好む)
        constexpr double
            FACE_PREFERENCE = 0.0005;  // A の面を B の面より好む幅(m。刻みをまたいで参照面が揺れないように)
        constexpr double PARALLEL_EPSILON = 1e-6;

        // --- 格子の上の整数の計算(凸包を厳密に作る)---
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
        LatticePoint Reduce(LatticePoint n) {
            const int64_t divisor = std::gcd(std::gcd(std::abs(n[0]), std::abs(n[1])), std::abs(n[2]));
            return {n[0] / divisor, n[1] / divisor, n[2] / divisor};
        }

        // 多くの向きで支えになる点を残す(支えになった向きの数が多い順・同じなら番号の小さい順)
        std::vector<LatticePoint> SelectSupportPoints(std::span<const LatticePoint> points, int maxVertices) {
            std::vector<int> hits(points.size(), 0);
            const double golden = std::numbers::pi * (3 - std::sqrt(5.0));
            for (int k = 0; k < DIRECTION_COUNT; ++k) {
                const double y = 1 - 2 * (k + 0.5) / DIRECTION_COUNT;
                const double ring = std::sqrt(1 - y * y);
                const double x = std::cos(golden * k) * ring;
                const double z = std::sin(golden * k) * ring;

                size_t best = 0;
                double bestDot = -1e300;
                for (size_t i = 0; i < points.size(); ++i) {
                    const double along = x * (double)points[i][0] + y * (double)points[i][1] + z * (double)points[i][2];
                    if (along > bestDot) {
                        bestDot = along;
                        best = i;
                    }
                }

                ++hits[best];
            }

            std::vector<size_t> order;
            for (size_t i = 0; i < points.size(); ++i) {
                if (hits[i] > 0)
                    order.push_back(i);
            }

            rng::stable_sort(order, [&](size_t a, size_t b) { return hits[a] > hits[b]; });
            if ((int)order.size() > maxVertices)
                order.resize((size_t)maxVertices);

            rng::sort(order);
            std::vector<LatticePoint> selected;
            for (const size_t i : order)
                selected.push_back(points[i]);

            return selected;
        }

        // 面の上の点を、面の中の 2 次元の凸包の順(法線から見て反時計回り・一直線の途中の点は除く)に並べる
        std::vector<int> OrderLoop(const std::vector<LatticePoint>& points, std::vector<int> onPlane,
                                   const LatticePoint& normal) {
            int drop = 0;  // 一番大きい成分の軸を落として 2 次元にする
            for (int k = 1; k < 3; ++k) {
                if (std::abs(normal[(size_t)k]) > std::abs(normal[(size_t)drop]))
                    drop = k;
            }

            const int u = (drop + 1) % 3;
            const int v = (drop + 2) % 3;
            const auto key = [&](int i) {
                return std::pair{points[(size_t)i][(size_t)u], points[(size_t)i][(size_t)v]};
            };
            rng::sort(onPlane, [&](int a, int b) { return key(a) < key(b); });

            const auto turn = [&](int o, int a, int b) {
                const auto [ou, ov] = key(o);
                const auto [au, av] = key(a);
                const auto [bu, bv] = key(b);
                return (au - ou) * (bv - ov) - (av - ov) * (bu - ou);
            };

            // Andrew の単調鎖(厳密に左へ曲がる点だけ残す)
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

        // --- 世界に置いた凸 ---
        struct PlacedHull {
            const ConvexHull* hull = nullptr;
            std::vector<Vec3> vertices;
            std::vector<Vec3> normals;
            std::vector<double> offsets;
            Vec3 centroid;
        };

        PlacedHull Place(const ConvexHull& hull, const Vec3& position, const Mat3& rotation) {
            PlacedHull placed{.hull = &hull, .centroid = position + rotation * hull.centroid};
            placed.vertices.reserve(hull.vertices.size());
            for (const Vec3& vertex : hull.vertices)
                placed.vertices.push_back(position + rotation * vertex);

            for (const ConvexHull::Face& face : hull.faces) {
                const Vec3 normal = rotation * face.normal;
                placed.normals.push_back(normal);
                placed.offsets.push_back(Dot(normal, placed.vertices[(size_t)face.loop[0]]));
            }

            return placed;
        }

        struct FaceQuery {
            int face = -1;
            double separation = -1e300;
        };

        // A の面ごとに、B の一番深い頂点までの距離。一番大きいもの
        FaceQuery QueryFaces(const PlacedHull& a, const PlacedHull& b) {
            FaceQuery best;
            for (size_t f = 0; f < a.normals.size(); ++f) {
                double deepest = 1e300;
                for (const Vec3& vertex : b.vertices)
                    deepest = std::min(deepest, Dot(a.normals[f], vertex) - a.offsets[f]);

                if (deepest > best.separation) {
                    best.separation = deepest;
                    best.face = (int)f;
                }
            }

            return best;
        }

        struct EdgeQuery {
            int edgeA = -1;
            int edgeB = -1;
            Vec3 axis;
            double separation = -1e300;
        };

        // 2 本の辺の Gauss の地図の弧が交わる(= 辺の組が Minkowski の差の面を作る)か。c・d は B の面の法線を裏返したもの
        bool IsMinkowskiFace(const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& d) {
            const Vec3 bxa = Cross(b, a);
            const Vec3 dxc = Cross(d, c);
            const double cba = Dot(c, bxa);
            const double dba = Dot(d, bxa);
            const double adc = Dot(a, dxc);
            const double bdc = Dot(b, dxc);
            return cba * dba < 0 && adc * bdc < 0 && cba * bdc > 0;
        }

        EdgeQuery QueryEdges(const PlacedHull& a, const PlacedHull& b) {
            EdgeQuery best;
            const auto& edgesA = a.hull->edges;
            const auto& edgesB = b.hull->edges;
            for (size_t i = 0; i < edgesA.size(); ++i) {
                const ConvexHull::Edge& edgeA = edgesA[i];
                if (edgeA.faceB < 0)
                    continue;

                const Vec3 pointA = a.vertices[(size_t)edgeA.from];
                const Vec3 directionA = a.vertices[(size_t)edgeA.to] - pointA;
                for (size_t j = 0; j < edgesB.size(); ++j) {
                    const ConvexHull::Edge& edgeB = edgesB[j];
                    if (edgeB.faceB < 0)
                        continue;

                    if (!IsMinkowskiFace(a.normals[(size_t)edgeA.faceA], a.normals[(size_t)edgeA.faceB],
                                         -b.normals[(size_t)edgeB.faceA], -b.normals[(size_t)edgeB.faceB]))
                        continue;

                    const Vec3 pointB = b.vertices[(size_t)edgeB.from];
                    const Vec3 directionB = b.vertices[(size_t)edgeB.to] - pointB;
                    Vec3 axis = Cross(directionA, directionB);
                    const double length = Length(axis);
                    if (length < PARALLEL_EPSILON * Length(directionA) * Length(directionB))
                        continue;

                    axis = axis * (1 / length);
                    if (Dot(axis, pointA - a.centroid) < 0)
                        axis = -axis;

                    const double separation = Dot(axis, pointB - pointA);
                    if (separation > best.separation) {
                        best = {(int)i, (int)j, axis, separation};
                    }
                }
            }

            return best;
        }

        // 2 本の線分の一番近い点
        void ClosestOnSegments(const Vec3& p1, const Vec3& q1, const Vec3& p2, const Vec3& q2, Vec3& onFirst,
                               Vec3& onSecond) {
            const Vec3 d1 = q1 - p1;
            const Vec3 d2 = q2 - p2;
            const Vec3 r = p1 - p2;
            const double a = Dot(d1, d1);
            const double e = Dot(d2, d2);
            const double f = Dot(d2, r);
            const double c = Dot(d1, r);
            const double b = Dot(d1, d2);
            const double denominator = a * e - b * b;
            double s = denominator > 1e-18 ? std::clamp((b * f - c * e) / denominator, 0.0, 1.0) : 0.0;
            double t = (b * s + f) / e;
            if (t < 0) {
                t = 0;
                s = std::clamp(-c / a, 0.0, 1.0);
            } else if (t > 1) {
                t = 1;
                s = std::clamp((b - c) / a, 0.0, 1.0);
            }

            onFirst = p1 + d1 * s;
            onSecond = p2 + d2 * t;
        }

        struct ClipPoint {
            Vec3 position;
            uint32_t tag = 0;
        };

        // 参照面の辺の側の平面で、相手の面の多角形を切る(Sutherland–Hodgman)
        std::vector<ClipPoint> ClipPolygon(const std::vector<ClipPoint>& polygon, const Vec3& planeNormal,
                                           double planeOffset, uint32_t clipIndex) {
            std::vector<ClipPoint> result;
            for (size_t i = 0; i < polygon.size(); ++i) {
                const ClipPoint& start = polygon[i];
                const ClipPoint& end = polygon[(i + 1) % polygon.size()];
                const double distanceStart = Dot(planeNormal, start.position) - planeOffset;
                const double distanceEnd = Dot(planeNormal, end.position) - planeOffset;
                if (distanceStart <= 0)
                    result.push_back(start);

                if ((distanceStart < 0) != (distanceEnd < 0)) {
                    const double t = distanceStart / (distanceStart - distanceEnd);
                    result.push_back({start.position + (end.position - start.position) * t,
                                      0x100u | (clipIndex << 9) | (start.tag & 0xffu)});
                }
            }

            return result;
        }

        struct Candidate {
            ContactPointGeometry geometry;
            Vec3 normal;
        };

        // 4 点までに減らす: 一番深い点・そこから一番遠い点・三角形を一番広げる点・三角形の外へ一番出る点
        std::vector<Candidate> ReducePoints(const std::vector<Candidate>& candidates) {
            if (candidates.size() <= 4)
                return candidates;

            const auto where = [&](size_t i) {
                return candidates[i].geometry.pointA;
            };
            size_t first = 0;
            for (size_t i = 1; i < candidates.size(); ++i) {
                if (candidates[i].geometry.separation < candidates[first].geometry.separation)
                    first = i;
            }

            const Vec3 normal = candidates[first].normal;
            size_t second = first;
            double farthest = -1;
            for (size_t i = 0; i < candidates.size(); ++i) {
                const Vec3 offset = where(i) - where(first);
                if (Dot(offset, offset) > farthest) {
                    farthest = Dot(offset, offset);
                    second = i;
                }
            }

            const auto signedArea = [&](size_t a, size_t b, size_t c) {
                return Dot(normal, Cross(where(b) - where(a), where(c) - where(a)));
            };
            size_t third = first;
            double widest = 0;
            for (size_t i = 0; i < candidates.size(); ++i) {
                const double area = std::abs(signedArea(first, second, i));
                if (area > widest) {
                    widest = area;
                    third = i;
                }
            }

            std::vector<Candidate> reduced{candidates[first], candidates[second]};
            if (third == first)
                return reduced;

            reduced.push_back(candidates[third]);
            const bool counterClockwise = signedArea(first, second, third) > 0;
            const std::array<std::pair<size_t, size_t>, 3> sides{std::pair{first, second}, std::pair{second, third},
                                                                 std::pair{third, first}};
            size_t fourth = first;
            double outside = 0;
            for (size_t i = 0; i < candidates.size(); ++i) {
                for (const auto [from, to] : sides) {
                    const double area = signedArea(from, to, i) * (counterClockwise ? 1 : -1);
                    if (area < outside) {
                        outside = area;
                        fourth = i;
                    }
                }
            }

            if (fourth != first)
                reduced.push_back(candidates[fourth]);

            return reduced;
        }

        // 面の接触: 参照面(ref)に相手の面(incident)を切り抜く。refIsA なら ref が A
        std::vector<Candidate> FaceContact(const PlacedHull& ref, int refFace, const PlacedHull& incident, bool refIsA,
                                           double margin) {
            const Vec3 normal = ref.normals[(size_t)refFace];
            int incidentFace = 0;
            double mostOpposed = 1e300;
            for (size_t f = 0; f < incident.normals.size(); ++f) {
                const double along = Dot(incident.normals[f], normal);
                if (along < mostOpposed) {
                    mostOpposed = along;
                    incidentFace = (int)f;
                }
            }

            std::vector<ClipPoint> polygon;
            for (const int vertex : incident.hull->faces[(size_t)incidentFace].loop)
                polygon.push_back({incident.vertices[(size_t)vertex], (uint32_t)vertex});

            const std::vector<int>& loop = ref.hull->faces[(size_t)refFace].loop;
            for (size_t i = 0; i < loop.size() && !polygon.empty(); ++i) {
                const Vec3 start = ref.vertices[(size_t)loop[i]];
                const Vec3 end = ref.vertices[(size_t)loop[(i + 1) % loop.size()]];
                Vec3 side = Cross(end - start, normal);
                side = side * (1 / Length(side));
                polygon = ClipPolygon(polygon, side, Dot(side, start), (uint32_t)i);
            }

            const double offset = ref.offsets[(size_t)refFace];
            const uint32_t featureBase = (refIsA ? 1u << 31 : 0u) | ((uint32_t)(refFace & 0x7f) << 24) |
                                         ((uint32_t)(incidentFace & 0x7f) << 16);
            std::vector<Candidate> candidates;
            for (const ClipPoint& point : polygon) {
                const double separation = Dot(normal, point.position) - offset;
                if (separation > margin)
                    continue;

                const Vec3 onRef = point.position - normal * separation;
                Candidate candidate{.normal = refIsA ? normal : -normal};
                candidate.geometry = {.pointA = refIsA ? onRef : point.position,
                                      .pointB = refIsA ? point.position : onRef,
                                      .separation = separation,
                                      .feature = featureBase | (point.tag & 0xffffu)};
                candidates.push_back(candidate);
            }

            // 切り抜きで点が残らなかった時(数値の端): 参照面へ一番深く入った相手の頂点 1 つ
            if (candidates.empty()) {
                size_t deepest = 0;
                for (size_t i = 1; i < incident.vertices.size(); ++i) {
                    if (Dot(normal, incident.vertices[i]) < Dot(normal, incident.vertices[deepest]))
                        deepest = i;
                }

                const Vec3 point = incident.vertices[deepest];
                const double separation = Dot(normal, point) - offset;
                if (separation <= margin) {
                    const Vec3 onRef = point - normal * separation;
                    Candidate candidate{.normal = refIsA ? normal : -normal};
                    candidate.geometry = {.pointA = refIsA ? onRef : point,
                                          .pointB = refIsA ? point : onRef,
                                          .separation = separation,
                                          .feature = featureBase | 0xffffu};
                    candidates.push_back(candidate);
                }
            }

            return candidates;
        }

        std::vector<Candidate> CollideCores(const PlacedHull& a, const PlacedHull& b, double margin) {
            const FaceQuery faceA = QueryFaces(a, b);
            if (faceA.separation > margin)
                return {};

            const FaceQuery faceB = QueryFaces(b, a);
            if (faceB.separation > margin)
                return {};

            const EdgeQuery edge = QueryEdges(a, b);
            if (edge.separation > margin)
                return {};

            const double faceSeparation = std::max(faceA.separation, faceB.separation);
            if (edge.edgeA >= 0 && edge.separation > faceSeparation + EDGE_PREFERENCE) {
                const ConvexHull::Edge& edgeA = a.hull->edges[(size_t)edge.edgeA];
                const ConvexHull::Edge& edgeB = b.hull->edges[(size_t)edge.edgeB];
                Vec3 onA;
                Vec3 onB;
                ClosestOnSegments(a.vertices[(size_t)edgeA.from], a.vertices[(size_t)edgeA.to],
                                  b.vertices[(size_t)edgeB.from], b.vertices[(size_t)edgeB.to], onA, onB);
                Candidate candidate{.normal = edge.axis};
                candidate.geometry = {.pointA = onA,
                                      .pointB = onB,
                                      .separation = Dot(edge.axis, onB - onA),
                                      .feature = 0x40000000u | ((uint32_t)edge.edgeA << 12) | (uint32_t)edge.edgeB};
                return {candidate};
            }

            if (faceA.separation + FACE_PREFERENCE >= faceB.separation)
                return FaceContact(a, faceA.face, b, true, margin);

            return FaceContact(b, faceB.face, a, false, margin);
        }

        // 丸めのある凸: 芯(凸包)どうしを半径の和だけ広い余裕で当て、点を表面へずらす
        std::vector<Candidate> CollidePlaced(const PlacedHull& a, const PlacedHull& b, double margin) {
            const double roundingA = a.hull->rounding;
            const double roundingB = b.hull->rounding;
            std::vector<Candidate> candidates = CollideCores(a, b, margin + roundingA + roundingB);
            for (Candidate& candidate : candidates) {
                candidate.geometry.pointA += candidate.normal * roundingA;
                candidate.geometry.pointB -= candidate.normal * roundingB;
                candidate.geometry.separation -= roundingA + roundingB;
            }

            return candidates;
        }

        // --- 測り用の記録(T-1546)---
        ConvexPairRecorder& Recorder() {
            static ConvexPairRecorder recorder;
            return recorder;
        }

        int& RecorderTick() {
            static int tick = 0;
            return tick;
        }

        void Record(const ConvexHull& a, const Vec3& positionA, const Mat3& rotationA, const ConvexHull& b,
                    const Vec3& positionB, const Mat3& rotationB, double margin,
                    const std::vector<Candidate>& candidates) {
            if (!Recorder())
                return;

            ConvexPairQuery query{.a = &a,
                                  .positionA = positionA,
                                  .rotationA = rotationA,
                                  .b = &b,
                                  .positionB = positionB,
                                  .rotationB = rotationB,
                                  .margin = margin,
                                  .tick = RecorderTick(),
                                  .pointCount = (int)candidates.size()};
            for (size_t i = 0; i < candidates.size(); ++i) {
                const Candidate& candidate = candidates[i];
                if (i == 0 || candidate.geometry.separation < query.separation) {
                    query.normal = candidate.normal;
                    query.separation = candidate.geometry.separation;
                }
            }

            Recorder()(query);
        }

        bool ToGeometry(const std::vector<Candidate>& candidates, ContactGeometry& contact) {
            const std::vector<Candidate> reduced = ReducePoints(candidates);
            if (reduced.empty())
                return false;

            contact = {};
            contact.normal = reduced[0].normal;
            for (const Candidate& candidate : reduced) {
                ContactPointGeometry point = candidate.geometry;
                point.normal = candidate.normal;
                contact.points[(size_t)contact.count++] = point;
            }

            return true;
        }

    }  // namespace

    // --- 凸包を作る ---
    std::vector<LatticePoint> SelectLatticeSupportPoints(std::span<const LatticePoint> points, int maxVertices) {
        return SelectSupportPoints(points, maxVertices);
    }

    ConvexHull BuildLatticeHull(std::span<const LatticePoint> points, int maxVertices,
                                const std::function<Vec3(const LatticePoint&)>& toLocal) {
        const std::vector<LatticePoint> selected = SelectSupportPoints(points, maxVertices);
        const int count = (int)selected.size();

        // 3 点で張る平面のうち、全部の点が片側にあるものが面(格子の整数で厳密に。点は 32 以下なので総当たり)
        std::map<std::tuple<int64_t, int64_t, int64_t, int64_t>, std::vector<int>> planes;
        for (int i = 0; i < count; ++i) {
            for (int j = i + 1; j < count; ++j) {
                for (int k = j + 1; k < count; ++k) {
                    const LatticePoint cross = CrossLattice(Subtract(selected[(size_t)j], selected[(size_t)i]),
                                                            Subtract(selected[(size_t)k], selected[(size_t)i]));
                    if (cross[0] == 0 && cross[1] == 0 && cross[2] == 0)
                        continue;

                    for (const int sign : {1, -1}) {
                        const LatticePoint normal = Reduce({cross[0] * sign, cross[1] * sign, cross[2] * sign});
                        const int64_t offset = DotLattice(normal, selected[(size_t)i]);
                        const auto key = std::tuple{normal[0], normal[1], normal[2], offset};
                        if (planes.contains(key))
                            continue;

                        bool supporting = true;
                        std::vector<int> onPlane;
                        for (int p = 0; p < count && supporting; ++p) {
                            const int64_t along = DotLattice(normal, selected[(size_t)p]);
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

        // 面の輪の順に並べ、輪に出てくる点だけを頂点にする
        ConvexHull hull;
        std::vector<int> vertexOf(selected.size(), -1);
        for (const auto& [key, onPlane] : planes) {
            const LatticePoint normal{std::get<0>(key), std::get<1>(key), std::get<2>(key)};
            const std::vector<int> loop = OrderLoop(selected, onPlane, normal);
            if (loop.size() < 3)
                continue;

            ConvexHull::Face face;
            for (const int p : loop) {
                if (vertexOf[(size_t)p] < 0) {
                    vertexOf[(size_t)p] = (int)hull.vertices.size();
                    hull.vertices.push_back(toLocal(selected[(size_t)p]));
                }

                face.loop.push_back(vertexOf[(size_t)p]);
            }

            hull.faces.push_back(std::move(face));
        }

        for (const Vec3& vertex : hull.vertices)
            hull.centroid += vertex * (1.0 / (double)hull.vertices.size());

        for (const Vec3& vertex : hull.vertices)
            hull.radius = std::max(hull.radius, Length(vertex - hull.centroid));

        // 法線は局所の頂点から作り直す(格子 → 局所は回転と平行移動なので、向きは保たれる)
        std::map<std::pair<int, int>, size_t> edgeOf;
        for (size_t f = 0; f < hull.faces.size(); ++f) {
            ConvexHull::Face& face = hull.faces[f];
            const Vec3 origin = hull.vertices[(size_t)face.loop[0]];
            Vec3 normal;
            for (size_t i = 1; i + 1 < face.loop.size(); ++i)
                normal += Cross(hull.vertices[(size_t)face.loop[i]] - origin,
                                hull.vertices[(size_t)face.loop[i + 1]] - origin);

            face.normal = normal * (1 / Length(normal));
            face.offset = Dot(face.normal, origin);

            for (size_t i = 0; i < face.loop.size(); ++i) {
                const int from = face.loop[i];
                const int to = face.loop[(i + 1) % face.loop.size()];
                const std::pair key{std::min(from, to), std::max(from, to)};
                const auto found = edgeOf.find(key);
                if (found == edgeOf.end()) {
                    edgeOf.emplace(key, hull.edges.size());
                    hull.edges.push_back({.from = key.first, .to = key.second, .faceA = (int)f});
                    continue;
                }

                hull.edges[found->second].faceB = (int)f;
            }
        }

        return hull;
    }

    ConvexHull BoxHull(Vec3 halfExtent) {
        std::vector<LatticePoint> corners;
        for (int corner = 0; corner < 8; ++corner)
            corners.push_back({corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});

        return BuildLatticeHull(corners, 8, [&](const LatticePoint& p) {
            return Vec3{(double)p[0] * halfExtent.x, (double)p[1] * halfExtent.y, (double)p[2] * halfExtent.z};
        });
    }

    // --- 当たり ---
    bool CollideConvex(const ConvexHull& a, const Vec3& positionA, const Mat3& rotationA, const ConvexHull& b,
                       const Vec3& positionB, const Mat3& rotationB, double margin, ContactGeometry& contact) {
        const PlacedHull placedA = Place(a, positionA, rotationA);
        const PlacedHull placedB = Place(b, positionB, rotationB);
        const std::vector<Candidate> candidates = CollidePlaced(placedA, placedB, margin);
        Record(a, positionA, rotationA, b, positionB, rotationB, margin, candidates);
        return ToGeometry(candidates, contact);
    }

    void SetConvexPairRecorder(ConvexPairRecorder recorder) {
        Recorder() = std::move(recorder);
    }

    void SetConvexRecorderTick(int tick) {
        RecorderTick() = tick;
    }

    bool CollideCompounds(const ConvexCompound& a, const Vec3& positionA, const Mat3& rotationA,
                          const ConvexCompound& b, const Vec3& positionB, const Mat3& rotationB, double margin,
                          ContactGeometry& contact) {
        std::vector<PlacedHull> placedB;
        for (const ConvexHull& hull : b)
            placedB.push_back(Place(hull, positionB, rotationB));

        std::vector<Candidate> candidates;
        for (size_t i = 0; i < a.size(); ++i) {
            const PlacedHull placedA = Place(a[i], positionA, rotationA);
            for (size_t j = 0; j < b.size(); ++j) {
                const double reach = a[i].radius + b[j].radius + margin;
                const Vec3 between = placedB[j].centroid - placedA.centroid;
                if (Dot(between, between) > reach * reach)
                    continue;

                // 凸の組ごとに特徴の番号を混ぜる(刻みをまたいだ力の引き継ぎ用)
                const uint32_t pairMix = (uint32_t)(i * 0x9E37u + j * 0x85EBu);
                const std::vector<Candidate> pairCandidates = CollidePlaced(placedA, placedB[j], margin);
                Record(a[i], positionA, rotationA, b[j], positionB, rotationB, margin, pairCandidates);
                for (Candidate candidate : pairCandidates) {
                    candidate.geometry.feature ^= pairMix * 0x01000193u;
                    candidates.push_back(candidate);
                }
            }
        }

        return ToGeometry(candidates, contact);
    }

}  // namespace bicameral::lab
