// impact_split.cpp — O-3 の試作(T-1413): 当たった所からの分け直し(design-objects §2.2 の 1〜7)。
// 1 影響の半径 R(エネルギーから)→ 2 種を密に(遠いほど疎に)撒く・線なら刃の面の両側に対で並べる →
// 4 対象の塊のボクセルを「一番近い新しい種」か「自分の塊の種」の近い方へ → つながりで分ける → 5 塊の値 →
// 6 つなぎ目を作り直す → 7 当たった所に近い順に G × 面積 を払える所まで切る。乱数は全部ハッシュ(同じ入力で同じ割れ方)。
#include "impact_split.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace bicameral::impact {

    namespace chr = std::chrono;

    namespace {

        constexpr uint32_t NO_SEED = 0xFFFFFFFFu;

        double MillisecondsSince(chr::steady_clock::time_point start) {
            return chr::duration<double, std::milli>(chr::steady_clock::now() - start).count();
        }

        // 衝撃からの距離(点なら点、線なら線分)
        struct ImpactShape {
            Vec3 point;
            Vec3 lineA;
            Vec3 lineB;
            Vec3 bladeNormal;  // 刃の面の向き(線の時)
            Vec3 direction;
            double halfLength = 0;
            double slabHalfWidth = 0;
            bool line = false;

            double Distance(Vec3 p) const { return line ? DistanceToSegment(p, lineA, lineB) : Length(p - point); }

            // 刃の面の近く(面から r0 の内・線の長さの内・深さ 0〜depth)
            bool InBladeSlab(Vec3 p, double depth) const {
                if (!line)
                    return false;
                const Vec3 d = p - point;
                const Vec3 along = Normalize(lineB - lineA);
                const double into = Dot(d, direction);
                return std::abs(Dot(d, bladeNormal)) < slabHalfWidth && std::abs(Dot(d, along)) <= halfLength &&
                       into >= -slabHalfWidth && into <= depth;
            }
        };

        ImpactShape MakeShape(const ImpactRecord& impact, double slabHalfWidth) {
            ImpactShape shape;
            shape.point = impact.pointM;
            shape.line = impact.line;
            const Vec3 half = impact.lineDirection * (impact.lineLengthM * 0.5);
            shape.lineA = impact.pointM - half;
            shape.lineB = impact.pointM + half;
            shape.bladeNormal = Normalize(Cross(impact.lineDirection, impact.direction));
            shape.direction = impact.direction;
            shape.halfLength = impact.lineLengthM * 0.5;
            shape.slabHalfWidth = slabHalfWidth;
            return shape;
        }

        double DistanceToBox(Vec3 p, Vec3 boxMin, Vec3 boxMax) {
            const Vec3 d = {std::max({boxMin.x - p.x, 0.0, p.x - boxMax.x}),
                            std::max({boxMin.y - p.y, 0.0, p.y - boxMax.y}),
                            std::max({boxMin.z - p.z, 0.0, p.z - boxMax.z})};
            return Length(d);
        }

        double DistanceShapeToBox(const ImpactShape& shape, Vec3 boxMin, Vec3 boxMax) {
            if (!shape.line)
                return DistanceToBox(shape.point, boxMin, boxMax);

            double best = 1e30;
            constexpr int SAMPLES = 16;
            for (int i = 0; i <= SAMPLES; ++i) {
                const Vec3 p = shape.lineA + (shape.lineB - shape.lineA) * (static_cast<double>(i) / SAMPLES);
                best = std::min(best, DistanceToBox(p, boxMin, boxMax));
            }
            return best;
        }

        double AcceptProbability(double distance, double r0, double exponent) {
            return 1.0 / (1.0 + std::pow(distance / r0, exponent));
        }

        // --- 1: 影響の半径(design-objects §2.2 の 1)---
        // 衝撃の形からの距離ごとにボクセルを数え、そこを欠片の大きさ s(r) で刻む面 3 V / s(r) を近い順に足して、
        // G × 面 が E に届く半径を出す(薄い板・細い梁では物の形に合わせて遠くまで延びる)。s は粗い塊の大きさで頭打ち。
        // 線(刃)の時は刃の面の面積だけを足す(刃は面に沿って食い込み、面を切り切れる深さが半径になる)。
        // 求めた半径 × radiusFactor まで種を撒く(切れるのは E の分だけなので、少し広く撒いて切れ目の外を自然にする)。
        double InfluenceRadius(const VoxelObject& object, const ImpactShape& shape, const ImpactRecord& impact,
                               const Material& material, const SplitParameters& parameters) {
            const double h = object.voxelM;
            const double r0 = material.minFragmentM;
            const double maxRadius = Length(object.Extent());
            const int bins = static_cast<int>(std::ceil(maxRadius / h)) + 1;
            std::vector<uint32_t> count(static_cast<size_t>(bins), 0);
            for (size_t index = 0; index < object.chunkOf.size(); ++index) {
                if (object.chunkOf[index] == NO_CHUNK)
                    continue;
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const Vec3 p = object.Center(x, y, z);
                if (shape.line && std::abs(Dot(p - shape.point, shape.bladeNormal)) >= 0.5 * h)
                    continue;  // 線の時は刃の面の上のボクセルだけ数える

                const int bin = std::min(bins - 1, static_cast<int>(shape.Distance(p) / h));
                count[static_cast<size_t>(bin)] += 1;
            }

            const double needArea = impact.energyJ / material.fractureEnergyJPerM2;
            double area = 0;
            double radius = maxRadius;
            for (int bin = 0; bin < bins; ++bin) {
                const double r = (bin + 0.5) * h;
                const double fragment = std::min(material.coarseChunkM,
                                                 r0 / std::cbrt(AcceptProbability(r, r0, parameters.densityExponent)));
                // 点: 欠片で刻む面 3 V / s。線: 刃の面そのもの(面の上のボクセル 1 個につき h²)
                const double cells = count[static_cast<size_t>(bin)];
                area += shape.line ? cells * h * h : 3.0 * cells * h * h * h / fragment;
                if (area >= needArea) {
                    radius = (bin + 1) * h;
                    break;
                }
            }
            return std::clamp(parameters.radiusFactor * radius, 2.0 * r0, maxRadius);
        }

        // 対象の塊(箱が R の中に掛かる)と、そのボクセル
        void CollectTargets(const VoxelObject& object, const ImpactShape& shape, double radius,
                            std::vector<uint8_t>& isTarget, std::vector<uint32_t>& voxels, uint32_t& targetChunks) {
            isTarget.assign(object.chunks.size(), 0);
            Vec3 boxMin{1e30, 1e30, 1e30};
            Vec3 boxMax{-1e30, -1e30, -1e30};
            targetChunks = 0;
            for (size_t c = 0; c < object.chunks.size(); ++c) {
                const Chunk& chunk = object.chunks[c];
                if (chunk.voxelCount == 0 || DistanceShapeToBox(shape, chunk.boundsMin, chunk.boundsMax) > radius)
                    continue;

                isTarget[c] = 1;
                targetChunks += 1;
                boxMin = {std::min(boxMin.x, chunk.boundsMin.x), std::min(boxMin.y, chunk.boundsMin.y),
                          std::min(boxMin.z, chunk.boundsMin.z)};
                boxMax = {std::max(boxMax.x, chunk.boundsMax.x), std::max(boxMax.y, chunk.boundsMax.y),
                          std::max(boxMax.z, chunk.boundsMax.z)};
            }

            voxels.clear();
            if (targetChunks == 0)
                return;

            const double h = object.voxelM;
            const int x0 = std::max(0, static_cast<int>(boxMin.x / h));
            const int y0 = std::max(0, static_cast<int>(boxMin.y / h));
            const int z0 = std::max(0, static_cast<int>(boxMin.z / h));
            const int x1 = std::min(object.sizeX - 1, static_cast<int>(boxMax.x / h));
            const int y1 = std::min(object.sizeY - 1, static_cast<int>(boxMax.y / h));
            const int z1 = std::min(object.sizeZ - 1, static_cast<int>(boxMax.z / h));
            for (int z = z0; z <= z1; ++z) {
                for (int y = y0; y <= y1; ++y) {
                    for (int x = x0; x <= x1; ++x) {
                        const size_t index = object.Index(x, y, z);
                        const uint32_t chunk = object.chunkOf[index];
                        if (chunk != NO_CHUNK && isTarget[chunk] != 0)
                            voxels.push_back(static_cast<uint32_t>(index));
                    }
                }
            }
        }

        // --- 2・3: 種を撒く ---

        // 点の撒き方: 間隔 r0 の格子を揺らし、確率 ρ(r) / ρ0 で残す。線の時は刃の面から 3 r0 の内を空ける
        // (空けないと、面のすぐ上の種が面の下のボクセルまで取り、面を跨ぐ塊が切り口を塞ぐ)
        void PlaceScatteredSeeds(const ImpactShape& shape, const ImpactRecord& impact, Vec3 extent, double radius,
                                 double r0, const SplitParameters& parameters, std::vector<Vec3>& seeds) {
            const Vec3 reachLo = (shape.line ? Vec3{std::min(shape.lineA.x, shape.lineB.x),
                                                    std::min(shape.lineA.y, shape.lineB.y),
                                                    std::min(shape.lineA.z, shape.lineB.z)}
                                             : shape.point) -
                                 Vec3{radius, radius, radius};
            const Vec3 reachHi = (shape.line ? Vec3{std::max(shape.lineA.x, shape.lineB.x),
                                                    std::max(shape.lineA.y, shape.lineB.y),
                                                    std::max(shape.lineA.z, shape.lineB.z)}
                                             : shape.point) +
                                 Vec3{radius, radius, radius};
            // 物の外に種を撒いても塊にならないので、物の箱で切る
            const Vec3 lo = {std::max(reachLo.x, 0.0), std::max(reachLo.y, 0.0), std::max(reachLo.z, 0.0)};
            const Vec3 hi = {std::min(reachHi.x, extent.x), std::min(reachHi.y, extent.y),
                             std::min(reachHi.z, extent.z)};
            const int i0 = static_cast<int>(std::floor(lo.x / r0));
            const int j0 = static_cast<int>(std::floor(lo.y / r0));
            const int k0 = static_cast<int>(std::floor(lo.z / r0));
            const int i1 = static_cast<int>(std::floor(hi.x / r0));
            const int j1 = static_cast<int>(std::floor(hi.y / r0));
            const int k1 = static_cast<int>(std::floor(hi.z / r0));
            const double scale = shape.line ? parameters.bladeSideDensity : 1.0;
            for (int k = k0; k <= k1; ++k) {
                for (int j = j0; j <= j1; ++j) {
                    for (int i = i0; i <= i1; ++i) {
                        const uint64_t cellKey = (static_cast<uint64_t>(k + 32768) << 32) |
                                                 (static_cast<uint64_t>(j + 32768) << 16) |
                                                 static_cast<uint64_t>(i + 32768);
                        const uint64_t hash = HashKey(impact.key, cellKey);
                        const Vec3 p = {(i + Unit(Mix64(hash))) * r0, (j + Unit(Mix64(hash + 1))) * r0,
                                        (k + Unit(Mix64(hash + 2))) * r0};
                        const double distance = shape.Distance(p);
                        if (distance > radius)
                            continue;
                        if (shape.line && std::abs(Dot(p - shape.point, shape.bladeNormal)) < 3.0 * r0)
                            continue;
                        if (Unit(Mix64(hash + 3)) < scale * AcceptProbability(distance, r0, parameters.densityExponent))
                            seeds.push_back(p);
                    }
                }
            }
        }

        // 線の撒き方: 刃の面(線の向き × 当たった向き)の上に間隔 1.5 r0 の格子を置き、面の両側に ±r0/2 の対を置く。
        // 対の真ん中が Voronoi の境になるので、刃の面どおりに切れる(design-objects §2.2 の 3)。
        // 対は深さで間引かない(間引くと深い所で面が途切れ、切り口が粗い塊の境へ逸れる。2026-12-01 の画像で確かめた)。
        void PlaceBladeSeeds(const ImpactShape& shape, const ImpactRecord& impact, double radius, double r0,
                             std::vector<Vec3>& seeds) {
            const double spacing = 1.5 * r0;
            const double offset = 0.5 * r0;
            const int alongCount = static_cast<int>(std::ceil(impact.lineLengthM / spacing));
            const int depthCount = static_cast<int>(std::ceil(radius / spacing));
            for (int w = 0; w <= depthCount; ++w) {
                for (int u = 0; u <= alongCount; ++u) {
                    const uint64_t hash = HashKey(impact.key ^ 0xB1ADEull,
                                                  (static_cast<uint64_t>(w) << 20) | static_cast<uint64_t>(u));
                    const double along = (u + 0.25 + 0.5 * Unit(Mix64(hash))) * spacing - 0.5 * impact.lineLengthM;
                    const double depth = (w + 0.5 * Unit(Mix64(hash + 1))) * spacing;
                    const Vec3 q = shape.point + impact.lineDirection * along + impact.direction * depth;
                    if (depth > radius)
                        continue;

                    seeds.push_back(q + shape.bladeNormal * offset);
                    seeds.push_back(q - shape.bladeNormal * offset);
                }
            }
        }

        // --- 4: 一番近い種を引く格子(CSR)---
        struct SeedGrid {
            Vec3 origin;
            double cell = 0;
            int sizeX = 0;
            int sizeY = 0;
            int sizeZ = 0;
            std::vector<uint32_t> start;  // セルごとの始まり(+1 個)
            std::vector<uint32_t> items;  // 種の番号

            int Clamp(double value, int size) const {
                return std::clamp(static_cast<int>(std::floor(value / cell)), 0, size - 1);
            }
        };

        SeedGrid BuildSeedGrid(const std::vector<Vec3>& seeds, Vec3 boxMin, Vec3 boxMax, double cell) {
            SeedGrid grid;
            grid.cell = cell;
            for (const Vec3& s : seeds) {
                boxMin = {std::min(boxMin.x, s.x), std::min(boxMin.y, s.y), std::min(boxMin.z, s.z)};
                boxMax = {std::max(boxMax.x, s.x), std::max(boxMax.y, s.y), std::max(boxMax.z, s.z)};
            }
            grid.origin = boxMin;
            grid.sizeX = static_cast<int>((boxMax.x - boxMin.x) / cell) + 1;
            grid.sizeY = static_cast<int>((boxMax.y - boxMin.y) / cell) + 1;
            grid.sizeZ = static_cast<int>((boxMax.z - boxMin.z) / cell) + 1;
            const size_t cells = static_cast<size_t>(grid.sizeX) * grid.sizeY * grid.sizeZ;
            grid.start.assign(cells + 1, 0);
            std::vector<uint32_t> cellOf(seeds.size());
            for (size_t i = 0; i < seeds.size(); ++i) {
                const Vec3 p = seeds[i] - grid.origin;
                const size_t c = (static_cast<size_t>(grid.Clamp(p.z, grid.sizeZ)) * grid.sizeY +
                                  static_cast<size_t>(grid.Clamp(p.y, grid.sizeY))) *
                                     grid.sizeX +
                                 static_cast<size_t>(grid.Clamp(p.x, grid.sizeX));
                cellOf[i] = static_cast<uint32_t>(c);
                grid.start[c + 1] += 1;
            }
            for (size_t c = 0; c < cells; ++c)
                grid.start[c + 1] += grid.start[c];

            grid.items.resize(seeds.size());
            std::vector<uint32_t> fill(grid.start.begin(), grid.start.end() - 1);
            for (size_t i = 0; i < seeds.size(); ++i)
                grid.items[fill[cellOf[i]]++] = static_cast<uint32_t>(i);
            return grid;
        }

        // セル 1 つの中の種で一番近いものを更新する
        void VisitCell(const SeedGrid& grid, const std::vector<Vec3>& seeds, Vec3 p, int i, int j, int k,
                       double& bestSquared, uint32_t& best) {
            const size_t c = (static_cast<size_t>(k) * grid.sizeY + static_cast<size_t>(j)) * grid.sizeX +
                             static_cast<size_t>(i);
            for (uint32_t n = grid.start[c]; n < grid.start[c + 1]; ++n) {
                const uint32_t s = grid.items[n];
                const Vec3 d = seeds[s] - p;
                const double distanceSquared = Dot(d, d);
                if (distanceSquared < bestSquared || (distanceSquared == bestSquared && s < best)) {
                    bestSquared = distanceSquared;
                    best = s;
                }
            }
        }

        // 輪を広げて一番近い種を探す。bestSquared(自分の塊の種までの距離²)より近い種が無ければ NO_SEED。
        // 輪 ring のセルは、点から (ring − 1) × セルより遠いので、それが今の一番より遠くなったら止める。
        uint32_t NearestSeed(const SeedGrid& grid, const std::vector<Vec3>& seeds, Vec3 p, double bestSquared) {
            const Vec3 local = p - grid.origin;
            const int ci = grid.Clamp(local.x, grid.sizeX);
            const int cj = grid.Clamp(local.y, grid.sizeY);
            const int ck = grid.Clamp(local.z, grid.sizeZ);
            const int maxRing = std::max({ci, cj, ck, grid.sizeX - 1 - ci, grid.sizeY - 1 - cj, grid.sizeZ - 1 - ck});
            uint32_t best = NO_SEED;
            for (int ring = 0; ring <= maxRing; ++ring) {
                const double reach = (ring - 1) * grid.cell;
                if (reach > 0 && reach * reach >= bestSquared)
                    break;

                // 殻だけを歩く(k・j が殻の上なら i の行を全部、そうでなければ i の両端だけ)
                for (int k = std::max(0, ck - ring); k <= std::min(grid.sizeZ - 1, ck + ring); ++k) {
                    for (int j = std::max(0, cj - ring); j <= std::min(grid.sizeY - 1, cj + ring); ++j) {
                        const bool onShell = std::abs(k - ck) == ring || std::abs(j - cj) == ring;
                        if (onShell) {
                            for (int i = std::max(0, ci - ring); i <= std::min(grid.sizeX - 1, ci + ring); ++i)
                                VisitCell(grid, seeds, p, i, j, k, bestSquared, best);
                            continue;
                        }
                        if (ci - ring >= 0)
                            VisitCell(grid, seeds, p, ci - ring, j, k, bestSquared, best);
                        if (ring > 0 && ci + ring < grid.sizeX)
                            VisitCell(grid, seeds, p, ci + ring, j, k, bestSquared, best);
                    }
                }
            }
            return best;
        }

        // 対象のボクセルを振り分ける。新しい種が勝ったら、(その種・元の塊)の塊(初めてなら作る)へ。
        // 新しい塊は元の塊を跨がない: 前の衝撃で切れたつなぎ目を、作り直した後も引き継ぐため(同じ所を 2 回打つ。§2.4 の 5)
        // seedReach: 衝撃の形から一番遠い種までの距離(これより遠いボクセルは、自分の種より近い種があり得るかだけ先に見る)
        void AssignVoxels(VoxelObject& object, const std::vector<uint32_t>& voxels, const std::vector<Vec3>& seeds,
                          const SeedGrid& grid, const ImpactShape& shape, double seedReach, double bladeDepth) {
            std::unordered_map<uint64_t, uint32_t> pieceChunk;  // (種・元の塊) → 新しい塊
            for (const uint32_t index : voxels) {
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const Vec3 p = object.Center(x, y, z);
                const Vec3 own = object.chunks[object.chunkOf[index]].seed - p;
                double ownSquared = Dot(own, own);
                if (shape.InBladeSlab(p, bladeDepth))
                    ownSquared = std::numeric_limits<
                        double>::max();  // 刃の面の近くは古い塊を残さない(面を跨ぐ塊が切り口を塞ぐ)

                const double lowerBound = shape.Distance(p) - seedReach;
                if (lowerBound > 0 && lowerBound * lowerBound >= ownSquared)
                    continue;

                const uint32_t seed = NearestSeed(grid, seeds, p, ownSquared);
                if (seed == NO_SEED)
                    continue;

                const uint32_t origin = object.chunkOf[index];
                const auto [found, created] = pieceChunk.try_emplace((static_cast<uint64_t>(seed) << 32) | origin,
                                                                     static_cast<uint32_t>(object.chunks.size()));
                if (created)
                    object.chunks.push_back(Chunk{.seed = seeds[seed], .origin = origin});
                object.chunkOf[index] = found->second;
            }
        }

        // --- 6: つなぎ目(面を数える)---
        struct JointSums {
            uint32_t faces = 0;
            Vec3 centroidSum;
            Vec3 normalSum;
        };

        void AddFace(std::unordered_map<uint64_t, JointSums>& sums, uint32_t a, uint32_t b, Vec3 faceCenter,
                     Vec3 directionAtoB) {
            JointSums& s = sums[PairKey(a, b)];
            s.faces += 1;
            s.centroidSum = s.centroidSum + faceCenter;
            s.normalSum = s.normalSum + (a < b ? directionAtoB : directionAtoB * -1.0);
        }

        std::vector<Joint> FinishJoints(const std::unordered_map<uint64_t, JointSums>& sums, double voxelM) {
            std::vector<Joint> joints;
            joints.reserve(sums.size());
            for (const auto& [key, s] : sums) {
                Joint joint;
                joint.chunkA = static_cast<uint32_t>(key >> 32);
                joint.chunkB = static_cast<uint32_t>(key & 0xFFFFFFFFu);
                joint.faceCount = s.faces;
                joint.centroidM = s.centroidSum * (1.0 / s.faces);
                joint.normal = Normalize(s.normalSum);
                joint.areaM2 = s.faces * voxelM * voxelM;
                joints.push_back(joint);
            }
            std::ranges::sort(joints, [](const Joint& l, const Joint& r) {
                return PairKey(l.chunkA, l.chunkB) < PairKey(r.chunkA, r.chunkB);
            });
            return joints;
        }

        // 対象のボクセルから面を数える(対象どうしは + の向きだけ・対象の外とは両方の向き)
        std::vector<Joint> RebuildJoints(const VoxelObject& object, const std::vector<uint32_t>& voxels,
                                         const std::vector<uint8_t>& isAffected) {
            std::unordered_map<uint64_t, JointSums> sums;
            const double half = object.voxelM * 0.5;
            for (const uint32_t index : voxels) {
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const uint32_t self = object.chunkOf[index];
                const Vec3 center = object.Center(x, y, z);
                for (size_t d = 0; d < NEIGHBOR_STEPS.size(); ++d) {
                    const auto& step = NEIGHBOR_STEPS[d];
                    const uint32_t other = object.ChunkAt(x + step[0], y + step[1], z + step[2]);
                    if (other == NO_CHUNK || other == self)
                        continue;
                    if (isAffected[other] != 0 && (d % 2) == 1)
                        continue;

                    const Vec3 direction = {static_cast<double>(step[0]), static_cast<double>(step[1]),
                                            static_cast<double>(step[2])};
                    AddFace(sums, self, other, center + direction * half, direction);
                }
            }
            return FinishJoints(sums, object.voxelM);
        }

        // --- 7: 当たった所に近い順に G × 面積 を払える所まで切る ---
        double CutOrderKey(const Joint& joint, const ImpactShape& shape, const ImpactRecord& impact,
                           const SplitParameters& parameters) {
            if (shape.line) {
                const double alignment = std::abs(Dot(joint.normal, shape.bladeNormal));
                // 刃の面に写した点の線からの距離(食い込む深さ)+ 面から離れた距離の重み + 向きの違い
                const double offPlane = Dot(joint.centroidM - shape.point, shape.bladeNormal);
                const Vec3 onPlane = joint.centroidM - shape.bladeNormal * offPlane;
                return shape.Distance(onPlane) + parameters.bladeOffPlaneWeight * std::abs(offPlane) +
                       parameters.bladeAlignPenaltyM * (1.0 - alignment);
            }
            const Vec3 d = joint.centroidM - shape.point;
            return Length(d) - parameters.directionBias * std::max(0.0, Dot(d, impact.direction));
        }

        void CutByEnergy(std::vector<Joint>& joints, size_t firstNew, const ImpactShape& shape,
                         const ImpactRecord& impact, const Material& material, const SplitParameters& parameters,
                         SplitReport& report) {
            std::vector<std::pair<double, uint32_t>> order;
            for (size_t i = firstNew; i < joints.size(); ++i)
                order.emplace_back(CutOrderKey(joints[i], shape, impact, parameters), static_cast<uint32_t>(i));
            std::ranges::sort(order);

            double budget = impact.energyJ;
            for (const auto& [key, index] : order) {
                Joint& joint = joints[index];
                if (joint.cut)
                    continue;  // 前の衝撃で切れたまま
                const double cost = material.fractureEnergyJPerM2 * joint.areaM2 * (1.0 - joint.damage);
                if (cost > budget) {
                    joint.damage = std::min(1.0,
                                            joint.damage + budget / (material.fractureEnergyJPerM2 * joint.areaM2));
                    report.energyUsedJ += budget;
                    break;
                }
                budget -= cost;
                joint.cut = true;
                report.energyUsedJ += cost;
                report.cutAreaM2 += joint.areaM2;
                report.jointsCut += 1;
            }
        }

    }  // namespace

    std::vector<Joint> BuildAllJoints(const VoxelObject& object) {
        std::vector<uint32_t> all;
        for (size_t index = 0; index < object.chunkOf.size(); ++index) {
            if (object.chunkOf[index] != NO_CHUNK)
                all.push_back(static_cast<uint32_t>(index));
        }
        const std::vector<uint8_t> everything(object.chunks.size(), 1);
        return RebuildJoints(object, all, everything);
    }

    SplitReport SplitAtImpact(VoxelObject& object, std::vector<Joint>& joints, const ImpactRecord& impact,
                              const Material& material, const SplitParameters& parameters, Workspace& workspace) {
        SplitReport report;
        report.chunksBefore = static_cast<uint32_t>(object.AliveChunks());
        const ImpactShape shape = MakeShape(impact, material.minFragmentM);

        // --- 1: 半径と対象 ---
        auto start = chr::steady_clock::now();
        report.radiusM = InfluenceRadius(object, shape, impact, material, parameters);
        std::vector<uint8_t> isTarget;
        std::vector<uint32_t> voxels;
        CollectTargets(object, shape, report.radiusM, isTarget, voxels, report.targetChunks);
        report.targetVoxels = static_cast<uint32_t>(voxels.size());
        report.timings.targetMs = MillisecondsSince(start);
        if (voxels.empty())
            return report;

        // --- 2・3: 種 ---
        start = chr::steady_clock::now();
        std::vector<Vec3> seeds;
        PlaceScatteredSeeds(shape, impact, object.Extent(), report.radiusM, material.minFragmentM, parameters, seeds);
        if (impact.line)
            PlaceBladeSeeds(shape, impact, report.radiusM, material.minFragmentM, seeds);
        report.seeds = static_cast<uint32_t>(seeds.size());
        report.timings.seedsMs = MillisecondsSince(start);

        // --- 4: 振り分け ---
        start = chr::steady_clock::now();
        const size_t chunksBeforeAssign = object.chunks.size();
        if (!seeds.empty()) {
            Vec3 boxMin = object.Extent();
            Vec3 boxMax{};
            for (const uint32_t index : voxels) {
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const Vec3 p = object.Center(x, y, z);
                boxMin = {std::min(boxMin.x, p.x), std::min(boxMin.y, p.y), std::min(boxMin.z, p.z)};
                boxMax = {std::max(boxMax.x, p.x), std::max(boxMax.y, p.y), std::max(boxMax.z, p.z)};
            }
            // 格子のセルは、種が平均 2 個入る大きさ(r0 より小さくしない)。外の疎な所で輪を広げすぎないため
            const Vec3 box = boxMax - boxMin;
            const double volume = std::max(box.x, material.minFragmentM) * std::max(box.y, material.minFragmentM) *
                                  std::max(box.z, material.minFragmentM);
            const double cell = std::max(material.minFragmentM,
                                         std::cbrt(2.0 * volume / static_cast<double>(seeds.size())));
            const SeedGrid grid = BuildSeedGrid(seeds, boxMin, boxMax, cell);
            double seedReach = 0;
            for (const Vec3& seed : seeds)
                seedReach = std::max(seedReach, shape.Distance(seed));
            AssignVoxels(object, voxels, seeds, grid, shape, seedReach, report.radiusM);
        }
        report.timings.assignMs = MillisecondsSince(start);

        // --- つながりで分ける ---
        start = chr::steady_clock::now();
        SplitDisconnected(object, voxels, static_cast<uint32_t>(chunksBeforeAssign), workspace);
        report.timings.connectMs = MillisecondsSince(start);

        // --- 5: 塊の値(対象の古い塊 + 新しい塊)---
        start = chr::steady_clock::now();
        std::vector<uint8_t> isAffected(object.chunks.size(), 0);
        std::vector<uint32_t> affected;
        for (size_t c = 0; c < object.chunks.size(); ++c) {
            if ((c < isTarget.size() && isTarget[c] != 0) || c >= chunksBeforeAssign) {
                isAffected[c] = 1;
                affected.push_back(static_cast<uint32_t>(c));
            }
        }
        UpdateChunkInfo(object, voxels, affected);
        report.timings.infoMs = MillisecondsSince(start);

        // --- 6: つなぎ目(対象に触れるものを捨てて作り直す。元の塊どうしのつなぎ目の切れ・傷みは引き継ぐ)---
        start = chr::steady_clock::now();
        std::unordered_map<uint64_t, Joint> previous;
        std::erase_if(joints, [&](const Joint& joint) {
            const bool affected = isAffected[joint.chunkA] != 0 || isAffected[joint.chunkB] != 0;
            if (affected && (joint.cut || joint.damage > 0))
                previous.emplace(PairKey(joint.chunkA, joint.chunkB), joint);
            return affected;
        });
        const size_t firstNew = joints.size();
        std::vector<Joint> rebuilt = RebuildJoints(object, voxels, isAffected);
        auto originOf = [&](uint32_t chunk) {
            return chunk < chunksBeforeAssign ? chunk : object.chunks[chunk].origin;
        };
        for (Joint& joint : rebuilt) {
            const auto found = previous.find(PairKey(originOf(joint.chunkA), originOf(joint.chunkB)));
            if (found == previous.end())
                continue;
            joint.cut = found->second.cut;
            joint.damage = found->second.damage;
        }
        joints.insert(joints.end(), rebuilt.begin(), rebuilt.end());
        report.jointsAffected = static_cast<uint32_t>(rebuilt.size());
        report.timings.jointsMs = MillisecondsSince(start);

        // --- 7: 切る ---
        start = chr::steady_clock::now();
        CutByEnergy(joints, firstNew, shape, impact, material, parameters, report);
        report.timings.cutMs = MillisecondsSince(start);

        report.chunksAfter = static_cast<uint32_t>(object.AliveChunks());
        return report;
    }

    std::vector<uint32_t> FindPieces(const VoxelObject& object, const std::vector<Joint>& joints,
                                     uint32_t& pieceCount) {
        // 切れていないつなぎ目で結ぶ(素集合)
        std::vector<uint32_t> parent(object.chunks.size());
        for (size_t i = 0; i < parent.size(); ++i)
            parent[i] = static_cast<uint32_t>(i);
        auto find = [&](uint32_t a) {
            while (parent[a] != a) {
                parent[a] = parent[parent[a]];
                a = parent[a];
            }
            return a;
        };
        for (const Joint& joint : joints) {
            if (joint.cut)
                continue;
            const uint32_t a = find(joint.chunkA);
            const uint32_t b = find(joint.chunkB);
            if (a != b)
                parent[std::max(a, b)] = std::min(a, b);
        }

        std::vector<uint32_t> pieceOf(object.chunks.size(), NO_CHUNK);
        std::vector<uint32_t> rootPiece(object.chunks.size(), NO_CHUNK);
        pieceCount = 0;
        for (size_t c = 0; c < object.chunks.size(); ++c) {
            if (object.chunks[c].voxelCount == 0)
                continue;
            const uint32_t root = find(static_cast<uint32_t>(c));
            if (rootPiece[root] == NO_CHUNK)
                rootPiece[root] = pieceCount++;
            pieceOf[c] = rootPiece[root];
        }
        return pieceOf;
    }

}  // namespace bicameral::impact
