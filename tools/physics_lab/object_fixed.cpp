// object_fixed.cpp — 物ごとの直接の解きの整数の手本と段取り(T-1425)。object_fixed.h を見る。
#include "object_fixed.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <set>

#include "object_ldlt.hlsli"

namespace bicameral::lab {

    namespace {

        using namespace ::bicameral::object_ldlt;
        using ::bicameral::fx::FxU128;

        constexpr int DIAGONAL_TARGET_BITS = 40;  // 対角を [2^40, 2^42) に
        constexpr int RHS_TARGET_BITS = 40;       // 右辺の一番大きい値を [2^40, 2^41) に

        ObjBlock LoadBlock(const int64_t* words, size_t offset, int block) {
            ObjBlock result{};
            for (int z = 0; z < 36; ++z)
                result[z] = words[offset + (size_t)block * 36 + z];

            return result;
        }

        ObjDiagonalFactor LoadFactor(const ObjectPlan& plan, const int64_t* words, int column) {
            ObjDiagonalFactor factor{};
            factor.lower = LoadBlock(words, plan.OffsetL(), column);
            for (int t = 0; t < 6; ++t) {
                factor.pivots[t] = words[plan.OffsetD() + (size_t)column * 12 + t];
                factor.reciprocals[t] = words[plan.OffsetD() + (size_t)column * 12 + 6 + t];
            }

            return factor;
        }

        // 段の目標のブロックの 1 語: A − Σ L(i,m) W(j,m)ᵀ(GPU の PullEntry と同じ)
        int64_t PullEntry(const ObjectPlan& plan, const int64_t* words, int block, int entry) {
            const int r = entry / 6;
            const int c = entry % 6;
            FxU128 sum = ObjWideZero();
            for (int p = plan.contributionStart[block]; p < plan.contributionStart[block + 1]; ++p) {
                const auto [left, right] = plan.contributions[p];
                for (int t = 0; t < 6; ++t)
                    sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)left * 36 + r * 6 + t],
                                        words[plan.OffsetW() + (size_t)right * 36 + c * 6 + t]);
            }

            return ObjSubtractSum(words[(size_t)block * 36 + entry], sum);
        }

        int SmallestDegree(const std::vector<std::set<int>>& graph, const std::vector<char>& eliminated) {
            int best = -1;
            for (int k = 0; k < (int)graph.size(); ++k) {
                if (!eliminated[k] && (best < 0 || graph[k].size() < graph[best].size()))
                    best = k;
            }

            return best;
        }

    }  // namespace

    ObjectPlan BuildObjectPlan(int n, const std::vector<std::pair<int, int>>& edges, ObjectOrder order) {
        ObjectPlan plan;
        plan.n = n;

        // --- 消す順 ---
        {
            std::vector<std::set<int>> graph(n);
            for (const auto& [a, b] : edges) {
                if (a == b)
                    continue;

                graph[a].insert(b);
                graph[b].insert(a);
            }

            std::vector<char> eliminated(n, 0);
            const auto eliminate = [&](int k) {
                eliminated[k] = 1;
                plan.order.push_back(k);
                const std::vector<int> around(graph[k].begin(), graph[k].end());
                for (const int u : around) {
                    graph[u].erase(k);
                    for (const int v : around) {
                        if (u != v)
                            graph[u].insert(v);
                    }
                }
            };

            while ((int)plan.order.size() < n) {
                if (order == ObjectOrder::Sequential) {
                    eliminate(SmallestDegree(graph, eliminated));
                    continue;
                }

                // 次数 2 以下で互いに隣でない塊をまとめて(番号の順に貪欲に)。無ければ次数が一番小さい 1 つ
                std::vector<int> chosen;
                std::vector<char> blocked(n, 0);
                for (int k = 0; k < n; ++k) {
                    if (eliminated[k] || blocked[k] || graph[k].size() > 2)
                        continue;

                    chosen.push_back(k);
                    for (const int u : graph[k])
                        blocked[u] = 1;
                }

                if (chosen.empty())
                    chosen.push_back(SmallestDegree(graph, eliminated));

                for (const int k : chosen)
                    eliminate(k);
            }
        }

        plan.positionOf.assign(n, 0);
        for (int k = 0; k < n; ++k)
            plan.positionOf[plan.order[k]] = k;

        // --- 記号の分解(消す順に、残りの隣どうしをつなぐ)---
        std::vector<std::set<int>> adjacency(n);
        for (const auto& [a, b] : edges) {
            if (a == b)
                continue;

            adjacency[plan.positionOf[a]].insert(plan.positionOf[b]);
            adjacency[plan.positionOf[b]].insert(plan.positionOf[a]);
        }

        std::vector<std::vector<int>> lowerRows(n);
        for (int k = 0; k < n; ++k) {
            for (const int u : adjacency[k]) {
                if (u > k)
                    lowerRows[k].push_back(u);
            }

            for (const int u : lowerRows[k]) {
                for (const int v : lowerRows[k]) {
                    if (u != v)
                        adjacency[u].insert(v);
                }
            }
        }

        // --- ブロックの番号 ---
        std::map<std::pair<int, int>, int> blockOf;
        for (int k = 0; k < n; ++k) {
            plan.blockRow.push_back(k);
            plan.blockColumn.push_back(k);
            blockOf[{k, k}] = k;
        }

        std::set<std::pair<int, int>> original;
        for (const auto& [a, b] : edges) {
            const int i = plan.positionOf[a];
            const int j = plan.positionOf[b];
            original.insert({std::max(i, j), std::min(i, j)});
        }

        plan.lowerStart.push_back(0);
        for (int k = 0; k < n; ++k) {
            for (const int i : lowerRows[k]) {
                const int id = (int)plan.blockRow.size();
                plan.blockRow.push_back(i);
                plan.blockColumn.push_back(k);
                blockOf[{i, k}] = id;
                plan.lowerList.push_back(id);
                if (!original.contains({i, k}))
                    ++plan.fillBlocks;
            }

            plan.lowerStart.push_back((int)plan.lowerList.size());
        }

        plan.blockCount = (int)plan.blockRow.size();

        // 行 k の左のブロック
        std::vector<std::vector<int>> rows(n);
        for (int b = n; b < plan.blockCount; ++b)
            rows[plan.blockRow[b]].push_back(b);

        plan.rowStart.push_back(0);
        for (int k = 0; k < n; ++k) {
            plan.rowList.insert(plan.rowList.end(), rows[k].begin(), rows[k].end());
            plan.rowStart.push_back((int)plan.rowList.size());
        }

        // 寄与: 列 m の下の行の組 (i, j)(i ≥ j)へ (ブロック (i, m), ブロック (j, m))
        std::vector<std::vector<std::pair<int, int>>> contributions(plan.blockCount);
        for (int m = 0; m < n; ++m) {
            for (int a = plan.lowerStart[m]; a < plan.lowerStart[m + 1]; ++a) {
                for (int b = plan.lowerStart[m]; b < plan.lowerStart[m + 1]; ++b) {
                    const int left = plan.lowerList[a];
                    const int right = plan.lowerList[b];
                    const int i = plan.blockRow[left];
                    const int j = plan.blockRow[right];
                    if (i < j)
                        continue;

                    contributions[blockOf.at({i, j})].push_back({left, right});
                }
            }
        }

        plan.contributionStart.push_back(0);
        for (int b = 0; b < plan.blockCount; ++b) {
            plan.contributions.insert(plan.contributions.end(), contributions[b].begin(), contributions[b].end());
            plan.contributionStart.push_back((int)plan.contributions.size());
        }

        // --- 段(消去の木の高さ。同じ段の列は互いに依らない)---
        std::vector<int> level(n, 0);
        for (int k = 0; k < n; ++k) {
            if (!lowerRows[k].empty()) {
                const int parent = *std::ranges::min_element(lowerRows[k]);
                level[parent] = std::max(level[parent], level[k] + 1);
            }
        }

        plan.levelCount = n == 0 ? 0 : *std::ranges::max_element(level) + 1;
        plan.levelColumnStart.push_back(0);
        plan.levelBlockStart.push_back(0);
        for (int l = 0; l < plan.levelCount; ++l) {
            for (int k = 0; k < n; ++k) {
                if (level[k] != l)
                    continue;

                plan.levelColumns.push_back(k);
                for (int a = plan.lowerStart[k]; a < plan.lowerStart[k + 1]; ++a)
                    plan.levelBlocks.push_back(plan.lowerList[a]);
            }

            plan.levelColumnStart.push_back((int)plan.levelColumns.size());
            plan.levelBlockStart.push_back((int)plan.levelBlocks.size());
        }

        return plan;
    }

    std::vector<uint32_t> ObjectPlan::Schedule() const {
        // 先頭 16 語: n・ブロックの数・段の数・1 物の語の数・各表の始まり 12 個(object_direct_gpu.hlsl の S_*)
        constexpr int HEADER = 16;
        std::vector<uint32_t> schedule(HEADER, 0);
        schedule[0] = (uint32_t)n;
        schedule[1] = (uint32_t)blockCount;
        schedule[2] = (uint32_t)levelCount;
        schedule[3] = (uint32_t)Words();
        int slot = 4;
        const auto append = [&](const std::vector<int>& values) {
            schedule[slot++] = (uint32_t)schedule.size();
            for (const int v : values)
                schedule.push_back((uint32_t)v);
        };

        std::vector<int> pairs;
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

    void LoadFixedMatrix(const ObjectPlan& plan, const ObjectMatrix& matrix, FixedObject& fixed) {
        const int n = plan.n;
        fixed.words.assign(plan.Words(), 0);
        fixed.exponents.assign((size_t)n * 6, 0);
        for (int k = 0; k < n; ++k) {
            const Mat6& a = matrix.diagonal[plan.order[k]];
            for (int r = 0; r < 6; ++r) {
                const double value = std::max(a[r][r], 1e-300);
                fixed.exponents[k * 6 + r] = (int)std::ceil((DIAGONAL_TARGET_BITS - std::log2(value)) / 2);
            }
        }

        const auto store = [&](int block, int rowPosition, int columnPosition, const Mat6& a, bool transpose) {
            for (int r = 0; r < 6; ++r) {
                for (int c = 0; c < 6; ++c) {
                    const double value = transpose ? a[c][r] : a[r][c];
                    const int shift = fixed.exponents[rowPosition * 6 + r] + fixed.exponents[columnPosition * 6 + c];
                    fixed.words[(size_t)block * 36 + r * 6 + c] = std::llround(std::ldexp(value, shift));
                }
            }
        };

        for (int k = 0; k < n; ++k)
            store(k, k, k, matrix.diagonal[plan.order[k]], false);

        std::map<std::pair<int, int>, int> blockOf;
        for (int b = n; b < plan.blockCount; ++b)
            blockOf[{plan.blockRow[b], plan.blockColumn[b]}] = b;

        for (const ObjectMatrix::OffDiagonal& entry : matrix.offDiagonal) {
            const int i = plan.positionOf[entry.row];
            const int j = plan.positionOf[entry.column];
            if (i > j)
                store(blockOf.at({i, j}), i, j, entry.block, false);
            else
                store(blockOf.at({j, i}), j, i, entry.block, true);
        }
    }

    void LoadFixedRhs(const ObjectPlan& plan, const std::vector<Vec6>& rhs, FixedObject& fixed) {
        const int n = plan.n;
        double largest = 0;
        for (int k = 0; k < n; ++k) {
            for (int r = 0; r < 6; ++r)
                largest = std::max(largest, std::abs(std::ldexp(rhs[plan.order[k]][r], fixed.exponents[k * 6 + r])));
        }

        fixed.rhsExponent = largest > 0 ? RHS_TARGET_BITS - (int)std::floor(std::log2(largest)) : 0;
        for (int k = 0; k < n; ++k) {
            for (int r = 0; r < 6; ++r) {
                const int shift = fixed.exponents[k * 6 + r] + fixed.rhsExponent;
                fixed.words[plan.OffsetRhs() + (size_t)k * 6 + r] = std::llround(
                    std::ldexp(rhs[plan.order[k]][r], shift));
            }
        }
    }

    std::vector<Vec6> ReadFixedSolution(const ObjectPlan& plan, const FixedObject& fixed) {
        std::vector<Vec6> solution(plan.n);
        for (int k = 0; k < plan.n; ++k) {
            for (int r = 0; r < 6; ++r) {
                const int shift = fixed.exponents[k * 6 + r] - fixed.rhsExponent - (int)OBJ_SOLUTION_SHIFT;
                solution[plan.order[k]][r] = std::ldexp((double)fixed.words[plan.OffsetX() + (size_t)k * 6 + r],
                                                        shift);
            }
        }

        return solution;
    }

    void FactorFixed(const ObjectPlan& plan, int64_t* words) {
        for (int level = 0; level < plan.levelCount; ++level) {
            // ① 目標のブロック(段の列の対角と下のブロック)= A − Σ 寄与 → W の置き場へ
            std::vector<int> targets;
            for (int a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a)
                targets.push_back(plan.levelColumns[a]);

            for (int a = plan.levelBlockStart[level]; a < plan.levelBlockStart[level + 1]; ++a)
                targets.push_back(plan.levelBlocks[a]);

            std::vector<int64_t> pulled(targets.size() * 36);
            for (size_t t = 0; t < targets.size(); ++t) {
                for (int e = 0; e < 36; ++e)
                    pulled[t * 36 + e] = PullEntry(plan, words, targets[t], e);
            }

            for (size_t t = 0; t < targets.size(); ++t) {
                for (int e = 0; e < 36; ++e)
                    words[plan.OffsetW() + (size_t)targets[t] * 36 + e] = pulled[t * 36 + e];
            }

            // ② 対角の分解
            for (int a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int k = plan.levelColumns[a];
                const ObjDiagonalFactor factor = ObjFactorDiagonal(LoadBlock(words, plan.OffsetW(), k));
                for (int z = 0; z < 36; ++z)
                    words[plan.OffsetL() + (size_t)k * 36 + z] = factor.lower[z];

                for (int t = 0; t < 6; ++t) {
                    words[plan.OffsetD() + (size_t)k * 12 + t] = factor.pivots[t];
                    words[plan.OffsetD() + (size_t)k * 12 + 6 + t] = factor.reciprocals[t];
                }
            }

            // ③ 下のブロックの行: W = S L̃⁻ᵀ・L = W D⁻¹
            for (int a = plan.levelBlockStart[level]; a < plan.levelBlockStart[level + 1]; ++a) {
                const int block = plan.levelBlocks[a];
                const ObjDiagonalFactor factor = LoadFactor(plan, words, plan.blockColumn[block]);
                for (int r = 0; r < 6; ++r) {
                    ObjRow s{};
                    for (int t = 0; t < 6; ++t)
                        s[t] = words[plan.OffsetW() + (size_t)block * 36 + r * 6 + t];

                    const ObjRow w = ObjSolveRowW(factor, s);
                    const ObjRow l = ObjLowerFromW(factor, w);
                    for (int t = 0; t < 6; ++t) {
                        words[plan.OffsetW() + (size_t)block * 36 + r * 6 + t] = w[t];
                        words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t] = l[t];
                    }
                }
            }
        }
    }

    void SolveFixed(const ObjectPlan& plan, int64_t* words) {
        // 前: c = 右辺 − Σ L(k,m) z_m、L̃ z = c、y = z D⁻¹(X へ)
        for (int level = 0; level < plan.levelCount; ++level) {
            for (int a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int k = plan.levelColumns[a];
                ObjRow c{};
                for (int r = 0; r < 6; ++r) {
                    FxU128 sum = ObjWideZero();
                    for (int p = plan.rowStart[k]; p < plan.rowStart[k + 1]; ++p) {
                        const int block = plan.rowList[p];
                        const int m = plan.blockColumn[block];
                        for (int t = 0; t < 6; ++t)
                            sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t],
                                                words[plan.OffsetZ() + (size_t)m * 6 + t]);
                    }

                    c[r] = ObjSubtractSum(words[plan.OffsetRhs() + (size_t)k * 6 + r], sum);
                }

                const ObjForward forward = ObjForwardDiagonal(LoadFactor(plan, words, k), c);
                for (int t = 0; t < 6; ++t) {
                    words[plan.OffsetZ() + (size_t)k * 6 + t] = forward.z[t];
                    words[plan.OffsetX() + (size_t)k * 6 + t] = forward.y[t];
                }
            }
        }

        // 後ろ: c = y − Σ L(i,k)ᵀ x_i、L̃ᵀ x = c
        for (int level = plan.levelCount - 1; level >= 0; --level) {
            for (int a = plan.levelColumnStart[level]; a < plan.levelColumnStart[level + 1]; ++a) {
                const int k = plan.levelColumns[a];
                ObjRow c{};
                for (int t = 0; t < 6; ++t) {
                    FxU128 sum = ObjWideZero();
                    for (int p = plan.lowerStart[k]; p < plan.lowerStart[k + 1]; ++p) {
                        const int block = plan.lowerList[p];
                        const int i = plan.blockRow[block];
                        for (int r = 0; r < 6; ++r)
                            sum = ObjWideMulAdd(sum, words[plan.OffsetL() + (size_t)block * 36 + r * 6 + t],
                                                words[plan.OffsetX() + (size_t)i * 6 + r]);
                    }

                    c[t] = ObjSubtractSum(words[plan.OffsetX() + (size_t)k * 6 + t], sum);
                }

                const ObjRow x = ObjBackwardDiagonal(LoadFactor(plan, words, k), c);
                for (int t = 0; t < 6; ++t)
                    words[plan.OffsetX() + (size_t)k * 6 + t] = x[t];
            }
        }
    }

    int MaxBits(const int64_t* words, size_t count) {
        int bits = 0;
        for (size_t i = 0; i < count; ++i) {
            const uint64_t magnitude = words[i] < 0 ? (uint64_t)0 - (uint64_t)words[i] : (uint64_t)words[i];
            bits = std::max(bits, 64 - std::countl_zero(magnitude));
        }

        return bits;
    }

}  // namespace bicameral::lab
