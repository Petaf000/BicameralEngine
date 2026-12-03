// avbd_solver.cpp — 剛体の AVBD の試作(avbd_solver.h)。手順は Giles ら(SIGGRAPH 2025)の AVBD と、その公開の 2D の実装の形に沿う:
// 接触の生成 → λ と硬さの引き継ぎ → 物の慣性の目標 → [物ごとの 6×6 の解(色の順)→ λ と硬さの更新] × 反復 → 速度 → 位置の仕上げ。
// T-0091 で足したこと: 反復の途中で今の推定の姿勢で接触を探し直す / 硬さの増え方を組に触れている一番重い物で決める /
// 本反復は 1 mm 以下の隙間を触れているとみなす / 特徴の番号が合わない点は近くの前の点から λ を引き継ぐ。
// T-1411(O-2・捨てる試作): つなぎ目(柔らかさと傷み)。つながった物どうしは接触を取らない(切れたら取る)。
// T-1461: スリープ(avbd_sleep.cpp)。解く塊は IsAwake() の塊だけ。ウェイク中の塊が 0 のティックは解きを全部飛ばす。
#include "avbd_solver.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <tuple>

#include "core/aliases.h"
#include "core/log.h"

namespace bicameral::lab {

    namespace {

        constexpr double METER = 1 << 20;
        constexpr double ROTATION_ONE = 1 << 30;
        constexpr double INFINITE_FORCE = std::numeric_limits<double>::infinity();

        Vec3 ToMeters(const std::array<int64_t, 3>& value) {
            return {(double)value[0] / METER, (double)value[1] / METER, (double)value[2] / METER};
        }

        uint64_t Mix(uint64_t value) {
            value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
            value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
            return value ^ (value >> 31);
        }

        // 法線に直交する 2 本(法線の一番小さい成分の軸との外積から。決まった選び方)
        std::array<Vec3, 2> TangentBasis(Vec3 normal) {
            const Vec3 helper = std::abs(normal.x) <= std::abs(normal.y) && std::abs(normal.x) <= std::abs(normal.z)
                                    ? Vec3{1, 0, 0}
                                    : (std::abs(normal.y) <= std::abs(normal.z) ? Vec3{0, 1, 0} : Vec3{0, 0, 1});
            Vec3 first = Cross(normal, helper);
            first = first * (1 / Length(first));

            return {first, Cross(normal, first)};
        }

        double BoundingRadius(const LabBody& body) {
            return Length(body.halfExtent);
        }

        Vec3 PointNormal(const ContactGeometry& geometry, const ContactPointGeometry& point) {
            return Dot(point.normal, point.normal) > 0 ? point.normal : geometry.normal;
        }

    }  // namespace

    double MechanicalEnergy(const LabBody& body, double gravity) {
        if (!body.IsDynamic() || !body.active)
            return 0;

        const Mat3 rotation = RotationMatrix(body.rotation);
        const Vec3 localSpin = Transpose(rotation) * body.angularVelocity;
        const Vec3 inertia = body.inertiaLocal;
        const double rotational = 0.5 * (inertia.x * localSpin.x * localSpin.x + inertia.y * localSpin.y * localSpin.y +
                                         inertia.z * localSpin.z * localSpin.z);
        const double linear = 0.5 * body.mass * Dot(body.velocity, body.velocity);

        return linear + rotational + body.mass * gravity * body.position.y;
    }

    AvbdSolver::AvbdSolver(const sim::PhysicsScene& scene, const SolverParameters& parameters)
        : m_scene(scene), m_parameters(parameters) {
        for (const sim::PhysicsSceneBody& source : scene.bodies) {
            LabBody body;
            body.halfExtent = ToMeters(source.halfExtent);
            body.mass = (double)source.massMilligrams / 1e6;

            const Vec3 h = body.halfExtent;
            body.inertiaLocal = Vec3{h.y * h.y + h.z * h.z, h.x * h.x + h.z * h.z, h.x * h.x + h.y * h.y} *
                                (body.mass / 3);
            body.position = ToMeters(source.position);
            body.rotation = Normalize({source.rotation[0] / ROTATION_ONE, source.rotation[1] / ROTATION_ONE,
                                       source.rotation[2] / ROTATION_ONE, source.rotation[3] / ROTATION_ONE});
            m_bodies.push_back(body);
        }

        m_bodyManifolds.resize(m_bodies.size());
    }

    double AvbdSolver::SubstepTime() const {
        return m_parameters.timeStep / m_parameters.substeps;
    }

    BoxShape AvbdSolver::ShapeOf(const LabBody& body) const {
        return {body.position, RotationMatrix(body.rotation), body.halfExtent};
    }

    bool AvbdSolver::CollidePair(const LabBody& a, const BoxShape& poseA, const LabBody& b, const BoxShape& poseB,
                                 double margin, ContactGeometry& geometry) const {
        if (a.convex && b.convex)
            return CollideCompounds(*a.convex, poseA.center, poseA.rotation, *b.convex, poseB.center, poseB.rotation,
                                    margin, geometry);

        return CollideBoxes(poseA, poseB, margin, geometry);
    }

    void AvbdSolver::Step() {
        m_stats = {};
        UpdateActivity();
        if (m_parameters.sleep)
            WakeAtHead();

        for (const auto& [index, deltaVelocity] : m_pushes)
            m_bodies[index].velocity = m_bodies[index].velocity + deltaVelocity;

        m_pushes.clear();

        m_stats.awakeBodies = (int)rng::count_if(m_bodies, [](const LabBody& body) { return body.IsAwake(); });
        if (!m_parameters.sleep || m_stats.awakeBodies > 0) {
            for (int i = 0; i < m_parameters.substeps; ++i)
                Substep();
        } else {
            Finish();  // 動かさない。力学的エネルギーだけ数える
        }

        UpdateJointDamage();
        if (m_parameters.sleep)
            UpdateSleep();

        ++m_tick;
    }

    void AvbdSolver::Substep() {
        UpdateContacts();
        WarmStart();
        BuildObjects();
        WarmStartJoints();
        InitializeBodies();
        Linearize();
        LinearizeJoints();
        ColorBodies();

        const int iterations = m_parameters.iterations;
        const int total = iterations + (m_parameters.postStabilize ? 1 : 0);
        IterationTrace trace;
        const bool tracing = Tracing();
        bool objectsFactored = false;
        if (tracing)
            BeginTrace(trace);

        for (int iteration = 0; iteration < total; ++iteration) {
            if (iteration == m_parameters.recollideIteration)
                RecollideMidStep();

            double alpha = m_parameters.alpha;
            if (m_parameters.postStabilize)
                alpha = iteration < iterations ? 1.0 : 0.0;

            const int every = std::max(1, m_parameters.objectSolveEvery);
            const bool solveObjects = iteration >= iterations - 1 || iteration % every == every - 1;
            const bool refactor = !objectsFactored || !m_parameters.objectFactorOnce;  // 小刻みの最初の物の解きで分解
            std::vector<std::pair<Vec3, Vec3>> before;  // objectJacobi: 物の塊の、この反復の前の Δ
            if (m_parameters.objectJacobi) {
                for (const LabBody& body : m_bodies)
                    before.emplace_back(body.deltaLinear, body.deltaAngular);
            }

            for (ObjectSystem& object : m_objects) {
                if (solveObjects)
                    SolveObject(object, alpha, refactor || ObjectStiffnessGrew(object));
            }

            objectsFactored = objectsFactored || solveObjects;
            std::vector<std::pair<Vec3, Vec3>> solved;  // 物の解きの結果を色の解きの後まで預ける
            if (m_parameters.objectJacobi) {
                for (size_t i = 0; i < m_bodies.size(); ++i) {
                    solved.emplace_back(m_bodies[i].deltaLinear, m_bodies[i].deltaAngular);
                    if (InObject((int)i))
                        std::tie(m_bodies[i].deltaLinear, m_bodies[i].deltaAngular) = before[i];
                }
            }

            for (int color = 0; color < m_colorCount; ++color) {
                for (size_t i = 0; i < m_bodies.size(); ++i) {
                    if (m_bodies[i].color == color && m_bodyObject[i] < 0)
                        SolveBody((int)i, alpha);
                }
            }

            for (size_t i = 0; i < solved.size(); ++i) {
                if (InObject((int)i))
                    std::tie(m_bodies[i].deltaLinear, m_bodies[i].deltaAngular) = solved[i];
            }

            if (iteration < iterations) {
                UpdateDuals(alpha);
                UpdateJointDuals(alpha);
            }

            if (tracing)
                TraceIteration(iteration, trace);

            if (iteration != iterations - 1)
                continue;

            for (LabBody& body : m_bodies) {
                if (!body.IsAwake())
                    continue;

                const Vec3 oldAngular = body.angularVelocity;
                body.previousVelocity = body.velocity;
                body.velocity = body.deltaLinear * (1 / SubstepTime());
                body.angularVelocity = body.deltaAngular * (1 / SubstepTime());

                const Vec3 gravityStep{0, -m_parameters.gravity * SubstepTime(), 0};
                const double kick = Length(body.velocity - body.previousVelocity - gravityStep) +
                                    Length(body.angularVelocity - oldAngular) * BoundingRadius(body);
                if (kick > m_stats.kick) {
                    m_stats.kick = kick;
                    m_stats.kickBody = (int)(&body - m_bodies.data());
                }
            }
        }

        ApplyDeferredPenalty();
        MeasureJointForces();
        Finish();
    }

    void AvbdSolver::ApplyDeferredPenalty() {
        if (!m_parameters.objectDeferPenalty)
            return;

        for (auto& [key, manifold] : m_manifolds) {
            for (int k = 0; k < manifold.count; ++k) {
                ContactPoint& point = manifold.points[k];
                for (int row = 0; row < 3; ++row) {
                    point.penalty[row] = std::min(point.penalty[row] + point.deferredPenalty[row], manifold.maxPenalty);
                    point.deferredPenalty[row] = 0;
                }
            }
        }

        for (Joint& joint : m_joints) {
            for (int row = 0; row < 6; ++row) {
                joint.penalty[row] = std::min(joint.penalty[row] + joint.deferredPenalty[row], joint.maxPenalty);
                joint.deferredPenalty[row] = 0;
            }
        }
    }

    void AvbdSolver::UpdateActivity() {
        for (size_t i = 0; i < m_bodies.size(); ++i) {
            const sim::PhysicsSceneBody& source = m_scene.bodies[i];
            m_bodies[i].active = m_tick >= source.spawnTick && m_tick < source.removeTick;
        }
    }

    void AvbdSolver::UpdateContacts() {
        UpdateJointGroups();
        std::map<std::pair<int, int>, Manifold> next;
        const double h = SubstepTime();
        const int count = (int)m_bodies.size();

        for (int a = 0; a < count; ++a) {
            for (int b = a + 1; b < count; ++b) {
                const LabBody& bodyA = m_bodies[a];
                const LabBody& bodyB = m_bodies[b];
                if (!bodyA.active || !bodyB.active || (!bodyA.IsDynamic() && !bodyB.IsDynamic()))
                    continue;

                // スリープした塊の接触は預けてある(m_sleepingManifolds)。ウェイク中の塊と触れる組はティックの頭でウェイクした
                if (bodyA.asleep || bodyB.asleep)
                    continue;

                if (SkipsContact(a, b))
                    continue;

                // 速さぶん広げた余裕(先読みの接触。速い物が 1 刻みで食い込まないように)
                const double radiusA = BoundingRadius(bodyA);
                const double radiusB = BoundingRadius(bodyB);
                const double relativeSpeed = Length(bodyA.velocity - bodyB.velocity) +
                                             Length(bodyA.angularVelocity) * radiusA +
                                             Length(bodyB.angularVelocity) * radiusB;
                const double margin = m_parameters.collisionMargin + relativeSpeed * h;
                if (Length(bodyA.position - bodyB.position) > radiusA + radiusB + margin)
                    continue;

                ContactGeometry geometry;
                if (!CollidePair(bodyA, ShapeOf(bodyA), bodyB, ShapeOf(bodyB), margin, geometry))
                    continue;

                const double massA = bodyA.IsDynamic() ? bodyA.mass : 0;
                const double massB = bodyB.IsDynamic() ? bodyB.mass : 0;
                Manifold manifold{.bodyA = a,
                                  .bodyB = b,
                                  .normal = geometry.normal,
                                  .friction = m_scene.frictionQ16 / 65536.0,
                                  .pairMass = std::max(massA, massB)};

                const auto previous = m_manifolds.find({a, b});
                const Mat3 inverseA = Transpose(RotationMatrix(bodyA.rotation));
                const Mat3 inverseB = Transpose(RotationMatrix(bodyB.rotation));
                manifold.minPenalty = std::max(m_parameters.penaltyMin,
                                               m_parameters.startPenaltyScale * manifold.pairMass / (h * h));
                const double startPenalty = manifold.minPenalty;
                const double lighterMass = !bodyA.IsDynamic() ? massB
                                                              : (!bodyB.IsDynamic() ? massA : std::min(massA, massB));
                manifold.maxPenalty = std::max(
                    manifold.minPenalty,
                    std::min(m_parameters.penaltyMax, m_parameters.penaltyRatioMax * lighterMass / (h * h)));

                manifold.allowance = UpdateAllowance({a, b}, h);
                for (int k = 0; k < geometry.count; ++k) {
                    const ContactPointGeometry& source = geometry.points[k];
                    m_stats.maxExcessPenetration = std::max(m_stats.maxExcessPenetration,
                                                            -source.separation - manifold.allowance);
                    ContactPoint point{.feature = source.feature,
                                       .normal = PointNormal(geometry, source),
                                       .localA = inverseA * (source.pointA - bodyA.position),
                                       .localB = inverseB * (source.pointB - bodyB.position)};
                    point.penalty = {startPenalty, startPenalty, startPenalty};
                    if (-source.separation > m_stats.maxPenetration) {
                        m_stats.maxPenetration = -source.separation;
                        m_stats.deepestBodyA = a;
                        m_stats.deepestBodyB = b;
                        m_stats.deepestFeature = source.feature;
                        m_stats.deepestIsNew = previous == m_manifolds.end();
                        m_stats.deepestApproach = -Dot(geometry.normal, bodyB.velocity - bodyA.velocity);
                    }

                    if (previous != m_manifolds.end()) {
                        const Manifold& old = previous->second;
                        for (int j = 0; j < old.count; ++j) {
                            if (old.points[j].feature != point.feature)
                                continue;

                            point.lambda = old.points[j].lambda;
                            point.penalty = old.points[j].penalty;
                            point.stick = old.points[j].stick;
                            if (point.stick) {
                                point.localA = old.points[j].localA;
                                point.localB = old.points[j].localB;
                            }
                        }
                    }

                    manifold.points[manifold.count++] = point;
                }

                if (previous != m_manifolds.end())
                    MatchByProximity(bodyA, previous->second, manifold);

                m_stats.contactCount += manifold.count;
                next.emplace(std::pair{a, b}, manifold);
            }
        }

        // 離れた組の許した食い込みは捨てる(スリープした塊の組は預けたまま)
        std::erase_if(m_overlapAllowance, [&](const auto& entry) {
            const auto [a, b] = entry.first;
            return !next.contains(entry.first) && !m_bodies[a].asleep && !m_bodies[b].asleep;
        });

        m_manifolds = std::move(next);
        for (auto& list : m_bodyManifolds)
            list.clear();

        for (auto& [key, manifold] : m_manifolds) {
            m_bodyManifolds[manifold.bodyA].emplace_back(&manifold, true);
            m_bodyManifolds[manifold.bodyB].emplace_back(&manifold, false);
        }

        UpdateBetas();
    }

    // --- 初めの重なり(T-1491b)---
    int AvbdSolver::AllowCurrentOverlap() {
        UpdateActivity();
        UpdateJointGroups();
        m_overlapAllowance.clear();
        const int count = (int)m_bodies.size();
        for (int a = 0; a < count; ++a) {
            for (int b = a + 1; b < count; ++b) {
                const LabBody& bodyA = m_bodies[a];
                const LabBody& bodyB = m_bodies[b];
                if (!bodyA.active || !bodyB.active || (!bodyA.IsDynamic() && !bodyB.IsDynamic()) || SkipsContact(a, b))
                    continue;

                ContactGeometry geometry;
                if (!CollidePair(bodyA, ShapeOf(bodyA), bodyB, ShapeOf(bodyB), 0, geometry))
                    continue;

                double depth = 0;
                for (int k = 0; k < geometry.count; ++k)
                    depth = std::max(depth, -geometry.points[k].separation);

                if (depth > 0)
                    m_overlapAllowance[{a, b}] = depth;
            }
        }

        return (int)m_overlapAllowance.size();
    }

    void AvbdSolver::UpdateJointGroups() {
        m_jointGroup.clear();
        if (!m_parameters.skipContactsInsideObject)
            return;

        m_jointGroup.resize(m_bodies.size());
        std::iota(m_jointGroup.begin(), m_jointGroup.end(), 0);
        const auto find = [&](int index) {
            while (m_jointGroup[index] != index) {
                m_jointGroup[index] = m_jointGroup[m_jointGroup[index]];
                index = m_jointGroup[index];
            }

            return index;
        };
        for (const Joint& joint : m_joints) {
            if (joint.broken || !m_bodies[joint.bodyA].IsDynamic() || !m_bodies[joint.bodyB].IsDynamic())
                continue;

            const int rootA = find(joint.bodyA);
            const int rootB = find(joint.bodyB);
            m_jointGroup[std::max(rootA, rootB)] = std::min(rootA, rootB);
        }

        for (int i = 0; i < (int)m_jointGroup.size(); ++i)
            m_jointGroup[i] = find(i);
    }

    bool AvbdSolver::SkipsContact(int a, int b) const {
        if (IsJoined(a, b))
            return true;

        return (size_t)a < m_jointGroup.size() && (size_t)b < m_jointGroup.size() && m_jointGroup[a] == m_jointGroup[b];
    }

    // 許した食い込みを overlapRecoverySpeed × h ずつ減らす(押し出す速さを入れずにゆっくり直す)。
    // 今の食い込みまで下げる形は、深い重なりで分離軸が浅い向きへ一時だけ替わると許した分が一度に消えて押し出しが出たのでやめた
    double AvbdSolver::UpdateAllowance(std::pair<int, int> pair, double h) {
        const auto found = m_overlapAllowance.find(pair);
        if (found == m_overlapAllowance.end())
            return 0;

        const double allowance = found->second - m_parameters.overlapRecoverySpeed * h;
        if (allowance <= 0) {
            m_overlapAllowance.erase(found);
            return 0;
        }

        found->second = allowance;
        return allowance;
    }

    // 特徴の番号が合わなかった点(切り抜きの境界にかかった頂点・4 点の選び方が変わった)は、
    // 特徴で使われなかった前の点のうち一番近いもの(proximityMatch 以内・法線が近い)から λ と硬さを引き継ぐ(1 対 1)。
    // 静止している山で、荷重のかかった点の λ が刻みごとに 0 に戻って揺れ続けるのを防ぐ(T-0091)
    void AvbdSolver::MatchByProximity(const LabBody& bodyA, const Manifold& old, Manifold& manifold) const {
        std::array<bool, 8> usedOld{};
        std::array<bool, 8> matchedNew{};
        for (int k = 0; k < manifold.count; ++k) {
            for (int j = 0; j < old.count; ++j) {
                if (old.points[j].feature != manifold.points[k].feature)
                    continue;

                usedOld[j] = true;
                matchedNew[k] = true;
            }
        }

        const Mat3 rotationA = RotationMatrix(bodyA.rotation);
        for (int k = 0; k < manifold.count; ++k) {
            if (matchedNew[k])
                continue;

            ContactPoint& point = manifold.points[k];
            const Vec3 here = rotationA * point.localA;
            int nearestIndex = -1;
            double nearest = m_parameters.proximityMatch;
            for (int j = 0; j < old.count; ++j) {
                const double distance = Length(here - rotationA * old.points[j].localA);
                if (usedOld[j] || distance >= nearest || Dot(old.points[j].normal, point.normal) < 0.95)
                    continue;

                nearest = distance;
                nearestIndex = j;
            }

            if (nearestIndex < 0)
                continue;

            usedOld[nearestIndex] = true;
            point.lambda = old.points[nearestIndex].lambda;
            point.penalty = old.points[nearestIndex].penalty;
        }
    }

    // 硬さの増え方 β = βkg × 組の両方に触れている物の中で一番重い質量。
    // 軽い物どうし・軽い物と地面の組も、上に重い物が載れば速く硬くなる(重い物に押されて潰れるのを少ない反復で止める。T-0091)
    void AvbdSolver::UpdateBetas() {
        std::vector<double> touchingMass(m_bodies.size(), 0);
        const auto massOf = [&](int index) {
            return m_bodies[index].IsDynamic() ? m_bodies[index].mass : 0.0;
        };
        for (size_t i = 0; i < m_bodies.size(); ++i)
            touchingMass[i] = massOf((int)i);

        for (const auto& [key, manifold] : m_manifolds) {
            touchingMass[manifold.bodyA] = std::max(touchingMass[manifold.bodyA], massOf(manifold.bodyB));
            touchingMass[manifold.bodyB] = std::max(touchingMass[manifold.bodyB], massOf(manifold.bodyA));
        }

        for (auto& [key, manifold] : m_manifolds) {
            const double scale = std::max(touchingMass[manifold.bodyA], touchingMass[manifold.bodyB]);
            manifold.beta = m_parameters.betaPerKilogram * scale;
        }
    }

    // 反復の途中で、今の推定の姿勢(刻みの初め + Δ)で接触を探し直し、まだ無い特徴の点を足す(回って当たる角・跳ね返りで当たる面)。
    // 足した点も刻みの初めの姿勢で線形化する(ほかの点と同じ式)。組は増やさない(彩色が変わるため)。
    // 止まっている組(1 刻みの動きが recollideMinMotion 以下)は探さない(静止の釣り合いを崩さないため)
    void AvbdSolver::RecollideMidStep() {
        const auto motion = [](const LabBody& body) {
            return body.IsDynamic() ? Length(body.deltaLinear) + Length(body.deltaAngular) * BoundingRadius(body) : 0.0;
        };
        const auto pose = [&](const LabBody& body) -> BoxShape {
            if (!body.IsDynamic())
                return ShapeOf(body);

            return {body.startPosition + body.deltaLinear,
                    RotationMatrix(Integrate(body.startRotation, body.deltaAngular)), body.halfExtent};
        };

        for (auto& [key, manifold] : m_manifolds) {
            const LabBody& a = m_bodies[manifold.bodyA];
            const LabBody& b = m_bodies[manifold.bodyB];
            if (motion(a) + motion(b) <= m_parameters.recollideMinMotion)
                continue;

            const BoxShape shapeA = pose(a);
            const BoxShape shapeB = pose(b);
            ContactGeometry geometry;
            if (!CollidePair(a, shapeA, b, shapeB, m_parameters.collisionMargin, geometry))
                continue;

            const Mat3 inverseA = Transpose(shapeA.rotation);
            const Mat3 inverseB = Transpose(shapeB.rotation);
            for (int k = 0; k < geometry.count && manifold.count < (int)manifold.points.size(); ++k) {
                const ContactPointGeometry& source = geometry.points[k];
                const auto first = manifold.points.begin();
                const bool known = std::any_of(first, first + manifold.count, [&](const ContactPoint& point) {
                    return point.feature == source.feature;
                });
                if (known)
                    continue;

                ContactPoint point{.feature = source.feature,
                                   .normal = PointNormal(geometry, source),
                                   .localA = inverseA * (source.pointA - shapeA.center),
                                   .localB = inverseB * (source.pointB - shapeB.center)};
                point.penalty = {manifold.minPenalty, manifold.minPenalty, manifold.minPenalty};
                LinearizePoint(manifold, point);
                manifold.points[manifold.count++] = point;
                ++m_stats.contactCount;
            }
        }
    }

    void AvbdSolver::WarmStart() {
        const SolverParameters& p = m_parameters;
        for (auto& [key, manifold] : m_manifolds) {
            for (int k = 0; k < manifold.count; ++k) {
                ContactPoint& point = manifold.points[k];
                for (int row = 0; row < 3; ++row) {
                    if (!p.postStabilize)
                        point.lambda[row] *= p.alpha * p.gamma;

                    point.penalty[row] = std::clamp(point.penalty[row] * p.gamma, manifold.minPenalty,
                                                    manifold.maxPenalty);
                }
            }
        }
    }

    void AvbdSolver::InitializeBodies() {
        const double h = SubstepTime();
        const Vec3 gravity{0, -m_parameters.gravity, 0};

        for (LabBody& body : m_bodies) {
            body.startPosition = body.position;
            body.startRotation = body.rotation;
            body.deltaLinear = {};
            body.deltaAngular = {};
            body.color = -1;
            if (!body.IsAwake())
                continue;

            const Mat3 rotation = RotationMatrix(body.rotation);
            const Mat3 inertia{
                {Vec3{body.inertiaLocal.x, 0, 0}, Vec3{0, body.inertiaLocal.y, 0}, Vec3{0, 0, body.inertiaLocal.z}}};
            body.inertiaWorld = rotation * inertia * Transpose(rotation);
            body.inertialLinear = body.velocity * h + gravity * (h * h) + body.externalForce * (h * h / body.mass);
            body.inertialAngular = body.angularVelocity * h;

            // 初めの推定: 前の刻みで重力の向きに加速していた割合だけ重力を入れる(AVBD の適応的なウォームスタート)
            const Vec3 acceleration = (body.velocity - body.previousVelocity) * (1 / h);
            const double weight = std::clamp(-acceleration.y / m_parameters.gravity, 0.0, 1.0);
            body.deltaLinear = body.velocity * h + gravity * (h * h * weight);
            body.deltaAngular = body.inertialAngular;
        }
    }

    void AvbdSolver::Linearize() {
        for (auto& [key, manifold] : m_manifolds) {
            for (int k = 0; k < manifold.count; ++k)
                LinearizePoint(manifold, manifold.points[k]);
        }
    }

    // 刻みの初めの姿勢で 1 点を線形化する(法線は点ごと)
    void AvbdSolver::LinearizePoint(const Manifold& manifold, ContactPoint& point) const {
        const LabBody& a = m_bodies[manifold.bodyA];
        const LabBody& b = m_bodies[manifold.bodyB];
        const Vec3 armA = RotationMatrix(a.startRotation) * point.localA;
        const Vec3 armB = RotationMatrix(b.startRotation) * point.localB;
        const Vec3 gap = (b.startPosition + armB) - (a.startPosition + armA);
        const auto tangents = TangentBasis(point.normal);
        point.basis = {point.normal, tangents[0], tangents[1]};

        for (int row = 0; row < 3; ++row) {
            const Vec3 direction = point.basis[row];
            point.c0[row] = Dot(direction, gap);
            point.angularA[row] = -Cross(armA, direction);
            point.angularB[row] = Cross(armB, direction);
        }
    }

    double AvbdSolver::ConstraintValue(const Manifold& manifold, const ContactPoint& point, int row,
                                       double alpha) const {
        const LabBody& a = m_bodies[manifold.bodyA];
        const LabBody& b = m_bodies[manifold.bodyB];
        const Vec3 direction = point.basis[row];

        // 法線の行で離れている(c0 > 0)ときは、隙間をそのまま使う(先読みの接触。α で消すと、離れた物が触れているように押し合う)。
        // α で弱めるのは食い込みと接線のずれ(刻みの初めにある誤差)だけ。
        // 本反復(α = 1)では gapSlop 以下の隙間は触れているとみなす: 仕上げ(α = 0)が少し押し出し過ぎて作った隙間に、
        // 次の刻みで落ちて速度が出る(毎刻み続いて滑り・崩れになる)のを防ぐ(T-0091)
        // 許した初めの食い込み(T-1491b)までは誤差 0 とみなす: 仕上げ(α = 0)で押し出すのは、それを超えた分だけ
        double start = point.c0[row];
        if (row == 0 && start < 0 && manifold.allowance > 0)
            start = std::min(0.0, start + manifold.allowance);

        const double gapThreshold = alpha == 1.0 ? m_parameters.gapSlop : 0.0;
        const bool isGap = row == 0 && start > gapThreshold;
        const double initial = isGap ? start : start * (1 - alpha);

        return initial - Dot(direction, a.deltaLinear) + Dot(point.angularA[row], a.deltaAngular) +
               Dot(direction, b.deltaLinear) + Dot(point.angularB[row], b.deltaAngular);
    }

    // 拘束でつながる物どうしが違う色になるように塗る(Jones-Plassmann: 番号のハッシュを優先度に。GPU でも同じ色になる)
    void AvbdSolver::ColorBodies() {
        const int count = (int)m_bodies.size();
        std::vector<std::vector<int>> neighbors(count);
        for (auto& [key, manifold] : m_manifolds) {
            if (!m_bodies[manifold.bodyA].IsDynamic() || !m_bodies[manifold.bodyB].IsDynamic())
                continue;

            neighbors[manifold.bodyA].push_back(manifold.bodyB);
            neighbors[manifold.bodyB].push_back(manifold.bodyA);
        }

        for (const Joint& joint : m_joints) {
            if (joint.broken || JointAsleep(joint) || !m_bodies[joint.bodyA].IsDynamic() ||
                !m_bodies[joint.bodyB].IsDynamic())
                continue;

            neighbors[joint.bodyA].push_back(joint.bodyB);
            neighbors[joint.bodyB].push_back(joint.bodyA);
        }

        const auto priority = [](int index) {
            return std::pair{Mix((uint64_t)index + 1), index};
        };
        m_colorCount = 0;
        bool remaining = true;
        while (remaining) {
            remaining = false;
            std::vector<int> chosen;
            for (int i = 0; i < count; ++i) {
                const LabBody& body = m_bodies[i];
                if (!body.IsAwake() || body.color >= 0)
                    continue;

                remaining = true;
                const bool isLocalMaximum = std::ranges::all_of(
                    neighbors[i], [&](int j) { return m_bodies[j].color >= 0 || priority(j) < priority(i); });
                if (isLocalMaximum)
                    chosen.push_back(i);
            }

            for (int i : chosen) {
                int color = 0;
                while (std::ranges::any_of(neighbors[i], [&](int j) { return m_bodies[j].color == color; }))
                    ++color;

                m_bodies[i].color = color;
                m_colorCount = std::max(m_colorCount, color + 1);
            }
        }

        m_stats.colorCount = m_colorCount;
    }

    void AvbdSolver::SolveBody(int index, double alpha) {
        LabBody& body = m_bodies[index];
        Mat6 lhs{};
        Vec6 rhs{};
        AddBodyTerms(index, alpha, lhs, rhs);
        AddJointTerms(index, alpha, lhs, rhs);
        const Vec6 step = SolveSymmetric6(lhs, rhs);
        body.deltaLinear -= Vec3{step[0], step[1], step[2]};
        body.deltaAngular -= Vec3{step[3], step[4], step[5]};
    }

    void AvbdSolver::AddBodyTerms(int index, double alpha, Mat6& lhs, Vec6& rhs) const {
        const LabBody& body = m_bodies[index];
        const double h2 = SubstepTime() * SubstepTime();

        // 慣性の項: M/h² と M/h² (Δ − 慣性の目標)
        const Vec3 linearError = (body.deltaLinear - body.inertialLinear) * (body.mass / h2);
        const Vec3 angularError = body.inertiaWorld * (body.deltaAngular - body.inertialAngular);
        for (int i = 0; i < 3; ++i) {
            lhs[i][i] += body.mass / h2;
            rhs[i] += linearError[i];
            rhs[i + 3] += angularError[i] / h2;
            for (int j = 0; j < 3; ++j)
                lhs[i + 3][j + 3] += body.inertiaWorld.row[i][j] / h2;
        }

        // 拘束の項: J f と k J Jᵀ
        for (const auto& [manifold, isA] : m_bodyManifolds[index]) {
            for (int k = 0; k < manifold->count; ++k) {
                const ContactPoint& point = manifold->points[k];
                const double frictionBound = manifold->friction * std::abs(point.lambda[0]);

                for (int row = 0; row < 3; ++row) {
                    const double lower = row == 0 ? -INFINITE_FORCE : -frictionBound;
                    const double upper = row == 0 ? 0 : frictionBound;
                    const double c = ConstraintValue(*manifold, point, row, alpha);
                    const double unclamped = point.penalty[row] * c + point.lambda[row];
                    const double force = std::clamp(unclamped, lower, upper);
                    const bool isActive = unclamped > lower && unclamped < upper;
                    if (m_parameters.activeHessianOnly && !isActive && force == 0)
                        continue;

                    const Vec3 linear = isA ? -point.basis[row] : point.basis[row];
                    const Vec3 angular = isA ? point.angularA[row] : point.angularB[row];
                    const Vec6 jacobian{linear.x, linear.y, linear.z, angular.x, angular.y, angular.z};

                    for (int i = 0; i < 6; ++i) {
                        rhs[i] += jacobian[i] * force;
                        for (int j = 0; j < 6; ++j)
                            lhs[i][j] += point.penalty[row] * jacobian[i] * jacobian[j];
                    }
                }
            }
        }
    }

    void AvbdSolver::UpdateDuals(double alpha) {
        const SolverParameters& p = m_parameters;
        for (auto& [key, manifold] : m_manifolds) {
            const bool frozen = p.objectFreezePenalty && (InObject(manifold.bodyA) || InObject(manifold.bodyB));
            const double beta = manifold.beta;
            for (int k = 0; k < manifold.count; ++k) {
                ContactPoint& point = manifold.points[k];
                const double frictionBound = manifold.friction * std::abs(point.lambda[0]);

                for (int row = 0; row < 3; ++row) {
                    const double lower = row == 0 ? -INFINITE_FORCE : -frictionBound;
                    const double upper = row == 0 ? 0 : frictionBound;
                    const double c = ConstraintValue(manifold, point, row, alpha);
                    point.lambda[row] = std::clamp(point.penalty[row] * c + point.lambda[row], lower, upper);
                    if (point.lambda[row] <= lower || point.lambda[row] >= upper)
                        continue;

                    if (frozen) {
                        if (p.objectDeferPenalty)
                            point.deferredPenalty[row] += beta * std::abs(c);
                    } else {
                        point.penalty[row] = std::min(point.penalty[row] + beta * std::abs(c), manifold.maxPenalty);
                    }
                }

                const double tangentialDrift = std::sqrt(point.c0[1] * point.c0[1] + point.c0[2] * point.c0[2]);
                point.stick = std::abs(point.lambda[1]) < frictionBound && std::abs(point.lambda[2]) < frictionBound &&
                              tangentialDrift < p.stickThreshold;
            }
        }
    }

    // --- 反復ごとの記録(T-1505)---
    bool AvbdSolver::Tracing() const {
        const int64_t tick = (int64_t)m_tick;
        return m_parameters.traceFromTick >= 0 && tick >= m_parameters.traceFromTick &&
               tick <= m_parameters.traceToTick;
    }

    void AvbdSolver::BeginTrace(IterationTrace& trace) const {
        for (const auto& [key, manifold] : m_manifolds) {
            trace.contactCount.push_back(manifold.count);
            for (int k = 0; k < manifold.count; ++k) {
                for (int row = 0; row < 3; ++row)
                    trace.contactPenalty.push_back(manifold.points[k].penalty[row]);
            }
        }

        for (const Joint& joint : m_joints) {
            for (int row = 0; row < 6; ++row)
                trace.jointPenalty.push_back(joint.penalty[row]);
        }

        for (const LabBody& body : m_bodies)
            trace.delta.push_back(body.deltaLinear);
    }

    // 1 反復の終わり: 接触(物の塊に触れる組とほか)・硬いジョイントの行の硬さの最大と初めとの比・|λ|・|C|、塊の動き
    void AvbdSolver::TraceIteration(int iteration, IterationTrace& trace) const {
        struct RowSummary {
            double penalty = 0;
            double ratio = 0;
            double lambda = 0;
            double value = 0;
            int added = 0;  // 探し直しで足した点(分解した左辺に入っていない)
        };
        RowSummary objectContacts;
        RowSummary otherContacts;
        size_t cursor = 0;
        size_t manifoldIndex = 0;
        for (const auto& [key, manifold] : m_manifolds) {
            const bool touchesObject = (m_bodyObject.size() > (size_t)manifold.bodyA &&
                                        m_bodyObject[manifold.bodyA] >= 0) ||
                                       (m_bodyObject.size() > (size_t)manifold.bodyB &&
                                        m_bodyObject[manifold.bodyB] >= 0);
            RowSummary& summary = touchesObject ? objectContacts : otherContacts;
            const int known = manifoldIndex < trace.contactCount.size() ? trace.contactCount[manifoldIndex] : 0;
            for (int k = 0; k < manifold.count; ++k) {
                const ContactPoint& point = manifold.points[k];
                for (int row = 0; row < 3; ++row) {
                    summary.penalty = std::max(summary.penalty, point.penalty[row]);
                    summary.lambda = std::max(summary.lambda, std::abs(point.lambda[row]));
                    summary.value = std::max(summary.value, std::abs(ConstraintValue(manifold, point, row, 1.0)));
                    if (k < known)
                        summary.ratio = std::max(summary.ratio,
                                                 point.penalty[row] / trace.contactPenalty[cursor + k * 3 + row]);
                }

                if (k >= known)
                    ++summary.added;
            }

            cursor += (size_t)known * 3;
            ++manifoldIndex;
        }

        RowSummary joints;
        for (size_t index = 0; index < m_joints.size(); ++index) {
            const Joint& joint = m_joints[index];
            if (joint.broken || JointAsleep(joint))
                continue;

            const JointRows rows = EvaluateJoint(joint, false);
            for (int row = 0; row < 6; ++row) {
                if (!Joint::IsHard(joint.stiffness[row]))
                    continue;

                const double start = trace.jointPenalty[index * 6 + row];
                joints.penalty = std::max(joints.penalty, joint.penalty[row]);
                joints.ratio = std::max(joints.ratio, start > 0 ? joint.penalty[row] / start : 0.0);
                joints.lambda = std::max(joints.lambda, std::abs(joint.lambda[row]));
                joints.value = std::max(joints.value, std::abs(RowValue(joint, rows, row, 1.0)));
            }
        }

        double objectMove = 0;
        double otherMove = 0;
        double largestDelta = 0;
        int largestBody = -1;
        for (size_t i = 0; i < m_bodies.size(); ++i) {
            const LabBody& body = m_bodies[i];
            if (!body.IsAwake())
                continue;

            const double move = Length(body.deltaLinear - trace.delta[i]);
            const bool inObject = i < m_bodyObject.size() && m_bodyObject[i] >= 0;
            (inObject ? objectMove : otherMove) = std::max(inObject ? objectMove : otherMove, move);
            if (Length(body.deltaLinear) > largestDelta) {
                largestDelta = Length(body.deltaLinear);
                largestBody = (int)i;
            }

            trace.delta[i] = body.deltaLinear;
        }

        Log(Channel::Physics, Level::Info,
            "trace ティック {} 反復 {}: 接触(物) k {:.3g} 比 {:.3g} λ {:.3g} C {:.3g} 足した点 {} / 接触(ほか) k "
            "{:.3g} 比 "
            "{:.3g} λ {:.3g} C {:.3g} / ジョイント k {:.3g} 比 {:.3g} λ {:.3g} C {:.3g} / 動き 物 {:.3g} ほか {:.3g} / "
            "最大の Δ {:.3g} m(塊 {}・物 {})",
            m_tick, iteration, objectContacts.penalty, objectContacts.ratio, objectContacts.lambda,
            objectContacts.value, objectContacts.added, otherContacts.penalty, otherContacts.ratio,
            otherContacts.lambda, otherContacts.value, joints.penalty, joints.ratio, joints.lambda, joints.value,
            objectMove, otherMove, largestDelta, largestBody,
            largestBody >= 0 && (size_t)largestBody < m_bodyObject.size() ? m_bodyObject[largestBody] : -1);
    }

    void AvbdSolver::Finish() {
        m_stats.energy = 0;
        for (LabBody& body : m_bodies) {
            if (body.IsAwake()) {
                body.position = body.startPosition + body.deltaLinear;
                body.rotation = Integrate(body.startRotation, body.deltaAngular);

                const double speed = Length(body.velocity) + Length(body.angularVelocity) * BoundingRadius(body);
                m_stats.maxSpeed = std::max(m_stats.maxSpeed, speed);
            }

            m_stats.energy += MechanicalEnergy(body, m_parameters.gravity);  // スリープした塊も位置エネルギーを数える
        }
    }

}  // namespace bicameral::lab
