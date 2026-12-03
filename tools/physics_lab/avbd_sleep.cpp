// avbd_sleep.cpp — 物のスリープ(T-1461・design-objects §1.4)の試作。AvbdSolver(double)の上の手本で、GPU のパスの形に合わせて書く。
// ティックの頭(WakeAtHead): 状態だけからウェイクを決める(処理の順番に依らない)。
//   ① 支えが消えた(預けた接触の相手がこのティックに消えた)② 押す命令 ③ スリープしたジョイントの覚えた力で傷みが進む
//   ④ ウェイク中の塊が、接触を作る距離(接触を作る時と同じ選別)でスリープした塊に触れた。ウェイクは島ごと。
// ティックの終わり(UpdateSleep): ウェイク中の塊を接触とジョイントで島に分け(一番小さい番号を伝える)、島の全部の塊の
//   速さ + 角速度 × 外接球の半径 が sleepSpeed の下で sleepTicks 続き、傷みの進むジョイントが無ければ、島ごとスリープする。
// スリープした塊は解かない。接触は λ と硬さごと m_sleepingManifolds に預け、ウェイクで戻す(ウェイクした直後に弾けないように)。
// ジョイントの力はスリープした時の値が残る(覚えた力)。UpdateJointDamage はそれで傷みを見続ける。
#include <algorithm>
#include <numeric>

#include "avbd_solver.h"
#include "core/aliases.h"

namespace bicameral::lab {

    namespace {

        double BoundingRadius(const LabBody& body) {
            return Length(body.halfExtent);
        }

        double Speed(const LabBody& body) {
            return Length(body.velocity) + Length(body.angularVelocity) * BoundingRadius(body);
        }

        // ジョイントの傷みが進むか(力の比が傷み始めの比 θ を超える)
        bool Damaging(const Joint& joint, double loadRatio) {
            return !joint.broken && joint.strength > 0 && loadRatio > joint.damageThreshold;
        }

    }  // namespace

    bool AvbdSolver::JointAsleep(const Joint& joint) const {
        if (!m_parameters.sleep)
            return false;

        return !m_bodies[joint.bodyA].IsAwake() && !m_bodies[joint.bodyB].IsAwake();
    }

    // UpdateContacts の選別と同じ(外接球 + 余裕 + 相対の速さ × h で近い組を、箱の当たりで確かめる)
    bool AvbdSolver::WouldTouch(int a, int b) const {
        const LabBody& bodyA = m_bodies[a];
        const LabBody& bodyB = m_bodies[b];
        if (SkipsContact(a, b))
            return false;

        const double radiusA = BoundingRadius(bodyA);
        const double radiusB = BoundingRadius(bodyB);
        const double relativeSpeed = Length(bodyA.velocity - bodyB.velocity) + Length(bodyA.angularVelocity) * radiusA +
                                     Length(bodyB.angularVelocity) * radiusB;
        const double margin = m_parameters.collisionMargin + relativeSpeed * SubstepTime();
        if (Length(bodyA.position - bodyB.position) > radiusA + radiusB + margin)
            return false;

        ContactGeometry geometry;
        return CollidePair(bodyA, ShapeOf(bodyA), bodyB, ShapeOf(bodyB), margin, geometry);
    }

    void AvbdSolver::WakeIsland(int island) {
        for (LabBody& body : m_bodies) {
            if (!body.asleep || body.sleepIsland != island)
                continue;

            body.asleep = false;
            body.quietTicks = 0;
            body.sleepIsland = -1;
            ++m_stats.wokenBodies;
        }
    }

    void AvbdSolver::WakeAtHead() {
        const int count = (int)m_bodies.size();

        // --- ① 支えが消えた: 預けた接触の相手が消えた ---
        for (auto it = m_sleepingManifolds.begin(); it != m_sleepingManifolds.end();) {
            const auto [a, b] = it->first;
            if (m_bodies[a].active && m_bodies[b].active) {
                ++it;
                continue;
            }

            for (const int side : {a, b}) {
                if (m_bodies[side].asleep)
                    WakeIsland(m_bodies[side].sleepIsland);
            }

            it = m_sleepingManifolds.erase(it);
        }

        for (LabBody& body : m_bodies) {
            if (!body.active)
                body.asleep = false;  // 消えた塊はスリープの外(また現れたらウェイク中から)
        }

        // --- ② 押す命令(速さを足すのは Step。スリープのありなしで同じ)---
        for (const auto& [index, deltaVelocity] : m_pushes) {
            if (m_bodies[index].asleep)
                WakeIsland(m_bodies[index].sleepIsland);
        }

        // --- ③ スリープしたジョイント: 覚えた力 ÷ 今の強さ(燃える・溶けるで下がる)が傷み始めを超えた ---
        for (const Joint& joint : m_joints) {
            if (!JointAsleep(joint) || !Damaging(joint, LoadRatio(joint)))
                continue;

            for (const int side : {joint.bodyA, joint.bodyB}) {
                if (m_bodies[side].asleep)
                    WakeIsland(m_bodies[side].sleepIsland);
            }
        }

        // --- ④ 触れた(ウェイクした島がさらに触れる島もウェイクする。変わらなくなるまで)---
        bool changed = true;
        while (changed) {
            changed = false;
            for (int a = 0; a < count; ++a) {
                if (!m_bodies[a].IsAwake())
                    continue;

                for (int b = 0; b < count; ++b) {
                    if (!m_bodies[b].asleep || !WouldTouch(a, b))
                        continue;

                    WakeIsland(m_bodies[b].sleepIsland);
                    changed = true;
                }
            }
        }

        // --- 両側がウェイクした接触を戻す(UpdateContacts が前の λ と硬さを引き継ぐ)---
        for (auto it = m_sleepingManifolds.begin(); it != m_sleepingManifolds.end();) {
            const auto [a, b] = it->first;
            if (m_bodies[a].asleep || m_bodies[b].asleep) {
                ++it;
                continue;
            }

            m_manifolds.insert(*it);
            it = m_sleepingManifolds.erase(it);
        }
    }

    void AvbdSolver::UpdateSleep() {
        const int count = (int)m_bodies.size();

        // --- 島: ウェイク中の塊を接触とジョイントでつなぐ(親は小さい番号。つなぐ順に依らない)---
        std::vector<int> parent(count);
        std::iota(parent.begin(), parent.end(), 0);
        const auto find = [&](int index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }

            return index;
        };
        const auto unite = [&](int a, int b) {
            if (!m_bodies[a].IsAwake() || !m_bodies[b].IsAwake())
                return;

            const int rootA = find(a);
            const int rootB = find(b);
            parent[std::max(rootA, rootB)] = std::min(rootA, rootB);
        };
        for (const auto& [key, manifold] : m_manifolds) {
            if (manifold.count > 0)
                unite(manifold.bodyA, manifold.bodyB);
        }

        for (const Joint& joint : m_joints) {
            if (!joint.broken)
                unite(joint.bodyA, joint.bodyB);
        }

        // --- 島の静かさ: 一番短い静かな続き・傷みの進むジョイント ---
        std::vector<int> islandQuiet(count, std::numeric_limits<int>::max());
        std::vector<char> islandBlocked(count, 0);
        for (int i = 0; i < count; ++i) {
            LabBody& body = m_bodies[i];
            if (!body.IsAwake())
                continue;

            body.quietTicks = Speed(body) < m_parameters.sleepSpeed ? body.quietTicks + 1 : 0;
            const int root = find(i);
            islandQuiet[root] = std::min(islandQuiet[root], body.quietTicks);
        }

        for (const Joint& joint : m_joints) {
            if (!Damaging(joint, joint.loadRatio))
                continue;

            for (const int side : {joint.bodyA, joint.bodyB}) {
                if (m_bodies[side].IsAwake())
                    islandBlocked[find(side)] = 1;
            }
        }

        // --- スリープする ---
        for (int i = 0; i < count; ++i) {
            LabBody& body = m_bodies[i];
            if (!body.IsAwake())
                continue;

            const int root = find(i);
            if (islandBlocked[root] || islandQuiet[root] < m_parameters.sleepTicks)
                continue;

            body.asleep = true;
            body.sleepIsland = root;
            body.velocity = {};
            body.angularVelocity = {};
            body.previousVelocity = {};
            ++m_stats.fellAsleep;
        }

        // --- スリープした塊の接触を預ける(λ と硬さごと)---
        for (auto it = m_manifolds.begin(); it != m_manifolds.end();) {
            if (!m_bodies[it->second.bodyA].asleep && !m_bodies[it->second.bodyB].asleep) {
                ++it;
                continue;
            }

            m_sleepingManifolds.insert(*it);
            it = m_manifolds.erase(it);
        }

        m_stats.sleepingBodies = (int)rng::count_if(m_bodies, [](const LabBody& body) { return body.asleep; });
    }

}  // namespace bicameral::lab
