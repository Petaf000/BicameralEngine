// physics_world.cpp — 整数の AVBD の CPU の世界(physics_world.h)。物ごと・組ごとの手順は shaders/common/physics_step.hlsli(GPU と共通)、
// 式は physics_*.hlsli。手順と分岐は試作(tools/physics_lab/avbd_solver.cpp)に合わせてある(違いは整数の単位と丸めだけ)。
#include "sim/physics_world.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>

#include "core/aliases.h"

namespace bicameral::sim {

    namespace {

        using namespace bicameral::physics;
        using namespace bicameral::fx;

        uint32_t BitsOf(int64_t value) {
            return value == 0 ? 0 : FxMsbU64(FxAbsU64(value)) + 1;
        }

        // --- ジョイントの強さ(T-1621)---
        // 断面の単位から力の単位(2^-16)へ: 断面積 2^-40 m² → 2^24 で割る・断面係数 2^-48 m³ → 2^32 で割る。
        // ずれの既定 σ ÷ 2 は σ × A を 1 つ多く割る(σ を先に半分にすると奇数の σ で手の計算 σA/2 とずれる)
        constexpr uint32_t AREA_TO_FORCE_SHIFT = 40 - 16;
        constexpr uint32_t MODULUS_TO_TORQUE_SHIFT = 48 - 16;

        // pascals × section ÷ 2^shift(0 の方へ切る。shift は 1〜63)。int64 に収まらなければ空
        std::optional<int64_t> ScaleByStrength(int64_t pascals, int64_t section, uint32_t shift) {
            const FxU128 product = FxMulU64Full((uint64_t)pascals, (uint64_t)section);
            if ((product.hi >> shift) != 0)
                return std::nullopt;

            const uint64_t value = (product.lo >> shift) | (product.hi << (64 - shift));
            if (value > (uint64_t)std::numeric_limits<int64_t>::max())
                return std::nullopt;

            return std::max((int64_t)value, (int64_t)1);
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
        body.velocity = PxMakeVec3(source.velocity[0], source.velocity[1], source.velocity[2]);
        body.angularVelocity = PxMakeVec3(source.angularVelocity[0], source.angularVelocity[1],
                                          source.angularVelocity[2]);
        body.previousVelocity = body.velocity;  // 初めの刻みの加速度の見積もり(適応の引き継ぎ)を速さの跳びで狂わせない
        body.color = PX_NO_COLOR;
        body.rollingResistanceQ16 = source.rollingResistanceQ16;

        return body;
    }

    std::expected<PhysicsJointStrength, std::string> ResolveJointStrength(const PhysicsSceneJoint& source) {
        if (source.breakForce < 0 || source.breakShear < 0 || source.breakTorque < 0)
            return std::unexpected("ジョイントの強さ: 直接の値(breakForce・breakShear・breakTorque)が負");

        const PhysicsSceneJointMaterial& material = source.material;
        const bool usesMaterial = material.strengthPa != 0 || material.shearStrengthPa != 0 ||
                                  material.sectionArea != 0 || material.sectionModulus != 0;
        if (!usesMaterial)
            return PhysicsJointStrength{source.breakForce, source.breakShear, source.breakTorque};

        // --- 材料と断面で書いた形の書き間違い ---
        if (material.strengthPa < 0 || material.shearStrengthPa < 0 || material.sectionArea < 0 ||
            material.sectionModulus < 0)
            return std::unexpected("ジョイントの強さ: 材料の強さか断面(material)が負");

        if (source.breakForce != 0 || source.breakShear != 0 || source.breakTorque != 0)
            return std::unexpected(
                "ジョイントの強さ: 直接の値(break*)と材料の強さ(material)の両方が書いてある。どちらか一方にする");

        if (material.strengthPa == 0)
            return std::unexpected("ジョイントの強さ: 断面はあるが材料の強さ(material.strengthPa)が無い");

        if (material.sectionArea == 0 || material.sectionModulus == 0)
            return std::unexpected(
                "ジョイントの強さ: 材料の強さはあるが断面(material.sectionArea・material.sectionModulus)が欠けている");

        // --- 引き = σA・ずれ = τA(既定 σA/2)・曲げ = σS ---
        const std::optional<int64_t> force = ScaleByStrength(material.strengthPa, material.sectionArea,
                                                             AREA_TO_FORCE_SHIFT);
        const std::optional<int64_t> shear = material.shearStrengthPa != 0
                                                 ? ScaleByStrength(material.shearStrengthPa, material.sectionArea,
                                                                   AREA_TO_FORCE_SHIFT)
                                                 : ScaleByStrength(material.strengthPa, material.sectionArea,
                                                                   AREA_TO_FORCE_SHIFT + 1);
        const std::optional<int64_t> torque = ScaleByStrength(material.strengthPa, material.sectionModulus,
                                                              MODULUS_TO_TORQUE_SHIFT);
        if (!force || !shear || !torque)
            return std::unexpected("ジョイントの強さ: 材料の強さ × 断面が大きすぎて収まらない(2^47 N まで)");

        return PhysicsJointStrength{*force, *shear, *torque};
    }

    PhysicsJoint MakePhysicsJoint(const PhysicsSceneJoint& source, std::span<const PhysicsBody> bodies) {
        const std::expected<PhysicsJointStrength, std::string> strength = ResolveJointStrength(source);
        if (!strength)
            throw std::invalid_argument(strength.error());

        PhysicsJoint joint{};
        joint.bodyA = source.bodyA;
        joint.bodyB = source.bodyB;
        joint.localA = PxMakeVec3(source.localA[0], source.localA[1], source.localA[2]);
        joint.localB = PxMakeVec3(source.localB[0], source.localB[1], source.localB[2]);
        joint.restRelative = PxJointRestRelative(bodies[source.bodyA].rotation, bodies[source.bodyB].rotation);
        for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r)
            joint.stiffness[r] = source.stiffness[r];

        joint.breakForce = strength->force;
        joint.breakShear = strength->shear;
        joint.breakTorque = strength->torque;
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

    std::vector<uint32_t> AttachConvexHulls(const PhysicsScene& scene, std::span<PhysicsBody> bodies,
                                            PhysicsConvexPool& pool) {
        std::vector<uint32_t> bodyHull;
        if (!rng::any_of(scene.bodies, [](const PhysicsSceneBody& body) { return body.convex >= 0; }))
            return bodyHull;

        for (size_t i = 0; i < bodies.size(); ++i) {
            const int32_t convex = scene.bodies[i].convex;
            if (convex < 0) {
                bodyHull.push_back(pool.AddBoxHull(bodies[i].halfExtent));
                continue;
            }

            const uint32_t hull = pool.AddLatticeHull(scene.convexShapes.at((size_t)convex));
            bodyHull.push_back(hull);
            bodies[i].convexHull = hull + 1;
            bodies[i].boundingRadius = pool.Hull(hull).boundingRadius;
        }

        return bodyHull;
    }

    PhysicsWorld::PhysicsWorld(const PhysicsScene& scene, const PxParameters& parameters)
        : m_scene(scene), m_parameters(parameters), m_rate(PxStepRate(parameters)) {
        for (const PhysicsSceneBody& source : scene.bodies)
            m_bodies.push_back(MakePhysicsBody(source, m_rate));

        // 丸めた凸の当たり(T-1586): 凸の物の当たりの外接球は凸包から。箱だけの場面は池を作らない(前の版とビット一致)
        m_bodyHull = AttachConvexHulls(scene, m_bodies, m_convexPool);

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
        BuildObjects();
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
            SolveObjects(alphaQ16, iteration == 0);  // (B2): 左辺は小刻みの初めの反復で 1 回だけ分解する
            for (int32_t color = 0; color < m_colorCount; ++color)
                SolveColor(color, alphaQ16);

            if (iteration < iterations)
                UpdateDuals(alphaQ16);

            if (iteration + 1 == iterations) {
                CollectHeatEntries();  // λ が決まり、速度がまだ小刻みの初めの値の所(T-0542)
                UpdateVelocities();
            }
        }

        ApplyDeferredPenalty();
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

                const PxContactGeometry geometry = UsesConvex(a, b)
                                                       ? PxCollideConvex(m_convexPool.View(), m_bodyHull[a],
                                                                         PxShapeOf(bodyA), m_bodyHull[b],
                                                                         PxShapeOf(bodyB), margin)
                                                       : PxCollideBoxes(PxShapeOf(bodyA), PxShapeOf(bodyB), margin);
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
            const PhysicsBody& bodyA = m_bodies[manifold.bodyA];
            const PhysicsBody& bodyB = m_bodies[manifold.bodyB];
            if (!UsesConvex(manifold.bodyA, manifold.bodyB))
                manifold = PxRecollideManifold(manifold, bodyA, bodyB, m_parameters);
            else if (PxShouldRecollide(bodyA, bodyB, m_parameters)) {
                const PxBox shapeA = PxEstimatedShape(bodyA);
                const PxBox shapeB = PxEstimatedShape(bodyB);
                const PxContactGeometry geometry = PxCollideConvex(m_convexPool.View(), m_bodyHull[manifold.bodyA],
                                                                   shapeA, m_bodyHull[manifold.bodyB], shapeB,
                                                                   m_parameters.collisionMargin);
                manifold = PxMergeRecollided(manifold, bodyA, bodyB, shapeA, shapeB, geometry);
            }

            m_stats.contactCount += manifold.count - before;
        }

        // ジョイントは今の推定の姿勢で線形化し直す(T-1556・ADR-0609)
        for (PhysicsJoint& joint : m_joints) {
            if (IsJointLive(joint))
                joint = PxRelinearizeJoint(joint, m_bodies[joint.bodyA], m_bodies[joint.bodyB]);
        }
    }

    // 組のどちらかが丸めた凸なら凸の式で当てる(箱どうしは前の箱の式のまま = 箱だけの場面のハッシュを変えない)
    bool PhysicsWorld::UsesConvex(uint32_t a, uint32_t b) const {
        return m_bodies[a].convexHull != 0 || m_bodies[b].convexHull != 0;
    }

    // 同じ色の物は拘束を共有しないので、どの順に解いても結果は同じ(GPU では並列に解く)
    void PhysicsWorld::SolveColor(int32_t color, int64_t alphaQ16) {
        for (uint32_t i = 0; i < m_bodies.size(); ++i) {
            if (m_bodies[i].color == color && !InObject(i))
                SolveBody(i, alphaQ16);
        }
    }

    void PhysicsWorld::SolveBody(uint32_t index, int64_t alphaQ16) {
        const PxBodySystem system = BuildBodySystem(index, alphaQ16);
        RecordSystemBits(system);
        const PxSolveResult solved = PxSolveSymmetric6(system.lhs, system.rhs, PX_SOLVE_GAIN_SHIFT);
        m_stats.solveBits = std::max(m_stats.solveBits, solved.maxBits);
        m_stats.solveFailures += solved.ok ? 0 : 1;

        PhysicsBody& body = m_bodies[index];
        body = PxApplySolution(body, solved.x);
        RecordDeltaBits(body);
    }

    // 物ごとの 6×6(慣性・接触・ジョイント。相手は今の推定のまま)
    PxBodySystem PhysicsWorld::BuildBodySystem(uint32_t index, int64_t alphaQ16) const {
        PxBodySystem system = PxBeginSystemOf(m_bodies[index]);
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

        return system;
    }

    void PhysicsWorld::RecordDeltaBits(const PhysicsBody& body) {
        for (uint32_t i = 0; i < 3; ++i) {
            m_stats.deltaBits = std::max(m_stats.deltaBits, BitsOf(PxGet(body.deltaLinear, i)));
            m_stats.deltaBits = std::max(m_stats.deltaBits, BitsOf(PxGet(body.deltaAngular, i)));
        }
    }

    // --- 物の連立(T-1555 本 4・ADR-0591 の (B2)・ADR-0605 決定 4。試作 tools/physics_lab/avbd_objects.cpp の BuildObjects・SolveObject)---

    bool PhysicsWorld::IsMoving(uint32_t index) const {
        return PxIsDynamic(m_bodies[index]) && m_bodies[index].active != 0;
    }

    bool PhysicsWorld::InObject(uint32_t index) const {
        return index < m_bodyObject.size() && m_bodyObject[index] >= 0;
    }

    // 物を作り直す(物の連立の印・ジョイントの切れ・動く塊が変わった時だけ)。物 = 切れていないジョイントでつながった動く塊のまとまり(2 塊以上)
    void PhysicsWorld::BuildObjects() {
        const auto count = (uint32_t)m_bodies.size();
        std::vector<uint8_t> key;
        key.reserve(m_joints.size() + count + 1);
        key.push_back(m_scene.objectDirectSolve ? 1 : 0);
        for (const PhysicsJoint& joint : m_joints)
            key.push_back((joint.flags & PX_JOINT_BROKEN) != 0 ? 1 : 0);

        for (uint32_t i = 0; i < count; ++i)
            key.push_back(IsMoving(i) ? 1 : 0);

        if (key == m_objectsKey)
            return;

        m_objectsKey = std::move(key);
        m_objectHeaders.clear();
        m_objectPlans.clear();
        m_objectBodies.clear();
        m_objectJoints.clear();
        m_objectOuterJoints.clear();
        m_objectSchedule.clear();
        m_objectWords.clear();
        m_bodyObject.assign(count, -1);
        m_bodyLocal.assign(count, -1);
        if (!m_scene.objectDirectSolve)
            return;

        // つなぎ目でつながった動く塊をまとめる(小さい番号を根に)
        std::vector<uint32_t> parent(count);
        for (uint32_t i = 0; i < count; ++i)
            parent[i] = i;

        const auto find = [&](uint32_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }

            return index;
        };
        for (const PhysicsJoint& joint : m_joints) {
            if ((joint.flags & PX_JOINT_BROKEN) != 0 || !IsMoving(joint.bodyA) || !IsMoving(joint.bodyB))
                continue;

            const uint32_t rootA = find(joint.bodyA);
            const uint32_t rootB = find(joint.bodyB);
            parent[std::max(rootA, rootB)] = std::min(rootA, rootB);
        }

        std::vector<std::vector<uint32_t>> members(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (IsMoving(i))
                members[find(i)].push_back(i);
        }

        for (const std::vector<uint32_t>& group : members) {
            if (group.size() >= 2)
                AddObject(group);
        }

        m_objectWords.assign(m_objectWords.size(), 0);
    }

    // 物を 1 つ表に足す: 見出し・塊・中と外のジョイント・段取り・作業の語の場所
    void PhysicsWorld::AddObject(const std::vector<uint32_t>& members) {
        const auto objectIndex = (int32_t)m_objectHeaders.size();
        PhysicsObjectHeader header{};
        header.firstBody = (uint32_t)m_objectBodies.size();
        header.bodyCount = (uint32_t)members.size();
        for (uint32_t k = 0; k < members.size(); ++k) {
            m_bodyObject[members[k]] = objectIndex;
            m_bodyLocal[members[k]] = (int32_t)k;
            m_objectBodies.push_back(members[k]);
        }

        // 中のジョイント(両端がこの物)と外のジョイント(片側だけ)。番号の順
        header.firstJoint = (uint32_t)m_objectJoints.size();
        header.firstOuterJoint = (uint32_t)m_objectOuterJoints.size();
        std::vector<std::pair<int32_t, int32_t>> edges;
        for (uint32_t index = 0; index < m_joints.size(); ++index) {
            const PhysicsJoint& joint = m_joints[index];
            if ((joint.flags & PX_JOINT_BROKEN) != 0)
                continue;

            const bool inA = m_bodyObject[joint.bodyA] == objectIndex;
            const bool inB = m_bodyObject[joint.bodyB] == objectIndex;
            if (inA && inB) {
                m_objectJoints.push_back(index);
                edges.emplace_back(m_bodyLocal[joint.bodyA], m_bodyLocal[joint.bodyB]);
            } else if (inA || inB) {
                m_objectOuterJoints.push_back(index);
            }
        }

        header.jointCount = (uint32_t)m_objectJoints.size() - header.firstJoint;
        header.outerJointCount = (uint32_t)m_objectOuterJoints.size() - header.firstOuterJoint;

        PhysicsObjectPlan plan = BuildPhysicsObjectPlan((int32_t)members.size(), edges);
        const std::vector<uint32_t> schedule = plan.Schedule();
        header.scheduleStart = (uint32_t)m_objectSchedule.size();
        header.wordStart = (uint32_t)m_objectWords.size();
        header.levelCount = (uint32_t)plan.levelCount;
        header.blockCount = (uint32_t)plan.blockCount;
        header.fillBlocks = (uint32_t)plan.fillBlocks;
        m_objectSchedule.insert(m_objectSchedule.end(), schedule.begin(), schedule.end());
        m_objectWords.resize(m_objectWords.size() + plan.Words());
        m_objectHeaders.push_back(header);
        m_objectPlans.push_back(std::move(plan));
    }

    void PhysicsWorld::SolveObjects(int64_t alphaQ16, bool refactor) {
        for (uint32_t i = 0; i < m_objectHeaders.size(); ++i)
            SolveObject(i, alphaQ16, refactor);
    }

    // 物の中のジョイントの間のブロック Σ k J_後 J_先ᵀ(後 = 物の中の番号の大きい方。物ごとの 6×6 と同じ 2^-8)
    PhysicsObjectMatrix::OffDiagonal PhysicsWorld::JointBlock(const PhysicsJoint& joint, int32_t localA,
                                                              int32_t localB) const {
        const bool aLater = localA > localB;
        PhysicsObjectMatrix::OffDiagonal entry{.row = aLater ? localA : localB, .column = aLater ? localB : localA};
        for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
            if (!PxJointRowUsed(joint.stiffness[r]))
                continue;

            const PxRow& row = joint.rows[r];
            const PxVec3 negated = PxNegate(row.direction);
            const int64_t jacobianA[6] = {negated.x,      negated.y,      negated.z,
                                          row.angularA.x, row.angularA.y, row.angularA.z};
            const int64_t jacobianB[6] = {row.direction.x, row.direction.y, row.direction.z,
                                          row.angularB.x,  row.angularB.y,  row.angularB.z};
            const int64_t* later = aLater ? jacobianA : jacobianB;
            const int64_t* earlier = aLater ? jacobianB : jacobianA;
            for (uint32_t i = 0; i < 6; ++i) {
                const int64_t scaled = FxMulShiftS64(row.penalty, later[i], PX_UNIT_SHIFT);
                for (uint32_t j = 0; j < 6; ++j)
                    entry.block.m[i * 6 + j] += FxMulShiftS64(scaled, earlier[j], PX_UNIT_SHIFT);
            }
        }

        return entry;
    }

    // 物の連立を組み立てて解き、全部の塊を一度に直す。refactor なら左辺も組み立てて分解する((B2) は小刻みの初めの反復だけ)
    void PhysicsWorld::SolveObject(uint32_t objectIndex, int64_t alphaQ16, bool refactor) {
        PhysicsObjectHeader& header = m_objectHeaders[objectIndex];
        const PhysicsObjectPlan& plan = m_objectPlans[objectIndex];
        const std::span<int64_t> words(m_objectWords.data() + header.wordStart, plan.Words());
        const auto n = header.bodyCount;
        refactor = refactor || (header.flags & PHYSICS_OBJECT_FACTORED) == 0;

        // 塊ごとの 6×6(接触とジョイントの全部の行。勾配は相手の今の推定で)が、対角のブロックと右辺になる
        PhysicsObjectMatrix matrix;
        std::vector<PxVec6> rhs(n);
        for (uint32_t k = 0; k < n; ++k) {
            const PxBodySystem system = BuildBodySystem(m_objectBodies[header.firstBody + k], alphaQ16);
            RecordSystemBits(system);
            rhs[k] = system.rhs;
            if (refactor)
                matrix.diagonal.push_back(system.lhs);
        }

        if (refactor) {
            // 物の中のジョイントの間のブロック(同じ 2 塊の間に複数あれば足し合わせる)
            std::map<std::pair<int32_t, int32_t>, PxMat6> blocks;
            for (uint32_t j = 0; j < header.jointCount; ++j) {
                const PhysicsJoint& joint = m_joints[m_objectJoints[header.firstJoint + j]];
                const PhysicsObjectMatrix::OffDiagonal entry = JointBlock(joint, m_bodyLocal[joint.bodyA],
                                                                          m_bodyLocal[joint.bodyB]);
                PxMat6& block = blocks[{entry.row, entry.column}];
                for (uint32_t e = 0; e < 36; ++e)
                    block.m[e] += entry.block.m[e];
            }

            for (const auto& [rowColumn, block] : blocks)
                matrix.offDiagonal.push_back({.row = rowColumn.first, .column = rowColumn.second, .block = block});

            LoadPhysicsObjectMatrix(plan, matrix, words);
            FactorPhysicsObject(plan, words);
            header.flags |= PHYSICS_OBJECT_FACTORED;
            ++m_stats.objectFactors;
        }

        header.rhsExponent = LoadPhysicsObjectRhs(plan, rhs, words);
        SolvePhysicsObject(plan, words);
        const std::vector<PxVec6> solution = ReadPhysicsObjectSolution(plan, header.rhsExponent, words);
        for (uint32_t k = 0; k < n; ++k) {
            PhysicsBody& body = m_bodies[m_objectBodies[header.firstBody + k]];
            body = PxApplySolution(body, solution[k]);
            RecordDeltaBits(body);
        }

        ++m_stats.objectSolves;
        m_stats.objectCount = (uint32_t)m_objectHeaders.size();
        m_stats.largestObject = std::max(m_stats.largestObject, n);
        m_stats.objectLevels = std::max(m_stats.objectLevels, header.levelCount);
    }

    // (B2) の硬さの止め方(試作の objectFreezePenalty + objectDeferPenalty): 物の左辺に入る行(物の塊の接触・物の塊のジョイント)の
    // 硬さは反復の間に変えず(λ は今の硬さで進める)、増え(β|C|)を小刻みの終わりにまとめて入れる。固めた左辺がいつも今の硬さと合う
    void PhysicsWorld::FreezeObjectPenalties() {
        m_frozenContactPenalty.clear();
        m_frozenJointPenalty.clear();
        if (m_objectHeaders.empty())
            return;

        for (const auto& [key, manifold] : m_manifolds) {
            if (!InObject(manifold.bodyA) && !InObject(manifold.bodyB))
                continue;

            auto& saved = m_frozenContactPenalty[key];
            for (uint32_t k = 0; k < PX_MANIFOLD_POINTS; ++k) {
                for (uint32_t r = 0; r < PX_POINT_ROWS; ++r)
                    saved[k * PX_POINT_ROWS + r] = manifold.points[k].rows[r].penalty;
            }
        }

        m_frozenJointPenalty.resize(m_joints.size());
        for (uint32_t index = 0; index < m_joints.size(); ++index) {
            for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r)
                m_frozenJointPenalty[index][r] = m_joints[index].rows[r].penalty;
        }
    }

    void PhysicsWorld::DeferObjectPenalties() {
        if (m_objectHeaders.empty())
            return;

        for (const auto& [key, saved] : m_frozenContactPenalty) {
            PhysicsManifold& manifold = m_manifolds.at(key);
            auto& deferred = m_deferredContactPenalty[key];
            for (uint32_t k = 0; k < PX_MANIFOLD_POINTS; ++k) {
                for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
                    PxRow& row = manifold.points[k].rows[r];
                    deferred[k * PX_POINT_ROWS + r] += row.penalty - saved[k * PX_POINT_ROWS + r];
                    row.penalty = saved[k * PX_POINT_ROWS + r];
                }
            }
        }

        m_deferredJointPenalty.resize(m_joints.size());
        for (uint32_t index = 0; index < m_joints.size(); ++index) {
            PhysicsJoint& joint = m_joints[index];
            if (!InObject(joint.bodyA) && !InObject(joint.bodyB))
                continue;

            for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
                m_deferredJointPenalty[index][r] += joint.rows[r].penalty - m_frozenJointPenalty[index][r];
                joint.rows[r].penalty = m_frozenJointPenalty[index][r];
            }
        }
    }

    // 小刻みの終わり: 止めていた硬さの増えを入れる(上限まで)。次の小刻みの分解は増えた硬さで
    void PhysicsWorld::ApplyDeferredPenalty() {
        for (auto& [key, deferred] : m_deferredContactPenalty) {
            const auto found = m_manifolds.find(key);
            if (found == m_manifolds.end())
                continue;

            PhysicsManifold& manifold = found->second;
            for (uint32_t k = 0; k < PX_MANIFOLD_POINTS; ++k) {
                for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
                    PxRow& row = manifold.points[k].rows[r];
                    row.penalty = std::min(row.penalty + deferred[k * PX_POINT_ROWS + r], manifold.maxPenalty);
                }
            }
        }

        for (uint32_t index = 0; index < m_deferredJointPenalty.size(); ++index) {
            PhysicsJoint& joint = m_joints[index];
            for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
                const int64_t deferred = m_deferredJointPenalty[index][r];
                if (deferred != 0)
                    joint.rows[r].penalty = std::min(joint.rows[r].penalty + deferred, joint.maxPenalty);
            }
        }

        m_deferredContactPenalty.clear();
        m_deferredJointPenalty.clear();
        for (PhysicsObjectHeader& header : m_objectHeaders)
            header.flags &= ~PHYSICS_OBJECT_FACTORED;
    }

    void PhysicsWorld::RecordSystemBits(const PxBodySystem& system) {
        for (int64_t value : system.lhs.m)
            m_stats.lhsBits = std::max(m_stats.lhsBits, BitsOf(value));

        for (int64_t value : system.rhs.v)
            m_stats.rhsBits = std::max(m_stats.rhsBits, BitsOf(value));
    }

    void PhysicsWorld::UpdateDuals(int64_t alphaQ16) {
        FreezeObjectPenalties();  // (B2): 物の左辺に入る行の今の硬さを預ける(物が無ければ何もしない)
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

        DeferObjectPenalties();  // 増えを小刻みの終わりへ回し、硬さを預けた値に戻す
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
