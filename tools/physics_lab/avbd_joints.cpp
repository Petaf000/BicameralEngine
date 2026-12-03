// avbd_joints.cpp — AvbdSolver のつなぎ目(T-1411・O-2 の捨てる試作。design-objects §3.1)。
// つなぎ目 1 つ = 6 行(留める点のずれ 3 本 + 回りの差 3 本。A の局所の軸に沿う)。値と向きは今の推定の姿勢で毎回求め(AVBD のつなぎ目と同じ)、
// 物ごとの 6×6 の解に k J Jᵀ と J f を足す。硬さが有限の行は弾性(f = k(1 − d)² C、λ なし)、無限の行は拡張ラグランジュ。
// 刻みの終わりに力の比(力 ÷ 今の強さ)から傷み d を進め、d = 1 か力の比 ≥ 1 で切る。切れたら 2 つの物は接触を取る。
#include <algorithm>
#include <cmath>

#include "avbd_solver.h"

namespace bicameral::lab {

    namespace {

        Quat Conjugate(Quat q) {
            return {-q.x, -q.y, -q.z, q.w};
        }

        // 四元数の回転ベクトル(軸 × 角度。短い方の回り)
        Vec3 RotationVector(Quat q) {
            if (q.w < 0)
                q = {-q.x, -q.y, -q.z, -q.w};

            const Vec3 axis{q.x, q.y, q.z};
            const double sine = Length(axis);
            if (sine < 1e-15)
                return axis * 2.0;

            const double angle = 2 * std::atan2(sine, q.w);
            return axis * (angle / sine);
        }

    }  // namespace

    int AvbdSolver::AddJoint(Joint joint) {
        const LabBody& a = m_bodies[joint.bodyA];
        const LabBody& b = m_bodies[joint.bodyB];
        joint.restRelative = Conjugate(a.rotation) * b.rotation;
        m_joints.push_back(joint);

        // 最初の刻みの接触の前に、つながった組を知らせる(以後は WarmStartJoints が作り直す)
        const int index = (int)m_joints.size() - 1;
        m_bodyJoints.resize(m_bodies.size());
        m_bodyJoints[joint.bodyA].push_back(index);
        m_bodyJoints[joint.bodyB].push_back(index);
        return index;
    }

    bool AvbdSolver::IsJoined(int a, int b) const {
        if ((size_t)a >= m_bodyJoints.size())
            return false;

        return std::ranges::any_of(m_bodyJoints[a], [&](int index) {
            const Joint& joint = m_joints[index];
            return joint.bodyA == b || joint.bodyB == b;
        });
    }

    // 物ごとの一覧を作り直し、硬い行の硬さを引き継ぐ。有限の行は硬さそのもの(増やさない)
    void AvbdSolver::WarmStartJoints() {
        const SolverParameters& p = m_parameters;
        const double h = SubstepTime();
        m_bodyJoints.assign(m_bodies.size(), {});
        for (int index = 0; index < (int)m_joints.size(); ++index) {
            Joint& joint = m_joints[index];
            if (joint.broken)
                continue;

            m_bodyJoints[joint.bodyA].push_back(index);
            m_bodyJoints[joint.bodyB].push_back(index);
            if (JointAsleep(joint))
                continue;  // スリープしたジョイントの λ と硬さはスリープした時のまま預ける(T-1461)

            const LabBody& a = m_bodies[joint.bodyA];
            const LabBody& b = m_bodies[joint.bodyB];
            // 物ごとに直接解く時(T-1412)は、塊の質量の代わりに物の質量で硬い行の硬さを決める
            const auto massOf = [&](int index, const LabBody& body) {
                if (!body.IsDynamic())
                    return 0.0;

                const int object = (size_t)index < m_bodyObject.size() ? m_bodyObject[index] : -1;
                return object >= 0 ? m_objects[object].mass : body.mass;
            };
            const double massA = massOf(joint.bodyA, a);
            const double massB = massOf(joint.bodyB, b);
            const double pairMass = std::max(massA, massB);
            const double lighter = !a.IsDynamic() ? massB : (!b.IsDynamic() ? massA : std::min(massA, massB));
            joint.minPenalty = std::max(p.penaltyMin, p.startPenaltyScale * pairMass / (h * h));
            joint.maxPenalty = std::max(joint.minPenalty,
                                        std::min(p.penaltyMax, p.penaltyRatioMax * lighter / (h * h)));
            joint.beta = p.betaPerKilogram * pairMass;

            for (int row = 0; row < 6; ++row) {
                if (!Joint::IsHard(joint.stiffness[row])) {
                    joint.penalty[row] = joint.EffectiveStiffness(row) * p.jointSoftPenaltyFraction;
                    if (!SoftRowsKeepForce())
                        joint.lambda[row] = 0;

                    continue;
                }

                if (joint.penalty[row] == 0)
                    joint.penalty[row] = joint.minPenalty;

                if (!p.postStabilize)
                    joint.lambda[row] *= p.alpha * p.gamma;

                joint.penalty[row] = std::clamp(joint.penalty[row] * p.gamma, joint.minPenalty, joint.maxPenalty);
            }
        }
    }

    // 6 行の値と向き。atStart なら刻みの初めの姿勢、でなければ今の推定(初め + Δ)の姿勢で
    JointRows AvbdSolver::EvaluateJoint(const Joint& joint, bool atStart) const {
        const LabBody& a = m_bodies[joint.bodyA];
        const LabBody& b = m_bodies[joint.bodyB];
        const Vec3 positionA = atStart ? a.startPosition : a.startPosition + a.deltaLinear;
        const Vec3 positionB = atStart ? b.startPosition : b.startPosition + b.deltaLinear;
        const Quat rotationA = atStart ? a.startRotation : Integrate(a.startRotation, a.deltaAngular);
        const Quat rotationB = atStart ? b.startRotation : Integrate(b.startRotation, b.deltaAngular);
        const Mat3 frameA = RotationMatrix(rotationA);
        const Vec3 armA = frameA * joint.localA;
        const Vec3 armB = RotationMatrix(rotationB) * joint.localB;
        const Vec3 gap = (positionB + armB) - (positionA + armA);
        const Vec3 twist = RotationVector(rotationB * Conjugate(rotationA * joint.restRelative));

        JointRows rows{.armA = Length(armA), .armB = Length(armB)};
        for (int row = 0; row < 6; ++row) {
            const Vec3 axis = frameA.Column(row % 3);
            rows.direction[row] = axis;
            if (row < 3) {
                rows.value[row] = Dot(axis, gap);
                rows.angularA[row] = -Cross(armA, axis);
                rows.angularB[row] = Cross(armB, axis);
            } else {
                rows.value[row] = Dot(axis, twist);
                rows.angularA[row] = -axis;
                rows.angularB[row] = axis;
            }
        }

        return rows;
    }

    // 刻みの初めの値(硬い行の誤差の元)
    void AvbdSolver::LinearizeJoints() {
        for (Joint& joint : m_joints) {
            if (!joint.broken && !JointAsleep(joint))
                joint.c0 = EvaluateJoint(joint, true).value;
        }
    }

    // 行の値。硬い行は接触と同じく初めの誤差を α で弱める(C − α C0)。有限の行は弾性なので今の値そのまま
    double AvbdSolver::RowValue(const Joint& joint, const JointRows& rows, int row, double alpha) {
        const bool hard = Joint::IsHard(joint.stiffness[row]);
        return rows.value[row] - (hard ? alpha * joint.c0[row] : 0);
    }

    // 1 行の項。力 f・硬さ k(k J Jᵀ の)・両方の物の J・2 階の項の対角
    JointRowTerm AvbdSolver::EvaluateJointRow(const Joint& joint, const JointRows& rows, int row, double alpha) const {
        const bool hard = Joint::IsHard(joint.stiffness[row]);
        const double c = RowValue(joint, rows, row, alpha);
        const double damping = hard ? 0 : m_parameters.jointDampingSeconds / SubstepTime();
        const double stiffness = hard ? 0 : joint.EffectiveStiffness(row);
        const double dampingForce = stiffness * damping * (c - joint.c0[row]);
        double force = joint.penalty[row] * c + joint.lambda[row];
        if (!hard)
            force = (SoftRowsKeepForce() ? joint.penalty[row] * (c - joint.lambda[row] / stiffness) + joint.lambda[row]
                                         : joint.penalty[row] * c) +
                    dampingForce;

        const Vec3 axis = rows.direction[row];
        const Vec3 linearA = row < 3 ? -axis : Vec3{};
        const Vec3 linearB = row < 3 ? axis : Vec3{};
        const Vec3 angularA = rows.angularA[row];
        const Vec3 angularB = rows.angularB[row];
        JointRowTerm term{.force = force, .hessianScale = joint.penalty[row] + stiffness * damping};
        term.jacobianA = {linearA.x, linearA.y, linearA.z, angularA.x, angularA.y, angularA.z};
        term.jacobianB = {linearB.x, linearB.y, linearB.z, angularB.x, angularB.y, angularB.z};

        // 2 階の項(力 × ∂²C/∂θ²)は正定値でないので、大きさで対角に近づけて足す(AVBD の論文の剛体の安定化の形)。
        // ずれの行は腕の長さ、回りの行は 1/2 を 2 階の項の大きさの目安にする
        if (m_parameters.jointGeometricStiffness) {
            term.geometricA = std::abs(force) * (row < 3 ? rows.armA : 0.5);
            term.geometricB = std::abs(force) * (row < 3 ? rows.armB : 0.5);
        }

        return term;
    }

    void AvbdSolver::AddJointTerms(int index, double alpha, Mat6& lhs, Vec6& rhs) const {
        if ((size_t)index >= m_bodyJoints.size())
            return;

        for (const int jointIndex : m_bodyJoints[index]) {
            const Joint& joint = m_joints[jointIndex];
            const JointRows rows = EvaluateJoint(joint, false);
            const bool isA = joint.bodyA == index;
            for (int row = 0; row < 6; ++row) {
                if (joint.stiffness[row] == 0)
                    continue;

                const JointRowTerm term = EvaluateJointRow(joint, rows, row, alpha);
                const Vec6& jacobian = isA ? term.jacobianA : term.jacobianB;
                for (int i = 0; i < 6; ++i) {
                    rhs[i] += jacobian[i] * term.force;
                    for (int j = 0; j < 6; ++j)
                        lhs[i][j] += term.hessianScale * jacobian[i] * jacobian[j];
                }

                for (int i = 3; i < 6; ++i)
                    lhs[i][i] += isA ? term.geometricA : term.geometricB;
            }
        }
    }

    // 硬い行は λ と硬さを進める。有限の行は SoftRowsKeepForce の時だけ λ を進める
    void AvbdSolver::UpdateJointDuals(double alpha) {
        for (Joint& joint : m_joints) {
            if (joint.broken || JointAsleep(joint))
                continue;

            const JointRows rows = EvaluateJoint(joint, false);
            const bool frozen = m_parameters.objectFreezePenalty && (InObject(joint.bodyA) || InObject(joint.bodyB));
            for (int row = 0; row < 6; ++row) {
                if (joint.stiffness[row] == 0)
                    continue;

                const double c = RowValue(joint, rows, row, alpha);
                if (!Joint::IsHard(joint.stiffness[row])) {
                    if (SoftRowsKeepForce())
                        joint.lambda[row] += joint.penalty[row] *
                                             (c - joint.lambda[row] / joint.EffectiveStiffness(row));

                    continue;
                }

                joint.lambda[row] = joint.penalty[row] * c + joint.lambda[row];
                if (frozen) {
                    if (m_parameters.objectDeferPenalty)
                        joint.deferredPenalty[row] += joint.beta * std::abs(c);

                    continue;
                }

                joint.penalty[row] = std::min(joint.penalty[row] + joint.beta * std::abs(c), joint.maxPenalty);
            }
        }
    }

    // 最後の反復の後の力(仕上げ α = 0 の値)
    void AvbdSolver::MeasureJointForces() {
        for (Joint& joint : m_joints) {
            if (joint.broken || JointAsleep(joint))
                continue;  // スリープしたジョイントはスリープした時の力を覚えたまま(T-1461)

            const JointRows rows = EvaluateJoint(joint, false);
            for (int row = 0; row < 6; ++row) {
                if (joint.stiffness[row] == 0) {
                    joint.force[row] = 0;
                    continue;
                }

                const bool hard = Joint::IsHard(joint.stiffness[row]);
                const double c = RowValue(joint, rows, row, 0);
                joint.force[row] = hard || SoftRowsKeepForce() ? joint.lambda[row] : joint.penalty[row] * c;
            }
        }
    }

    // 力の比 = max(引き・押し ÷ σA、ずれ ÷ (σ/2)A、曲げ ÷ σS)÷ ((1 − d) × 外の割合)。
    // dd/dt = 速さ × max(0, 力の比 − θ)。d ≥ 1 か力の比 ≥ 1 で切れる
    double AvbdSolver::LoadRatio(const Joint& joint) {
        const double sigma = joint.strength * joint.strengthScale * (1 - joint.damage);
        if (sigma <= 0)
            return HARD_STIFFNESS;

        const double axial = std::abs(joint.force[0]) / (sigma * joint.area);
        const double shear = std::hypot(joint.force[1], joint.force[2]) / (0.5 * sigma * joint.area);
        const double bending = std::hypot(joint.force[4], joint.force[5]) / (sigma * joint.sectionModulus);
        return std::max({axial, shear, bending});
    }

    // スリープしたジョイントも、覚えた力で傷みを見続ける(T-1461。傷みが進むならティックの頭でウェイクする)
    void AvbdSolver::UpdateJointDamage() {
        const double dt = m_parameters.timeStep;
        for (Joint& joint : m_joints) {
            if (joint.broken || joint.strength <= 0)
                continue;

            joint.loadRatio = LoadRatio(joint);

            joint.damage += joint.damageRate * std::max(0.0, joint.loadRatio - joint.damageThreshold) * dt;
            joint.damage = std::min(joint.damage, 1.0);
            if (joint.damage >= 1 || joint.loadRatio >= 1) {
                joint.broken = true;
                joint.lambda = {};
                joint.force = {};
            }
        }
    }

}  // namespace bicameral::lab
