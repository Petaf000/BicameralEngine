// physics_world.cpp — 整数の AVBD の CPU の世界(physics_world.h)。物ごと・組ごとの手順は shaders/common/physics_step.hlsli(GPU と共通)、
// 式は physics_*.hlsli。手順と分岐は試作(tools/physics_lab/avbd_solver.cpp)に合わせてある(違いは整数の単位と丸めだけ)。
#include "sim/physics_world.h"

#include <algorithm>
#include <limits>
#include <ranges>

namespace bicameral::sim {

    namespace {

        using namespace bicameral::physics;
        using namespace bicameral::fx;

        uint32_t BitsOf(int64_t value) {
            return value == 0 ? 0 : FxMsbU64(FxAbsU64(value)) + 1;
        }

    }  // namespace

    PhysicsBody MakePhysicsBody(const PhysicsSceneBody& source, int64_t rate) {
        PhysicsBody body{};
        body.halfExtent = PxMakeVec3(source.halfExtent[0], source.halfExtent[1], source.halfExtent[2]);
        body.massMilligrams = source.massMilligrams;
        body.massOverH2 = PxMassOverStepSquared(source.massMilligrams, rate);

        const PxVec3 h = body.halfExtent;
        body.inertiaOverH2 = PxMakeVec3(PxBoxInertiaOverStepSquared(body.massMilligrams, h.y, h.z, rate),
                                        PxBoxInertiaOverStepSquared(body.massMilligrams, h.x, h.z, rate),
                                        PxBoxInertiaOverStepSquared(body.massMilligrams, h.x, h.y, rate));
        body.boundingRadius = (int64_t)PxLength(h);
        body.spawnTick = source.spawnTick;
        body.removeTick = source.removeTick;
        body.position = PxMakeVec3(source.position[0], source.position[1], source.position[2]);
        body.rotation = PxQuatNormalize(
            PxMakeQuat(source.rotation[0], source.rotation[1], source.rotation[2], source.rotation[3]));
        body.color = PX_NO_COLOR;
        body.rollingResistanceQ16 = source.rollingResistanceQ16;

        return body;
    }

    PhysicsJoint MakePhysicsJoint(const PhysicsSceneJoint& source, std::span<const PhysicsBody> bodies) {
        PhysicsJoint joint{};
        joint.bodyA = source.bodyA;
        joint.bodyB = source.bodyB;
        joint.localA = PxMakeVec3(source.localA[0], source.localA[1], source.localA[2]);
        joint.localB = PxMakeVec3(source.localB[0], source.localB[1], source.localB[2]);
        joint.restRelative = PxJointRestRelative(bodies[source.bodyA].rotation, bodies[source.bodyB].rotation);
        for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r)
            joint.stiffness[r] = source.stiffness[r];

        joint.breakForce = source.breakForce;
        joint.breakShear = source.breakShear;
        joint.breakTorque = source.breakTorque;
        joint.damageThresholdQ16 = source.damageThresholdQ16;
        joint.damageRateQ16 = source.damageRateQ16;

        return joint;
    }

    PhysicsEnergyLedger SumPhysicsEnergy(std::span<const PhysicsBody> bodies) {
        PhysicsEnergyLedger ledger;
        for (const PhysicsBody& body : bodies) {
            ledger.dissipatedEnergy += body.dissipatedEnergy;
            if (PxIsDynamic(body) && body.active != 0)
                ledger.mechanicalEnergy += body.mechanicalEnergy;
        }

        return ledger;
    }

    PhysicsWorld::PhysicsWorld(const PhysicsScene& scene, const PxParameters& parameters)
        : m_scene(scene), m_parameters(parameters), m_rate(PxStepRate(parameters)) {
        for (const PhysicsSceneBody& source : scene.bodies)
            m_bodies.push_back(MakePhysicsBody(source, m_rate));

        m_bodyManifolds.resize(m_bodies.size());
        m_bodyJoints.resize(m_bodies.size());
        for (const PhysicsSceneJoint& source : scene.joints) {
            const auto index = (uint32_t)m_joints.size();
            m_joints.push_back(MakePhysicsJoint(source, m_bodies));
            m_bodyJoints[source.bodyA].emplace_back(index, true);
            m_bodyJoints[source.bodyB].emplace_back(index, false);
        }
    }

    void PhysicsWorld::Step() {
        m_stats = {};
        m_heatEntries.clear();
        UpdateActivity();
        for (uint32_t i = 0; i < m_parameters.substeps; ++i)
            Substep();

        UpdateJointDamage();
        ReturnHeat();
        ++m_tick;
    }

    void PhysicsWorld::Substep() {
        UpdateContacts();
        WarmStart();
        InitializeBodies();
        Linearize();
        ColorBodies();

        // 本反復は α = 1(新しい誤差だけ防ぐ)、最後の 1 回は α = 0(残りの誤差を直す。速度には入れない)
        const uint32_t iterations = m_parameters.iterations;
        for (uint32_t iteration = 0; iteration <= iterations; ++iteration) {
            if (iteration == m_parameters.recollideIteration)
                RecollideMidStep();

            const int64_t alphaQ16 = iteration < iterations ? PX_ALPHA_ONE_Q16 : 0;
            for (int32_t color = 0; color < m_colorCount; ++color)
                SolveColor(color, alphaQ16);

            if (iteration < iterations)
                UpdateDuals(alphaQ16);

            if (iteration + 1 == iterations) {
                CollectHeatEntries();  // λ が決まり、速度がまだ小刻みの初めの値の所(T-0542)
                UpdateVelocities();
            }
        }

        Finish();
    }

    void PhysicsWorld::UpdateActivity() {
        for (PhysicsBody& body : m_bodies)
            body.active = PxIsActiveAt(body, m_tick);
    }

    // 近い組ごとに接触を作り、前の刻みの同じ組から引き継ぐ
    void PhysicsWorld::UpdateContacts() {
        std::map<std::pair<uint32_t, uint32_t>, PhysicsManifold> next;
        const auto count = (uint32_t)m_bodies.size();
        for (uint32_t a = 0; a < count; ++a) {
            for (uint32_t b = a + 1; b < count; ++b) {
                const PhysicsBody& bodyA = m_bodies[a];
                const PhysicsBody& bodyB = m_bodies[b];
                const int64_t margin = PxPairMargin(bodyA, bodyB, m_parameters, m_rate);
                if (margin < 0 || IsJoined(a, b))  // D-739: 直接ジョイントでつながった組は当たりを取らない
                    continue;

                const PxContactGeometry geometry = PxCollideBoxes(PxShapeOf(bodyA), PxShapeOf(bodyB), margin);
                if (geometry.count == 0)
                    continue;

                const auto found = m_manifolds.find({a, b});
                const PxPreviousManifold previous{found != m_manifolds.end() ? found->second : PhysicsManifold{}};
                const PhysicsManifold manifold = PxBuildManifold(a, b, bodyA, bodyB, geometry, m_scene.frictionQ16,
                                                                 previous, m_parameters, m_rate);
                m_stats.maxPenetration = std::max(m_stats.maxPenetration, PxMaxPenetration(geometry));
                m_stats.contactCount += manifold.count;
                next.emplace(std::pair{a, b}, manifold);
            }
        }

        m_manifolds = std::move(next);
        for (auto& list : m_bodyManifolds)
            list.clear();

        for (const auto& [key, manifold] : m_manifolds) {
            m_bodyManifolds[manifold.bodyA].emplace_back(&manifold, true);
            m_bodyManifolds[manifold.bodyB].emplace_back(&manifold, false);
        }

        UpdateBetas();
    }

    // 硬さの増え方 β = βkg × 組の両方に触れている物の中で一番重い質量(physics_step.hlsli の PxBetaOf)
    void PhysicsWorld::UpdateBetas() {
        std::vector<uint64_t> touchingMass(m_bodies.size());
        for (uint32_t i = 0; i < m_bodies.size(); ++i)
            touchingMass[i] = PxTouchMass(m_bodies[i]);

        for (const auto& [key, manifold] : m_manifolds) {
            touchingMass[manifold.bodyA] = std::max(touchingMass[manifold.bodyA],
                                                    PxTouchMass(m_bodies[manifold.bodyB]));
            touchingMass[manifold.bodyB] = std::max(touchingMass[manifold.bodyB],
                                                    PxTouchMass(m_bodies[manifold.bodyA]));
        }

        for (auto& [key, manifold] : m_manifolds) {
            const uint64_t mass = std::max(touchingMass[manifold.bodyA], touchingMass[manifold.bodyB]);
            manifold.beta = PxBetaOf(mass, m_parameters);
        }
    }

    void PhysicsWorld::WarmStart() {
        for (auto& [key, manifold] : m_manifolds)
            manifold = PxWarmStartManifold(manifold, m_parameters.gammaQ16);
    }

    void PhysicsWorld::InitializeBodies() {
        for (PhysicsBody& body : m_bodies)
            body = PxInitializeBody(body, m_rate, m_parameters.gravity);
    }

    void PhysicsWorld::Linearize() {
        for (auto& [key, manifold] : m_manifolds)
            manifold = PxLinearizeManifold(manifold, m_bodies[manifold.bodyA], m_bodies[manifold.bodyB]);

        PrepareJoints();
    }

    // ジョイントの硬さの引き継ぎと線形化(物の初期化の後。GPU は PrepareManifolds の後ろのスレッド)
    void PhysicsWorld::PrepareJoints() {
        for (PhysicsJoint& joint : m_joints) {
            if (IsJointLive(joint))
                joint = PxPrepareJoint(joint, m_bodies[joint.bodyA], m_bodies[joint.bodyB], m_parameters, m_rate);
        }
    }

    bool PhysicsWorld::IsJointLive(const PhysicsJoint& joint) const {
        return PxJointIsLive(joint.flags, m_bodies[joint.bodyA], m_bodies[joint.bodyB]);
    }

    // a と b が切れていないジョイントで直接つながっているか(D-739)
    bool PhysicsWorld::IsJoined(uint32_t a, uint32_t b) const {
        return std::ranges::any_of(m_bodyJoints[a], [&](const std::pair<uint32_t, bool>& entry) {
            const PhysicsJoint& joint = m_joints[entry.first];
            const uint32_t partner = entry.second ? joint.bodyB : joint.bodyA;
            return partner == b && (joint.flags & PX_JOINT_BROKEN) == 0;
        });
    }

    // 拘束でつながる物どうしが違う色になるように塗る(Jones-Plassmann: 剥がした回〔smallest-last〕と番号のハッシュを優先度に。
    // GPU でも同じ色になる。T-1524)
    void PhysicsWorld::ColorBodies() {
        const std::vector<std::vector<uint32_t>> neighbors = DynamicNeighbors();
        const std::vector<int32_t> peelRounds = PeelBodies(neighbors);
        m_colorCount = 0;
        uint32_t rounds = 0;
        for (;;) {
            const std::vector<uint32_t> chosen = ChooseLocalMaxima(neighbors, peelRounds);
            if (chosen.empty())
                break;

            for (uint32_t i : chosen)
                AssignSmallestColor(i, neighbors[i]);

            rounds += 1;
        }

        m_stats.colorCount = std::max(m_stats.colorCount, (uint32_t)m_colorCount);
        m_stats.colorRounds = std::max(m_stats.colorRounds, rounds);
    }

    // 動く物どうしの接触とジョイントでつながる隣(ジョイント 1 つ = 隣 1 つ。GPU の一覧の数え方と同じ)
    std::vector<std::vector<uint32_t>> PhysicsWorld::DynamicNeighbors() const {
        std::vector<std::vector<uint32_t>> neighbors(m_bodies.size());
        for (const auto& [key, manifold] : m_manifolds) {
            if (!PxIsDynamic(m_bodies[manifold.bodyA]) || !PxIsDynamic(m_bodies[manifold.bodyB]))
                continue;

            neighbors[manifold.bodyA].push_back(manifold.bodyB);
            neighbors[manifold.bodyB].push_back(manifold.bodyA);
        }

        for (const PhysicsJoint& joint : m_joints) {
            if (!IsJointLive(joint) || !PxIsDynamic(m_bodies[joint.bodyA]) || !PxIsDynamic(m_bodies[joint.bodyB]))
                continue;

            neighbors[joint.bodyA].push_back(joint.bodyB);
            neighbors[joint.bodyB].push_back(joint.bodyA);
        }

        return neighbors;
    }

    // 彩色の優先度を決める剥がし(smallest-last。GPU の PeelRound と同じ): 回ごとに、残っている動く物のうち
    // 残りの隣の数が一番少ない物をまとめて外し、外した回を印す。PX_COLOR_PEEL_ROUNDS 回で止め、残った物は PX_NO_COLOR
    std::vector<int32_t> PhysicsWorld::PeelBodies(const std::vector<std::vector<uint32_t>>& neighbors) const {
        const auto bodyCount = (uint32_t)m_bodies.size();
        std::vector<int32_t> peelRounds(bodyCount, PX_NO_COLOR);
        const auto isCandidate = [&](uint32_t i) {
            return PxIsDynamic(m_bodies[i]) && m_bodies[i].active != 0 && peelRounds[i] < 0;
        };
        const auto remainingDegree = [&](uint32_t i) {
            return (int32_t)std::ranges::count_if(neighbors[i], [&](uint32_t j) { return peelRounds[j] < 0; });
        };

        for (int32_t peelRound = 0; peelRound < PX_COLOR_PEEL_ROUNDS; ++peelRound) {
            std::vector<int32_t> degrees(bodyCount, 0);
            int32_t minDegree = std::numeric_limits<int32_t>::max();
            for (uint32_t i = 0; i < bodyCount; ++i) {
                if (!isCandidate(i))
                    continue;

                degrees[i] = remainingDegree(i);
                minDegree = std::min(minDegree, degrees[i]);
            }

            for (uint32_t i = 0; i < bodyCount; ++i) {
                if (isCandidate(i) && degrees[i] <= minDegree)
                    peelRounds[i] = peelRound;
            }
        }

        return peelRounds;
    }

    // まだ色の無い物のうち、色の無い隣のどれよりも優先度が高い物(同じ回で選ばれた物どうしは隣り合わない)
    std::vector<uint32_t> PhysicsWorld::ChooseLocalMaxima(const std::vector<std::vector<uint32_t>>& neighbors,
                                                          const std::vector<int32_t>& peelRounds) const {
        std::vector<uint32_t> chosen;
        for (uint32_t i = 0; i < m_bodies.size(); ++i) {
            const PhysicsBody& body = m_bodies[i];
            if (!PxIsDynamic(body) || body.active == 0 || body.color >= 0)
                continue;

            const auto isBelow = [&](uint32_t j) {
                return m_bodies[j].color >= 0 || PxColorPriorityBelow(j, peelRounds[j], i, peelRounds[i]);
            };
            if (std::ranges::all_of(neighbors[i], isBelow))
                chosen.push_back(i);
        }

        return chosen;
    }

    // 隣が使っていない一番小さい色
    void PhysicsWorld::AssignSmallestColor(uint32_t index, const std::vector<uint32_t>& neighbors) {
        int32_t color = 0;
        while (std::ranges::any_of(neighbors, [&](uint32_t j) { return m_bodies[j].color == color; }))
            ++color;

        m_bodies[index].color = color;
        m_colorCount = std::max(m_colorCount, color + 1);
    }

    // 反復の途中で、今の推定の姿勢で接触を探し直す(physics_step.hlsli の PxRecollideManifold)
    void PhysicsWorld::RecollideMidStep() {
        for (auto& [key, manifold] : m_manifolds) {
            const uint32_t before = manifold.count;
            manifold = PxRecollideManifold(manifold, m_bodies[manifold.bodyA], m_bodies[manifold.bodyB], m_parameters);
            m_stats.contactCount += manifold.count - before;
        }

        // ジョイントは今の推定の姿勢で線形化し直す(T-1556・ADR-0609)
        for (PhysicsJoint& joint : m_joints) {
            if (IsJointLive(joint))
                joint = PxRelinearizeJoint(joint, m_bodies[joint.bodyA], m_bodies[joint.bodyB]);
        }
    }

    // 同じ色の物は拘束を共有しないので、どの順に解いても結果は同じ(GPU では並列に解く)
    void PhysicsWorld::SolveColor(int32_t color, int64_t alphaQ16) {
        for (uint32_t i = 0; i < m_bodies.size(); ++i) {
            if (m_bodies[i].color == color)
                SolveBody(i, alphaQ16);
        }
    }

    void PhysicsWorld::SolveBody(uint32_t index, int64_t alphaQ16) {
        PhysicsBody& body = m_bodies[index];
        PxBodySystem system = PxBeginSystemOf(body);
        for (const auto& [manifold, isA] : m_bodyManifolds[index]) {
            const PhysicsBody& a = m_bodies[manifold->bodyA];
            const PhysicsBody& b = m_bodies[manifold->bodyB];
            for (uint32_t k = 0; k < manifold->count; ++k) {
                system = PxAddPointRows(system, manifold->points[k], manifold->frictionQ16,
                                        (int64_t)manifold->rollingQ16, isA, alphaQ16, m_parameters.gapSlop,
                                        a.deltaLinear, a.deltaAngular, b.deltaLinear, b.deltaAngular);
            }
        }

        for (const auto& [jointIndex, isA] : m_bodyJoints[index]) {
            const PhysicsJoint& joint = m_joints[jointIndex];
            if (!IsJointLive(joint))
                continue;

            const PhysicsBody& a = m_bodies[joint.bodyA];
            const PhysicsBody& b = m_bodies[joint.bodyB];
            system = PxAddJointRows(system, joint, isA, alphaQ16, a.deltaLinear, a.deltaAngular, b.deltaLinear,
                                    b.deltaAngular);
        }

        RecordSystemBits(system);
        const PxSolveResult solved = PxSolveSymmetric6(system.lhs, system.rhs, PX_SOLVE_GAIN_SHIFT);
        m_stats.solveBits = std::max(m_stats.solveBits, solved.maxBits);
        m_stats.solveFailures += solved.ok ? 0 : 1;

        body = PxApplySolution(body, solved.x);
        for (uint32_t i = 0; i < 3; ++i) {
            m_stats.deltaBits = std::max(m_stats.deltaBits, BitsOf(PxGet(body.deltaLinear, i)));
            m_stats.deltaBits = std::max(m_stats.deltaBits, BitsOf(PxGet(body.deltaAngular, i)));
        }
    }

    void PhysicsWorld::RecordSystemBits(const PxBodySystem& system) {
        for (int64_t value : system.lhs.m)
            m_stats.lhsBits = std::max(m_stats.lhsBits, BitsOf(value));

        for (int64_t value : system.rhs.v)
            m_stats.rhsBits = std::max(m_stats.rhsBits, BitsOf(value));
    }

    void PhysicsWorld::UpdateDuals(int64_t alphaQ16) {
        for (auto& [key, manifold] : m_manifolds) {
            const PhysicsBody& a = m_bodies[manifold.bodyA];
            const PhysicsBody& b = m_bodies[manifold.bodyB];
            for (uint32_t k = 0; k < manifold.count; ++k) {
                PhysicsContactPoint& contactPoint = manifold.points[k];
                contactPoint = PxUpdatePointDuals(contactPoint, manifold.frictionQ16, (int64_t)manifold.rollingQ16,
                                                  manifold.beta, manifold.maxPenalty, alphaQ16, m_parameters,
                                                  a.deltaLinear, a.deltaAngular, b.deltaLinear, b.deltaAngular);
                RecordPointBits(contactPoint);
            }
        }

        for (PhysicsJoint& joint : m_joints) {
            if (!IsJointLive(joint))
                continue;

            const PhysicsBody& a = m_bodies[joint.bodyA];
            const PhysicsBody& b = m_bodies[joint.bodyB];
            joint = PxUpdateJointDuals(joint, alphaQ16, a.deltaLinear, a.deltaAngular, b.deltaLinear, b.deltaAngular);
            for (const PxRow& row : joint.rows)
                RecordRowBits(row);
        }
    }

    void PhysicsWorld::RecordPointBits(const PhysicsContactPoint& contactPoint) {
        for (const PxRow& row : contactPoint.rows)
            RecordRowBits(row);
    }

    void PhysicsWorld::RecordRowBits(const PxRow& row) {
        m_stats.penaltyBits = std::max(m_stats.penaltyBits, BitsOf(row.penalty));
        m_stats.lambdaBits = std::max(m_stats.lambdaBits, BitsOf(row.lambda));
    }

    // 刻みの終わり: 最後の力で傷みを進め、強さを超えたら切る(T-1570。GPU の UpdateJointDamage と同じ。切れた組は次の刻みから当たりを取る)
    void PhysicsWorld::UpdateJointDamage() {
        for (PhysicsJoint& joint : m_joints) {
            if (IsJointLive(joint))
                joint = PxJointDamageStep(joint);
        }
    }

    void PhysicsWorld::UpdateVelocities() {
        for (PhysicsBody& body : m_bodies)
            body = PxUpdateVelocity(body, m_rate);
    }

    void PhysicsWorld::Finish() {
        for (PhysicsBody& body : m_bodies)
            body = PxFinishBody(body, m_parameters.gravity);
    }

    // --- 熱を世界へ返す(T-0542・common/physics_heat.hlsli)---

    // 接触点ごとの仕事の重みと位置を熱の入口に積む(重みが 0 の点は積まない。GPU は決まった枠に 0 のまま置く。和は同じ)
    void PhysicsWorld::CollectHeatEntries() {
        for (const auto& [key, manifold] : m_manifolds) {
            const PhysicsBody& a = m_bodies[manifold.bodyA];
            const PhysicsBody& b = m_bodies[manifold.bodyB];
            for (uint32_t k = 0; k < manifold.count; ++k) {
                const PxHeatEntry entry = PxMakeHeatEntry(manifold.points[k], a, b);
                if (entry.weight != 0)
                    m_heatEntries.push_back(entry);
            }
        }
    }

    // 刻みの終わり: 返す元(Σ 散逸 − 返した量)を入口の重みで mJ に分ける。残り(端数・借り)は帳簿に
    void PhysicsWorld::ReturnHeat() {
        const int64_t dissipated = SumPhysicsEnergy(m_bodies).dissipatedEnergy;
        const int64_t available = PxHeatAvailableMilliJoules(
            PxHeatSource(dissipated, m_heatLedger.returnedMilliJoules));

        uint64_t weightSum = 0;
        for (const PxHeatEntry& entry : m_heatEntries)
            weightSum += entry.weight;

        int64_t returned = 0;
        for (PxHeatEntry& entry : m_heatEntries) {
            entry.milliJoules = PxHeatShare(available, entry.weight, weightSum);
            returned += entry.milliJoules;
        }

        m_heatLedger.returnedMilliJoules += returned;
        m_heatLedger.remainder = PxHeatSource(dissipated, m_heatLedger.returnedMilliJoules);
        m_heatLedger.weightSum = weightSum;
        m_heatLedger.tickMilliJoules = returned;
    }

    // 光線が最初に入る物を番号の順に探し、動く物なら入った点に力積を加える(common/physics_push.hlsli。GPU の押すコマンドと同じ手順)
    uint32_t PhysicsWorld::Push(const PxVec3& origin, const PxVec3& direction, uint32_t impulseMillinewtonSeconds) {
        int64_t best = PX_RAY_MISS;
        uint32_t hit = UINT32_MAX;
        for (uint32_t index = 0; index < m_bodies.size(); ++index) {
            const int64_t distance = PxRayEntryDistance(m_bodies[index], origin, direction);
            if (PxRayHitCloser(distance, best)) {
                best = distance;
                hit = index;
            }
        }

        if (hit == UINT32_MAX || !PxIsDynamic(m_bodies[hit]))
            return UINT32_MAX;

        PhysicsBody& body = m_bodies[hit];
        const PxVec3 offset = PxSub(PxRayPoint(origin, direction, best), body.position);
        body = PxApplyImpulse(body, offset, PxPushImpulse(direction, impulseMillinewtonSeconds), m_rate);

        return hit;
    }

    uint64_t PhysicsWorld::StateHash() const {
        uint64_t hash = FxMix64(m_tick);
        for (const PhysicsBody& body : m_bodies)
            hash = PxHashBody(hash, body);

        return hash;
    }

}  // namespace bicameral::sim
