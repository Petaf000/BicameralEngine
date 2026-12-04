// physics_object.cpp — 物の連立の CPU の手本の部品(physics_object.h)。段取りは試作 tools/physics_lab/object_fixed.cpp の BuildObjectPlan
// (ObjectOrder::Levels)と同じ。尺度は double の代わりに整数の msb で決める(式の結果は試作と同じ形。値の丸めだけ違う)。
#include "sim/physics_object.h"

#include <algorithm>
#include <map>
#include <set>

#include "common/physics_object_ldlt.hlsli"

namespace bicameral::sim {

    namespace {

        using namespace ::bicameral::object_ldlt;
        using ::bicameral::fx::FxU128;
        using physics::PxMat6;
        using physics::PxVec6;

        constexpr int32_t DIAGONAL_TARGET_BITS = 41;  // 対角の msb を 40 か 41 に(= [2^40, 2^42))
        constexpr int32_t RHS_TARGET_BITS = 40;       // 右辺の一番大きい値の msb を 40 に
        constexpr int32_t SOLUTION_TO_DELTA_SHIFT = (int32_t)OBJ_SOLUTION_SHIFT -
                                                    24;  // 解の語(Q32)→ Δ の解(H X = g × 2^24。PX_SOLVE_GAIN_SHIFT)

        // value × 2^shift(負の shift は 0.5 を上へ丸めて右へ。結果が int64 に入る所だけで使う)
        int64_t ShiftSigned(int64_t value, int32_t shift) {
            if (value == 0)
                return 0;

            if (shift >= 0)
                return value * ((int64_t)1 << shift);

            const int32_t right = -shift;
            if (right >= 63)
                return 0;

            return (value + ((int64_t)1 << (right - 1))) >> right;
        }

        int32_t MsbOf(int64_t value) {
            return (int32_t)fx::FxMsbU64(fx::FxAbsU64(value));
        }

        int32_t FloorHalf(int32_t value) {
            return value >= 0 ? value / 2 : -((-value + 1) / 2);
        }

        ObjBlock LoadBlock(std::span<const int64_t> words, size_t offset, int32_t block) {
            ObjBlock result{};
            for (int32_t z = 0; z < 36; ++z)
                result[z] = words[offset + (size_t)block * 36 + z];

            return result;
        }

        ObjDiagonalFactor LoadFactor(const PhysicsObjectPlan& plan, std::span<const int64_t> words, int32_t column) {
            ObjDiagonalFactor factor{};
            factor.lower = LoadBlock(words, plan.OffsetL(), column);
            for (int32_t t = 0; t < 6; ++t) {
                factor.pivots[t] = words[plan.OffsetD() + (size_t)column * 12 + t];
                factor.reciprocals[t] = words[plan.OffsetD() + (size_t)column * 12 + 6 + t];
            }

            return factor;
        }

        // 段の目標のブロックの 1 語: A − Σ L(i,m) W(j,m)ᵀ(試作の GPU の PullEntry と同じ)
        int64_t PullEntry(const PhysicsObjectPlan& plan, std::span<const int64_t> words, int32_t block, int32_t entry) {
            const int32_t r = entry / 6;
            const int32_t c = entry % 6;
            FxU128 sum = ObjWideZero();
            for (int32_t p = plan.contributionStart[block]; p < plan.contributionStart[block + 1]; ++p) {
                const auto [left, right] = plan.contributions[p];
                for (int32_t t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)left * 36 + r * 6 + t],
                                        words[plan.OffsetW() + (size_t)right * 36 + c * 6 + t]);
            }

            return ObjSubtractSum(words[(size_t)block * 36 + entry], sum);
        }

        int32_t SmallestDegree(const std::vector<std::set<int32_t>>& graph, const std::vector<char>& eliminated) {
            int32_t best = -1;
            for (int32_t k = 0; k < (int32_t)graph.size(); ++k) {
                if (!eliminated[k] && (best < 0 || graph[k].size() < graph[best].size()))
                    best = k;
            }

            return best;
        }

        // 消す順: 次数 2 以下で互いに隣でない塊をまとめて(番号の順に貪欲に)消す回を重ねる。無ければ次数が一番小さい 1 つ
        std::vector<int32_t> EliminationOrder(int32_t n, const std::vector<std::pair<int32_t, int32_t>>& edges) {
            std::vector<std::set<int32_t>> graph(n);
            for (const auto& [a, b] : edges) {
                if (a == b)
                    continue;

                graph[a].insert(b);
                graph[b].insert(a);
            }

            std::vector<int32_t> order;
            std::vector<char> eliminated(n, 0);
            const auto eliminate = [&](int32_t k) {
                eliminated[k] = 1;
                order.push_back(k);
                const std::vector<int32_t> around(graph[k].begin(), graph[k].end());
                for (const int32_t u : around) {
                    graph[u].erase(k);
                    for (const int32_t v : around) {
                        if (u != v)
                            graph[u].insert(v);
                    }
                }
            };

            while ((int32_t)order.size() < n) {
                std::vector<int32_t> chosen;
                std::vector<char> blocked(n, 0);
                for (int32_t k = 0; k < n; ++k) {
                    if (eliminated[k] || blocked[k] || graph[k].size() > 2)
                        continue;

                    chosen.push_back(k);
                    for (const int32_t u : graph[k])
                        blocked[u] = 1;
                }

                if (chosen.empty())
                    chosen.push_back(SmallestDegree(graph, eliminated));

                for (const int32_t k : chosen)
                    eliminate(k);
            }

            return order;
        }

        // 記号の分解: 消す順に、残りの隣どうしをつなぐ。列 k の下の行(位置)
        std::vector<std::vector<int32_t>> SymbolicLowerRows(const PhysicsObjectPlan& plan,
                                                            const std::vector<std::pair<int32_t, int32_t>>& edges) {
            const int32_t n = plan.n;
            std::vector<std::set<int32_t>> adjacency(n);
            for (const auto& [a, b] : edges) {
                if (a == b)
                    continue;

                adjacency[plan.positionOf[a]].insert(plan.positionOf[b]);
                adjacency[plan.positionOf[b]].insert(plan.positionOf[a]);
            }

            std::vector<std::vector<int32_t>> lowerRows(n);
            for (int32_t k = 0; k < n; ++k) {
                for (const int32_t u : adjacency[k]) {
                    if (u > k)
                        lowerRows[k].push_back(u);
                }

                for (const int32_t u : lowerRows[k]) {
                    for (const int32_t v : lowerRows[k]) {
                        if (u != v)
                            adjacency[u].insert(v);
                    }
                }
            }

            return lowerRows;
        }

        // ブロックの番号・行の一覧・寄与・段
        void NumberBlocks(PhysicsObjectPlan& plan, const std::vector<std::vector<int32_t>>& lowerRows,
                          const std::vector<std::pair<int32_t, int32_t>>& edges) {
            const int32_t n = plan.n;
            std::map<std::pair<int32_t, int32_t>, int32_t> blockOf;
            for (int32_t k = 0; k < n; ++k) {
                plan.blockRow.push_back(k);
                plan.blockColumn.push_back(k);
                blockOf[{k, k}] = k;
            }

            std::set<std::pair<int32_t, int32_t>> original;
            for (const auto& [a, b] : edges) {
                const int32_t i = plan.positionOf[a];
                const int32_t j = plan.positionOf[b];
                original.insert({std::max(i, j), std::min(i, j)});
            }

            plan.lowerStart.push_back(0);
            for (int32_t k = 0; k < n; ++k) {
                for (const int32_t i : lowerRows[k]) {
                    const auto id = (int32_t)plan.blockRow.size();
                    plan.blockRow.push_back(i);
                    plan.blockColumn.push_back(k);
                    blockOf[{i, k}] = id;
                    plan.lowerList.push_back(id);
                    if (!original.contains({i, k}))
                        ++plan.fillBlocks;
                }

                plan.lowerStart.push_back((int32_t)plan.lowerList.size());
            }

            plan.blockCount = (int32_t)plan.blockRow.size();

            // 行 k の左のブロック
            std::vector<std::vector<int32_t>> rows(n);
            for (int32_t b = n; b < plan.blockCount; ++b)
                rows[plan.blockRow[b]].push_back(b);

            plan.rowStart.push_back(0);
            for (int32_t k = 0; k < n; ++k) {
                plan.rowList.insert(plan.rowList.end(), rows[k].begin(), rows[k].end());
                plan.rowStart.push_back((int32_t)plan.rowList.size());
            }

            // 寄与: 列 m の下の行の組 (i, j)(i ≥ j)へ (ブロック (i, m), ブロック (j, m))
            std::vector<std::vector<std::pair<int32_t, int32_t>>> contributions(plan.blockCount);
            for (int32_t m = 0; m < n; ++m) {
                for (int32_t a = plan.lowerStart[m]; a < plan.lowerStart[m + 1]; ++a) {
                    for (int32_t b = plan.lowerStart[m]; b < plan.lowerStart[m + 1]; ++b) {
                        const int32_t left = plan.lowerList[a];
                        const int32_t right = plan.lowerList[b];
                        const int32_t i = plan.blockRow[left];
                        const int32_t j = plan.blockRow[right];
                        if (i < j)
                            continue;

                        contributions[blockOf.at({i, j})].push_back({left, right});
                    }
                }
            }

            plan.contributionStart.push_back(0);
            for (int32_t b = 0; b < plan.blockCount; ++b) {
                plan.contributions.insert(plan.contributions.end(), contributions[b].begin(), contributions[b].end());
                plan.contributionStart.push_back((int32_t)plan.contributions.size());
            }
        }

        // 段(消去の木の高さ。同じ段の列は互いに依らない)
        void AssignLevels(PhysicsObjectPlan& plan, const std::vector<std::vector<int32_t>>& lowerRows) {
            const int32_t n = plan.n;
            std::vector<int32_t> level(n, 0);
            for (int32_t k = 0; k < n; ++k) {
                if (!lowerRows[k].empty()) {
                    const int32_t parent = *std::ranges::min_element(lowerRows[k]);
                    level[parent] = std::max(level[parent], level[k] + 1);
                }
            }

            plan.levelCount = n == 0 ? 0 : *std::ranges::max_element(level) + 1;
            plan.levelColumnStart.push_back(0);
            plan.levelBlockStart.push_back(0);
            for (int32_t l = 0; l < plan.levelCount; ++l) {
                for (int32_t k = 0; k < n; ++k) {
                    if (level[k] != l)
                        continue;

                    plan.levelColumns.push_back(k);
                    for (int32_t a = plan.lowerStart[k]; a < plan.lowerStart[k + 1]; ++a)
                        plan.levelBlocks.push_back(plan.lowerList[a]);
                }

                plan.levelColumnStart.push_back((int32_t)plan.levelColumns.size());
                plan.levelBlockStart.push_back((int32_t)plan.levelBlocks.size());
            }
        }

        int32_t ExponentAt(const PhysicsObjectPlan& plan, std::span<const int64_t> words, int32_t position, int32_t r) {
            return (int32_t)words[plan.OffsetExponents() + (size_t)position * 6 + r];
        }

    }  // namespace

    PhysicsObjectPlan BuildPhysicsObjectPlan(int32_t n, const std::vector<std::pair<int32_t, int32_t>>& edges) {
        PhysicsObjectPlan plan;
        plan.n = n;
        plan.order = EliminationOrder(n, edges);
        plan.positionOf.assign(n, 0);
        for (int32_t k = 0; k < n; ++k)
            plan.positionOf[plan.order[k]] = k;

        const std::vector<std::vector<int32_t>> lowerRows = SymbolicLowerRows(plan, edges);
        NumberBlocks(plan, lowerRows, edges);
        AssignLevels(plan, lowerRows);
        return plan;
    }

    std::vector<uint32_t> PhysicsObjectPlan::Schedule() const {
        // 先頭 16 語: n・ブロックの数・段の数・1 物の語の数・各表の始まり 12 個(試作 object_direct_gpu.hlsl の S_*)
        constexpr int32_t HEADER = 16;
        std::vector<uint32_t> schedule(HEADER, 0);
        schedule[0] = (uint32_t)n;
        schedule[1] = (uint32_t)blockCount;
        schedule[2] = (uint32_t)levelCount;
        schedule[3] = (uint32_t)Words();
        int32_t slot = 4;
        const auto append = [&](const std::vector<int32_t>& values) {
            schedule[slot++] = (uint32_t)schedule.size();
            for (const int32_t v : values)
                schedule.push_back((uint32_t)v);
        };

        std::vector<int32_t> pairs;
        for (const auto& [left, right] : contributions) {
            pairs.push_back(left);
            pairs.push_back(right);
        }

        append(blockRow);           // 4
        append(contributionStart);  // 5
        append(pairs);              // 6
        append(lowerStart);         // 7
        append(lowerList);          // 8
        append(rowStart);           // 9
        append(rowList);            // 10
        append(levelColumnStart);   // 11
        append(levelColumns);       // 12
        append(levelBlockStart);    // 13
        append(levelBlocks);        // 14
        append(blockColumn);        // 15
        return schedule;
    }

    void LoadPhysicsObjectMatrix(const PhysicsObjectPlan& plan, const PhysicsObjectMatrix& matrix,
                                 std::span<int64_t> words) {
        const int32_t n = plan.n;
        std::fill(words.begin(), words.begin() + (ptrdiff_t)plan.Words(), 0);

        // 自由度ごとの尺度 e: 対角 × 2^(2e) の msb が 40 か 41
        for (int32_t k = 0; k < n; ++k) {
            const PxMat6& a = matrix.diagonal[plan.order[k]];
            for (int32_t r = 0; r < 6; ++r) {
                const int64_t value = std::max<int64_t>(a.m[r * 6 + r], 1);
                words[plan.OffsetExponents() + (size_t)k * 6 + r] = FloorHalf(DIAGONAL_TARGET_BITS - MsbOf(value));
            }
        }

        const auto store = [&](int32_t block, int32_t rowPosition, int32_t columnPosition, const PxMat6& a,
                               bool transpose) {
            for (int32_t r = 0; r < 6; ++r) {
                for (int32_t c = 0; c < 6; ++c) {
                    const int64_t value = transpose ? a.m[c * 6 + r] : a.m[r * 6 + c];
                    const int32_t shift = ExponentAt(plan, words, rowPosition, r) +
                                          ExponentAt(plan, words, columnPosition, c);
                    words[(size_t)block * 36 + r * 6 + c] = ShiftSigned(value, shift);
                }
            }
        };

        for (int32_t k = 0; k < n; ++k)
            store(k, k, k, matrix.diagonal[plan.order[k]], false);

        std::map<std::pair<int32_t, int32_t>, int32_t> blockOf;
        for (int32_t b = n; b < plan.blockCount; ++b)
            blockOf[{plan.blockRow[b], plan.blockColumn[b]}] = b;

        for (const PhysicsObjectMatrix::OffDiagonal& entry : matrix.offDiagonal) {
            const int32_t i = plan.positionOf[entry.row];
            const int32_t j = plan.positionOf[entry.column];
            if (i > j)
                store(blockOf.at({i, j}), i, j, entry.block, false);
            else
                store(blockOf.at({j, i}), j, i, entry.block, true);
        }
    }

    int32_t LoadPhysicsObjectRhs(const PhysicsObjectPlan& plan, std::span<const PxVec6> rhs, std::span<int64_t> words) {
        const int32_t n = plan.n;
        int32_t largest = -1;
        for (int32_t k = 0; k < n; ++k) {
            for (int32_t r = 0; r < 6; ++r) {
                const int64_t value = rhs[plan.order[k]].v[r];
                if (value != 0)
                    largest = std::max(largest, MsbOf(value) + ExponentAt(plan, words, k, r));
            }
        }

        const int32_t rhsExponent = largest < 0 ? 0 : RHS_TARGET_BITS - largest;
        for (int32_t k = 0; k < n; ++k) {
            for (int32_t r = 0; r < 6; ++r) {
                const int32_t shift = ExponentAt(plan, words, k, r) + rhsExponent;
                words[plan.OffsetRhs() + (size_t)k * 6 + r] = ShiftSigned(rhs[plan.order[k]].v[r], shift);
            }
        }

        return rhsExponent;
    }

    std::vector<PxVec6> ReadPhysicsObjectSolution(const PhysicsObjectPlan& plan, int32_t rhsExponent,
                                                  std::span<const int64_t> words) {
        std::vector<PxVec6> solution((size_t)plan.n);
        for (int32_t k = 0; k < plan.n; ++k) {
            for (int32_t r = 0; r < 6; ++r) {
                const int32_t shift = ExponentAt(plan, words, k, r) - rhsExponent - SOLUTION_TO_DELTA_SHIFT;
                solution[plan.order[k]].v[r] = ShiftSigned(words[plan.OffsetX() + (size_t)k * 6 + r], shift);
            }
        }

        return solution;
    }

    void FactorPhysicsObject(const PhysicsObjectPlan& plan, std::span<int64_t> words) {
        for (int32_t level = 0; level < plan.levelCount; ++level) {
            // ① 目標のブロック(段の列の対角と下のブロック)= A − Σ 寄与 → W の置き場へ
            std::vector<int32_t> targets;
            for (int32_t a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a)
                targets.push_back(plan.levelColumns[a]);

            for (int32_t a = plan.levelBlockStart[level]; a < plan.levelBlockStart[level + 1]; ++a)
                targets.push_back(plan.levelBlocks[a]);

            std::vector<int64_t> pulled(targets.size() * 36);
            for (size_t t = 0; t < targets.size(); ++t) {
                for (int32_t e = 0; e < 36; ++e)
                    pulled[t * 36 + e] = PullEntry(plan, words, targets[t], e);
            }

            for (size_t t = 0; t < targets.size(); ++t) {
                for (int32_t e = 0; e < 36; ++e)
                    words[plan.OffsetW() + (size_t)targets[t] * 36 + e] = pulled[t * 36 + e];
            }

            // ② 対角の分解
            for (int32_t a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int32_t k = plan.levelColumns[a];
                const ObjDiagonalFactor factor = ObjFactorDiagonal(LoadBlock(words, plan.OffsetW(), k));
                for (int32_t z = 0; z < 36; ++z)
                    words[plan.OffsetL() + (size_t)k * 36 + z] = factor.lower[z];

                for (int32_t t = 0; t < 6; ++t) {
                    words[plan.OffsetD() + (size_t)k * 12 + t] = factor.pivots[t];
                    words[plan.OffsetD() + (size_t)k * 12 + 6 + t] = factor.reciprocals[t];
                }
            }

            // ③ 下のブロックの行: W = S L̃⁻ᵀ・L = W D⁻¹
            for (int32_t a = plan.levelBlockStart[level]; a < plan.levelBlockStart[level + 1]; ++a) {
                const int32_t block = plan.levelBlocks[a];
                const ObjDiagonalFactor factor = LoadFactor(plan, words, plan.blockColumn[block]);
                for (int32_t r = 0; r < 6; ++r) {
                    ObjRow s{};
                    for (int32_t t = 0; t < 6; ++t)
                        s[t] = words[plan.OffsetW() + (size_t)block * 36 + r * 6 + t];

                    const ObjRow w = ObjSolveRowW(factor, s);
                    const ObjRow l = ObjLowerFromW(factor, w);
                    for (int32_t t = 0; t < 6; ++t) {
                        words[plan.OffsetW() + (size_t)block * 36 + r * 6 + t] = w[t];
                        words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t] = l[t];
                    }
                }
            }
        }
    }

    void SolvePhysicsObject(const PhysicsObjectPlan& plan, std::span<int64_t> words) {
        // 前: c = 右辺 − Σ L(k,m) z_m、L̃ z = c、y = z D⁻¹(X へ)
        for (int32_t level = 0; level < plan.levelCount; ++level) {
            for (int32_t a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int32_t k = plan.levelColumns[a];
                ObjRow c{};
                for (int32_t r = 0; r < 6; ++r) {
                    FxU128 sum = ObjWideZero();
                    for (int32_t p = plan.rowStart[k]; p < plan.rowStart[k + 1]; ++p) {
                        const int32_t block = plan.rowList[p];
                        const int32_t m = plan.blockColumn[block];
                        for (int32_t t = 0; t < 6; ++t)
                            sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t],
                                                words[plan.OffsetZ() + (size_t)m * 6 + t]);
                    }

                    c[r] = ObjSubtractSum(words[plan.OffsetRhs() + (size_t)k * 6 + r], sum);
                }

                const ObjForward forward = ObjForwardDiagonal(LoadFactor(plan, words, k), c);
                for (int32_t t = 0; t < 6; ++t) {
                    words[plan.OffsetZ() + (size_t)k * 6 + t] = forward.z[t];
                    words[plan.OffsetX() + (size_t)k * 6 + t] = forward.y[t];
                }
            }
        }

        // 後ろ: c = y − Σ L(i,k)ᵀ x_i、L̃ᵀ x = c
        for (int32_t level = plan.levelCount - 1; level >= 0; --level) {
            for (int32_t a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int32_t k = plan.levelColumns[a];
                ObjRow c{};
                for (int32_t t = 0; t < 6; ++t) {
                    FxU128 sum = ObjWideZero();
                    for (int32_t p = plan.lowerStart[k]; p < plan.lowerStart[k + 1]; ++p) {
                        const int32_t block = plan.lowerList[p];
                        const int32_t i = plan.blockRow[block];
                        for (int32_t r = 0; r < 6; ++r)
                            sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t],
                                                words[plan.OffsetX() + (size_t)i * 6 + r]);
                    }

                    c[t] = ObjSubtractSum(words[plan.OffsetX() + (size_t)k * 6 + t], sum);
                }

                const ObjRow x = ObjBackwardDiagonal(LoadFactor(plan, words, k), c);
                for (int32_t t = 0; t < 6; ++t)
                    words[plan.OffsetX() + (size_t)k * 6 + t] = x[t];
            }
        }
    }

}  // namespace bicameral::sim
