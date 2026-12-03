// avbd_objects.cpp — 物ごとの直接の解き(T-1412・O-2b の捨てる試作。ADR-0549 の (a))。
// 物 = 切れていないつなぎ目でつながった動く塊のまとまり。反復ごとに、物の全部の塊の 6 自由度をまとめた連立
//   (M/h² + 接触の k J Jᵀ + Σ つなぎ目の k J Jᵀ)Δx = 慣性の誤差 + 接触の J f + Σ つなぎ目の J f
// を 6×6 のブロックの疎な Cholesky で解き、全部の塊を一度に直す(1 回の Gauss-Newton の歩み)。
// objectFactorOnce なら、左辺は小刻みの初めの反復で 1 回だけ組み立てて分解し、後の反復は右辺だけ作り直して
// 前後の代入をする(左辺を固めた Newton。たわみが小さい間は左辺がほとんど変わらない)。
// 消す順は最小の次数の順(列・木なら埋まりが出ず、塊の数に比例する手間)。輪があれば埋まりのブロックを足す。
// 接触は今の AVBD と同じく、相手の今の推定を固定して対角のブロックに入れる(物の中だけ直接)。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <set>

#include "avbd_solver.h"

namespace bicameral::lab {

    namespace {

        // 対称正定値の 6×6 を下三角 L(L Lᵀ = a)に分解する。上三角は 0 にする
        Mat6 Cholesky6(const Mat6& a) {
            Mat6 l{};
            for (int j = 0; j < 6; ++j) {
                double diagonal = a[j][j];
                for (int k = 0; k < j; ++k)
                    diagonal -= l[j][k] * l[j][k];

                l[j][j] = std::sqrt(std::max(diagonal, 1e-300));
                for (int i = j + 1; i < 6; ++i) {
                    double value = a[i][j];
                    for (int k = 0; k < j; ++k)
                        value -= l[i][k] * l[j][k];

                    l[i][j] = value / l[j][j];
                }
            }

            return l;
        }

        // L x = b(前から)
        Vec6 SolveLower(const Mat6& l, Vec6 b) {
            for (int i = 0; i < 6; ++i) {
                for (int k = 0; k < i; ++k)
                    b[i] -= l[i][k] * b[k];

                b[i] /= l[i][i];
            }

            return b;
        }

        // Lᵀ x = b(後ろから)
        Vec6 SolveUpper(const Mat6& l, Vec6 b) {
            for (int i = 5; i >= 0; --i) {
                for (int k = i + 1; k < 6; ++k)
                    b[i] -= l[k][i] * b[k];

                b[i] /= l[i][i];
            }

            return b;
        }

        // 列 k の下のブロックの一覧から、行 row のブロックを探す(無ければ作る)
        Mat6& FindBlock(std::vector<std::pair<int, Mat6>>& column, int row, int& created) {
            for (auto& [index, block] : column) {
                if (index == row)
                    return block;
            }

            ++created;
            column.emplace_back(row, Mat6{});
            return column.back().second;
        }

        ObjectCapture* g_capture = nullptr;

    }  // namespace

    ObjectFactorCounter& GetObjectFactorCounter() {
        static ObjectFactorCounter counter;
        return counter;
    }

    namespace {

        // 左辺の変わり: 成分の差 ÷ √(対角 i × 対角 j) の最大(T-1437)。前に無かったブロックがあれば大きな値
        double MatrixChange(const ObjectSystem& object, const std::vector<Mat6>& diagonal,
                            const std::vector<std::vector<std::pair<int, Mat6>>>& lower) {
            const int n = (int)diagonal.size();
            const auto scale = [&](int a, int i, int b, int j) {
                return std::sqrt(std::max(diagonal[a][i][i] * diagonal[b][j][j], 1e-300));
            };
            double change = 0;
            for (int k = 0; k < n; ++k) {
                for (int i = 0; i < 6; ++i) {
                    for (int j = 0; j < 6; ++j)
                        change = std::max(
                            change, std::abs(diagonal[k][i][j] - object.matrixDiagonal[k][i][j]) / scale(k, i, k, j));
                }

                for (const auto& [row, block] : lower[k]) {
                    const auto old = std::ranges::find_if(object.matrixLower[k],
                                                          [&](const auto& entry) { return entry.first == row; });
                    if (old == object.matrixLower[k].end())
                        return 1e300;

                    for (int i = 0; i < 6; ++i) {
                        for (int j = 0; j < 6; ++j)
                            change = std::max(change, std::abs(block[i][j] - old->second[i][j]) / scale(row, i, k, j));
                    }
                }
            }

            return change;
        }

    }  // namespace

    void SetObjectCapture(ObjectCapture* capture) {
        g_capture = capture;
    }

    // 物の左辺に入る行の硬さを決まった順に集める: 塊の順に接触(組・点・行)、物の中と外のジョイントの硬い行(T-1505)
    void AvbdSolver::CollectObjectPenalties(const ObjectSystem& object, std::vector<double>& penalties) const {
        penalties.clear();
        for (const int body : object.bodies) {
            for (const auto& [manifold, isA] : m_bodyManifolds[body]) {
                for (int k = 0; k < manifold->count; ++k) {
                    for (int row = 0; row < 3; ++row)
                        penalties.push_back(manifold->points[k].penalty[row]);
                }
            }
        }

        for (const std::vector<int>* list : {&object.joints, &object.outerJoints}) {
            for (const int index : *list) {
                const Joint& joint = m_joints[index];
                for (int row = 0; row < 6; ++row) {
                    if (Joint::IsHard(joint.stiffness[row]))
                        penalties.push_back(joint.penalty[row]);
                }
            }
        }
    }

    // 分解した時より、どれかの行の硬さが objectRefactorPenaltyRatio 倍を超えたか、行が増えた(探し直しで足した点)か
    bool AvbdSolver::ObjectStiffnessGrew(const ObjectSystem& object) const {
        const double ratio = m_parameters.objectRefactorPenaltyRatio;
        if (ratio <= 0)
            return false;

        std::vector<double> current;
        CollectObjectPenalties(object, current);
        if (current.size() != object.factoredPenalty.size())
            return true;

        for (size_t i = 0; i < current.size(); ++i) {
            if (current[i] > ratio * object.factoredPenalty[i])
                return true;
        }

        return false;
    }

    // 物を作り直す(つなぎ目の切れ・塊の動きが変わった時だけ)。消す順は最小の次数の順
    void AvbdSolver::BuildObjects() {
        const int count = (int)m_bodies.size();
        const auto moving = [&](int index) {
            return m_bodies[index].IsAwake();  // スリープした塊は物に入れない(T-1461)
        };
        std::vector<char> key;
        key.reserve(m_joints.size() + count + 1);
        key.push_back(m_parameters.objectDirectSolve ? 1 : 0);
        for (const Joint& joint : m_joints)
            key.push_back(joint.broken ? 1 : 0);

        for (int i = 0; i < count; ++i)
            key.push_back(moving(i) ? 1 : 0);

        if (key == m_objectsKey && (int)m_bodyObject.size() == count)
            return;

        m_objectsKey = key;
        m_objects.clear();
        m_bodyObject.assign(count, -1);
        m_bodyPosition.assign(count, -1);
        if (!m_parameters.objectDirectSolve)
            return;

        // つなぎ目でつながった動く塊をまとめる
        std::vector<int> parent(count);
        std::iota(parent.begin(), parent.end(), 0);
        const auto find = [&](int index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }

            return index;
        };
        for (const Joint& joint : m_joints) {
            if (joint.broken || joint.objectBoundary || !moving(joint.bodyA) || !moving(joint.bodyB))
                continue;

            const int rootA = find(joint.bodyA);
            const int rootB = find(joint.bodyB);
            parent[std::max(rootA, rootB)] = std::min(rootA, rootB);
        }

        std::vector<std::vector<int>> members(count);
        for (int i = 0; i < count; ++i) {
            if (moving(i))
                members[find(i)].push_back(i);
        }

        for (const std::vector<int>& group : members) {
            if (group.size() < 2)
                continue;

            double mass = 0;
            for (const int body : group) {
                m_bodyObject[body] = (int)m_objects.size();
                mass += m_bodies[body].mass;
            }

            m_objects.push_back({.mass = mass, .bodies = group});
        }

        for (int index = 0; index < (int)m_joints.size(); ++index) {
            const Joint& joint = m_joints[index];
            if (joint.broken)
                continue;

            const int objectA = m_bodyObject[joint.bodyA];
            const int objectB = m_bodyObject[joint.bodyB];
            if (objectA >= 0 && objectA == objectB) {
                m_objects[objectA].joints.push_back(index);
                continue;
            }

            // 外のつなぎ目: 動かない物とのつなぎ目と、物の境(T-1444 ①。相手の今の推定で解く)。両側の物に入る
            if (objectA >= 0)
                m_objects[objectA].outerJoints.push_back(index);

            if (objectB >= 0)
                m_objects[objectB].outerJoints.push_back(index);
        }

        // 消す順: 今の次数が一番小さい塊から(同じなら番号の小さい方)。消した塊の隣どうしをつなぐ(埋まり)
        for (ObjectSystem& object : m_objects) {
            const int n = (int)object.bodies.size();
            std::vector<int> local(count, -1);
            for (int k = 0; k < n; ++k)
                local[object.bodies[k]] = k;

            std::vector<std::set<int>> neighbors(n);
            for (const int index : object.joints) {
                const int a = local[m_joints[index].bodyA];
                const int b = local[m_joints[index].bodyB];
                if (a == b)
                    continue;

                neighbors[a].insert(b);
                neighbors[b].insert(a);
            }

            std::vector<char> eliminated(n, 0);
            std::vector<int> order;
            order.reserve(n);
            for (int step = 0; step < n; ++step) {
                int best = -1;
                for (int k = 0; k < n; ++k) {
                    if (!eliminated[k] && (best < 0 || neighbors[k].size() < neighbors[best].size()))
                        best = k;
                }

                eliminated[best] = 1;
                order.push_back(object.bodies[best]);
                const std::vector<int> around(neighbors[best].begin(), neighbors[best].end());
                for (const int u : around) {
                    neighbors[u].erase(best);
                    for (const int v : around) {
                        if (u != v)
                            neighbors[u].insert(v);
                    }
                }
            }

            object.bodies = order;
            for (int k = 0; k < n; ++k)
                m_bodyPosition[order[k]] = k;
        }
    }

    // 物の連立を組み立てて解き、全部の塊を一度に直す
    void AvbdSolver::SolveObject(ObjectSystem& object, double alpha, bool refactor) {
        const auto started = std::chrono::steady_clock::now();
        const int n = (int)object.bodies.size();
        refactor = refactor || (int)object.factorDiagonal.size() != n;
        std::vector<Mat6>& diagonal = object.factorDiagonal;
        std::vector<std::vector<std::pair<int, Mat6>>>& lower = object.factorLower;  // 列 k の下(位置 > k)のブロック
        // T-1437: 変わりが小さければ前の分解を使うので、組み立てる前に今の分解を取っておく
        const double threshold = m_parameters.objectRefactorThreshold;
        const bool checkChange = refactor && threshold > 0 && (int)object.matrixDiagonal.size() == n;
        std::vector<Mat6> keptDiagonal;
        std::vector<std::vector<std::pair<int, Mat6>>> keptLower;
        if (checkChange) {
            keptDiagonal = diagonal;
            keptLower = lower;
        }

        std::vector<Vec6> gradient(n);
        if (refactor) {
            diagonal.assign(n, Mat6{});
            lower.resize(n);
            for (auto& column : lower)
                column.clear();
        }

        for (int k = 0; k < n; ++k) {
            Mat6 unused{};
            AddBodyTerms(object.bodies[k], alpha, refactor ? diagonal[k] : unused, gradient[k]);
        }

        const auto addDiagonal = [&](int position, const JointRowTerm& term, const Vec6& jacobian, double geometric) {
            for (int i = 0; i < 6; ++i)
                gradient[position][i] += jacobian[i] * term.force;

            if (!refactor)
                return;

            for (int i = 0; i < 6; ++i) {
                for (int j = 0; j < 6; ++j)
                    diagonal[position][i][j] += term.hessianScale * jacobian[i] * jacobian[j];
            }

            for (int i = 3; i < 6; ++i)
                diagonal[position][i][i] += geometric;
        };

        // 動かない物とのつなぎ目: 物の側の対角だけ
        for (const int index : object.outerJoints) {
            const Joint& joint = m_joints[index];
            const JointRows rows = EvaluateJoint(joint, false);
            const bool isA = m_bodyObject[joint.bodyA] == m_bodyObject[object.bodies[0]];
            const int position = m_bodyPosition[isA ? joint.bodyA : joint.bodyB];
            for (int row = 0; row < 6; ++row) {
                if (joint.stiffness[row] == 0)
                    continue;

                const JointRowTerm term = EvaluateJointRow(joint, rows, row, alpha);
                addDiagonal(position, term, isA ? term.jacobianA : term.jacobianB,
                            isA ? term.geometricA : term.geometricB);
            }
        }

        // 物の中のつなぎ目: 両方の対角と、間のブロック k J_後 J_先ᵀ(位置の後ろの方が行)
        int created = 0;
        for (const int index : object.joints) {
            const Joint& joint = m_joints[index];
            const JointRows rows = EvaluateJoint(joint, false);
            const int positionA = m_bodyPosition[joint.bodyA];
            const int positionB = m_bodyPosition[joint.bodyB];
            const bool aFirst = positionA < positionB;
            Mat6 unused{};
            Mat6& block = refactor ? FindBlock(lower[aFirst ? positionA : positionB], aFirst ? positionB : positionA,
                                               created)
                                   : unused;
            for (int row = 0; row < 6; ++row) {
                if (joint.stiffness[row] == 0)
                    continue;

                const JointRowTerm term = EvaluateJointRow(joint, rows, row, alpha);
                addDiagonal(positionA, term, term.jacobianA, term.geometricA);
                addDiagonal(positionB, term, term.jacobianB, term.geometricB);
                if (!refactor)
                    continue;

                const Vec6& later = aFirst ? term.jacobianB : term.jacobianA;
                const Vec6& earlier = aFirst ? term.jacobianA : term.jacobianB;
                for (int i = 0; i < 6; ++i) {
                    for (int j = 0; j < 6; ++j)
                        block[i][j] += term.hessianScale * later[i] * earlier[j];
                }
            }
        }

        // 左辺の変わりが閾値より小さければ、前の分解に戻して代入だけ(T-1437)
        if (refactor && threshold > 0) {
            if (checkChange && MatrixChange(object, diagonal, lower) < threshold) {
                diagonal = std::move(keptDiagonal);
                lower = std::move(keptLower);
                refactor = false;
            } else {
                object.matrixDiagonal = diagonal;
                object.matrixLower = lower;
            }
        }

        ++GetObjectFactorCounter().solves;
        if (refactor)
            ++GetObjectFactorCounter().factors;

        if (refactor && m_parameters.objectRefactorPenaltyRatio > 0)
            CollectObjectPenalties(object, object.factoredPenalty);

        // 写し取り(T-1425)と整数の解き(T-1425)
        const bool capturing = g_capture != nullptr && g_capture->wanted && !g_capture->captured && refactor;
        const bool integer = m_parameters.objectIntegerSolve;
        if (refactor && (capturing || integer)) {
            ObjectMatrix matrix{.n = n, .diagonal = diagonal, .offDiagonal = {}};
            std::vector<std::pair<int, int>> edges;
            for (int k = 0; k < n; ++k) {
                for (const auto& [row, block] : lower[k]) {
                    matrix.offDiagonal.push_back({.row = row, .column = k, .block = block});
                    edges.emplace_back(row, k);
                }
            }

            if (capturing) {
                g_capture->matrix = matrix;
                g_capture->rhs = gradient;
            }

            if (integer) {
                object.fixedPlan = std::make_shared<ObjectPlan>(
                    BuildObjectPlan(n, edges, m_parameters.objectIntegerOrder));
                object.fixed = std::make_shared<FixedObject>();
                LoadFixedMatrix(*object.fixedPlan, matrix, *object.fixed);
                FactorFixed(*object.fixedPlan, object.fixed->words.data());
            }
        }

        if (integer) {
            LoadFixedRhs(*object.fixedPlan, gradient, *object.fixed);
            SolveFixed(*object.fixedPlan, object.fixed->words.data());
            gradient = ReadFixedSolution(*object.fixedPlan, *object.fixed);
        }

        // 分解: 列 k ごとに L_kk、L_jk = A_jk L_kk⁻ᵀ、残りから L_ik L_jkᵀ を引く(無いブロックは埋まりとして作る)
        int fill = 0;
        for (int k = 0; refactor && !integer && k < n; ++k) {
            diagonal[k] = Cholesky6(diagonal[k]);
            for (auto& [row, block] : lower[k]) {
                for (int r = 0; r < 6; ++r)
                    block[r] = SolveLower(diagonal[k], block[r]);
            }

            for (size_t a = 0; a < lower[k].size(); ++a) {
                const auto& [rowI, blockI] = lower[k][a];
                for (size_t b = 0; b < lower[k].size(); ++b) {
                    const auto& [rowJ, blockJ] = lower[k][b];
                    if (rowI < rowJ)
                        continue;

                    Mat6& target = rowI == rowJ ? diagonal[rowI] : FindBlock(lower[rowJ], rowI, fill);
                    for (int i = 0; i < 6; ++i) {
                        for (int j = 0; j < 6; ++j) {
                            double sum = 0;
                            for (int m = 0; m < 6; ++m)
                                sum += blockI[i][m] * blockJ[j][m];

                            target[i][j] -= sum;
                        }
                    }
                }
            }
        }

        // 前から L y = g、後ろから Lᵀ x = y
        for (int k = 0; !integer && k < n; ++k) {
            gradient[k] = SolveLower(diagonal[k], gradient[k]);
            for (const auto& [row, block] : lower[k]) {
                for (int i = 0; i < 6; ++i) {
                    for (int j = 0; j < 6; ++j)
                        gradient[row][i] -= block[i][j] * gradient[k][j];
                }
            }
        }

        for (int k = n - 1; !integer && k >= 0; --k) {
            for (const auto& [row, block] : lower[k]) {
                for (int i = 0; i < 6; ++i) {
                    for (int j = 0; j < 6; ++j)
                        gradient[k][j] -= block[i][j] * gradient[row][i];
                }
            }

            gradient[k] = SolveUpper(diagonal[k], gradient[k]);
        }

        if (capturing) {
            g_capture->solution = gradient;
            g_capture->captured = true;
        }

        for (int k = 0; k < n; ++k) {
            LabBody& body = m_bodies[object.bodies[k]];
            body.deltaLinear -= Vec3{gradient[k][0], gradient[k][1], gradient[k][2]};
            body.deltaAngular -= Vec3{gradient[k][3], gradient[k][4], gradient[k][5]};
        }

        m_stats.objectCount = (int)m_objects.size();
        m_stats.largestObject = std::max(m_stats.largestObject, n);
        m_stats.fillBlocks = std::max(m_stats.fillBlocks, fill);
        const std::chrono::duration<double, std::micro> elapsed = std::chrono::steady_clock::now() - started;
        m_stats.objectSolveMicroseconds += elapsed.count();
    }

}  // namespace bicameral::lab
