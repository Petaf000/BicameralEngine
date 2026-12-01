// voxel_object.cpp — O-3 の試作(T-1413): 形を置く・作る時の粗い塊・つながりで分ける・塊の値。
// 粗い塊は design-objects §1.2: 揺らした格子(物の種から決める)の一番近い種に振り分ける。同じ物は毎回同じ分かれ方。
#include "voxel_object.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace bicameral::impact {

    namespace rng = std::ranges;

    namespace {

        constexpr double ROCK_HEIGHT_RATIO = 0.7;  // 岩の高さ ÷ 幅(平たい岩)
        constexpr int ROCK_WAVES = 4;              // 形の揺らぎの数
        constexpr double ROCK_WAVE_AMPLITUDE = 0.06;

        // 岩の半径の揺らぎ(向きの関数。低い周波数の正弦の和)
        double RockRadiusScale(Vec3 direction, uint64_t seed) {
            double scale = 1.0;
            for (int wave = 0; wave < ROCK_WAVES; ++wave) {
                const uint64_t key = HashKey(seed, static_cast<uint64_t>(wave));
                const Vec3 axis = Normalize(
                    {Unit(Mix64(key)) - 0.5, Unit(Mix64(key + 1)) - 0.5, Unit(Mix64(key + 2)) - 0.5});
                const double frequency = 0.6 + 1.0 * Unit(Mix64(key + 3));
                const double phase = 2.0 * std::numbers::pi * Unit(Mix64(key + 4));
                scale += ROCK_WAVE_AMPLITUDE * std::sin(frequency * Dot(axis, direction) * std::numbers::pi + phase);
            }
            return scale;
        }

        // 3×3 の対称行列の固有ベクトル(Jacobi の回し)。matrix は xx yy zz xy xz yz。
        std::array<Vec3, 3> SymmetricEigenvectors(const std::array<double, 6>& matrix) {
            double a[3][3] = {{matrix[0], matrix[3], matrix[4]},
                              {matrix[3], matrix[1], matrix[5]},
                              {matrix[4], matrix[5], matrix[2]}};
            double v[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            for (int sweep = 0; sweep < 12; ++sweep) {
                for (int p = 0; p < 2; ++p) {
                    for (int q = p + 1; q < 3; ++q) {
                        if (std::abs(a[p][q]) < 1e-15)
                            continue;

                        const double theta = 0.5 * std::atan2(2.0 * a[p][q], a[q][q] - a[p][p]);
                        const double c = std::cos(theta);
                        const double s = std::sin(theta);
                        for (int k = 0; k < 3; ++k) {
                            const double akp = a[k][p];
                            const double akq = a[k][q];
                            a[k][p] = c * akp - s * akq;
                            a[k][q] = s * akp + c * akq;
                        }
                        for (int k = 0; k < 3; ++k) {
                            const double apk = a[p][k];
                            const double aqk = a[q][k];
                            a[p][k] = c * apk - s * aqk;
                            a[q][k] = s * apk + c * aqk;
                        }
                        for (int k = 0; k < 3; ++k) {
                            const double vkp = v[k][p];
                            const double vkq = v[k][q];
                            v[k][p] = c * vkp - s * vkq;
                            v[k][q] = s * vkp + c * vkq;
                        }
                    }
                }
            }
            return {Vec3{v[0][0], v[1][0], v[2][0]}, Vec3{v[0][1], v[1][1], v[2][1]}, Vec3{v[0][2], v[1][2], v[2][2]}};
        }

        // 塊ごとの和(1 回目の走査)
        struct ChunkSums {
            uint32_t count = 0;
            uint32_t exposed = 0;
            Vec3 sum;
            std::array<double, 6> squares{};  // xx yy zz xy xz yz
            Vec3 boundsMin{1e30, 1e30, 1e30};
            Vec3 boundsMax{-1e30, -1e30, -1e30};
        };

        void AccumulateVoxel(const VoxelObject& object, int x, int y, int z, ChunkSums& sums) {
            const Vec3 p = object.Center(x, y, z);
            sums.count += 1;
            sums.sum = sums.sum + p;
            sums.squares[0] += p.x * p.x;
            sums.squares[1] += p.y * p.y;
            sums.squares[2] += p.z * p.z;
            sums.squares[3] += p.x * p.y;
            sums.squares[4] += p.x * p.z;
            sums.squares[5] += p.y * p.z;

            const double half = object.voxelM * 0.5;
            sums.boundsMin = {std::min(sums.boundsMin.x, p.x - half), std::min(sums.boundsMin.y, p.y - half),
                              std::min(sums.boundsMin.z, p.z - half)};
            sums.boundsMax = {std::max(sums.boundsMax.x, p.x + half), std::max(sums.boundsMax.y, p.y + half),
                              std::max(sums.boundsMax.z, p.z + half)};

            for (const auto& step : NEIGHBOR_STEPS) {
                if (object.ChunkAt(x + step[0], y + step[1], z + step[2]) == NO_CHUNK)
                    sums.exposed += 1;
            }
        }

        // 和から重心・慣性・主軸を出す
        void FinishChunk(const ChunkSums& sums, Chunk& chunk) {
            chunk.voxelCount = sums.count;
            chunk.exposedFaces = sums.exposed;
            chunk.boundsMin = sums.boundsMin;
            chunk.boundsMax = sums.boundsMax;
            if (sums.count == 0)
                return;

            const double n = static_cast<double>(sums.count);
            const Vec3 c = sums.sum * (1.0 / n);
            chunk.centroid = c;

            // 散らばり(共分散)
            const std::array<double, 6> covariance = {sums.squares[0] / n - c.x * c.x, sums.squares[1] / n - c.y * c.y,
                                                      sums.squares[2] / n - c.z * c.z, sums.squares[3] / n - c.x * c.y,
                                                      sums.squares[4] / n - c.x * c.z, sums.squares[5] / n - c.y * c.z};
            const double trace = covariance[0] + covariance[1] + covariance[2];
            chunk.inertia = {n * (trace - covariance[0]), n * (trace - covariance[1]), n * (trace - covariance[2]),
                             -n * covariance[3],          -n * covariance[4],          -n * covariance[5]};
            chunk.axes = SymmetricEigenvectors(covariance);
        }

    }  // namespace

    void VoxelObject::Decode(size_t index, int& x, int& y, int& z) const {
        x = static_cast<int>(index % static_cast<size_t>(sizeX));
        const size_t rest = index / static_cast<size_t>(sizeX);
        y = static_cast<int>(rest % static_cast<size_t>(sizeY));
        z = static_cast<int>(rest / static_cast<size_t>(sizeY));
    }

    size_t VoxelObject::SolidCount() const {
        return static_cast<size_t>(rng::count_if(chunkOf, [](uint32_t chunk) { return chunk != NO_CHUNK; }));
    }

    size_t VoxelObject::AliveChunks() const {
        return static_cast<size_t>(rng::count_if(chunks, [](const Chunk& chunk) { return chunk.voxelCount > 0; }));
    }

    VoxelObject MakeRock(double radiusM, double voxelM, uint64_t seed) {
        VoxelObject object;
        object.name = "rock";
        object.voxelM = voxelM;
        const int width = static_cast<int>(std::ceil(2.0 * radiusM * (1.0 + 3.0 * ROCK_WAVE_AMPLITUDE) / voxelM)) + 2;
        const int height = static_cast<int>(std::ceil(width * ROCK_HEIGHT_RATIO)) + 2;
        object.sizeX = width;
        object.sizeY = width;
        object.sizeZ = height;
        object.chunkOf.assign(static_cast<size_t>(width) * width * height, NO_CHUNK);

        const Vec3 center = {width * voxelM * 0.5, width * voxelM * 0.5, height * voxelM * 0.5};
        for (int z = 0; z < height; ++z) {
            for (int y = 0; y < width; ++y) {
                for (int x = 0; x < width; ++x) {
                    const Vec3 d = object.Center(x, y, z) - center;
                    const Vec3 scaled = {d.x, d.y, d.z / ROCK_HEIGHT_RATIO};
                    const double distance = Length(scaled);
                    if (distance < radiusM * RockRadiusScale(Normalize(scaled), seed))
                        object.chunkOf[object.Index(x, y, z)] = 0;
                }
            }
        }
        return object;
    }

    VoxelObject MakeBox(const std::string& name, Vec3 sizeM, double voxelM) {
        VoxelObject object;
        object.name = name;
        object.voxelM = voxelM;
        object.sizeX = std::max(1, static_cast<int>(std::lround(sizeM.x / voxelM)));
        object.sizeY = std::max(1, static_cast<int>(std::lround(sizeM.y / voxelM)));
        object.sizeZ = std::max(1, static_cast<int>(std::lround(sizeM.z / voxelM)));
        object.chunkOf.assign(static_cast<size_t>(object.sizeX) * object.sizeY * object.sizeZ, 0);
        return object;
    }

    void SplitCoarse(VoxelObject& object, const Material& material, uint64_t objectSeed, Workspace& workspace) {
        const double cell = material.coarseChunkM;
        const Vec3 extent = object.Extent();
        const int cellsX = static_cast<int>(std::ceil(extent.x / cell));
        const int cellsY = static_cast<int>(std::ceil(extent.y / cell));
        const int cellsZ = static_cast<int>(std::ceil(extent.z / cell));
        auto seedOf = [&](int i, int j, int k) {
            const uint64_t key = HashKey(objectSeed, static_cast<uint64_t>((k * 4096 + j) * 4096 + i));
            return Vec3{(i + Unit(Mix64(key))) * cell, (j + Unit(Mix64(key + 1))) * cell,
                        (k + Unit(Mix64(key + 2))) * cell};
        };

        // --- 一番近い種(揺らした格子なので 3×3×3 の近所を見る)---
        std::vector<uint32_t> cellChunk(static_cast<size_t>(cellsX) * cellsY * cellsZ, NO_CHUNK);
        object.chunks.clear();
        std::vector<uint32_t> all;
        for (size_t index = 0; index < object.chunkOf.size(); ++index) {
            if (object.chunkOf[index] == NO_CHUNK)
                continue;

            int x = 0;
            int y = 0;
            int z = 0;
            object.Decode(index, x, y, z);
            const Vec3 p = object.Center(x, y, z);
            const int ci = static_cast<int>(p.x / cell);
            const int cj = static_cast<int>(p.y / cell);
            const int ck = static_cast<int>(p.z / cell);
            double best = std::numeric_limits<double>::max();
            int bestI = 0;
            int bestJ = 0;
            int bestK = 0;
            for (int k = std::max(0, ck - 1); k <= std::min(cellsZ - 1, ck + 1); ++k) {
                for (int j = std::max(0, cj - 1); j <= std::min(cellsY - 1, cj + 1); ++j) {
                    for (int i = std::max(0, ci - 1); i <= std::min(cellsX - 1, ci + 1); ++i) {
                        const Vec3 d = seedOf(i, j, k) - p;
                        if (Dot(d, d) < best) {
                            best = Dot(d, d);
                            bestI = i;
                            bestJ = j;
                            bestK = k;
                        }
                    }
                }
            }

            const size_t cellIndex = (static_cast<size_t>(bestK) * cellsY + bestJ) * cellsX + bestI;
            if (cellChunk[cellIndex] == NO_CHUNK) {
                cellChunk[cellIndex] = static_cast<uint32_t>(object.chunks.size());
                object.chunks.push_back(Chunk{.seed = seedOf(bestI, bestJ, bestK)});
            }
            object.chunkOf[index] = cellChunk[cellIndex];
            all.push_back(static_cast<uint32_t>(index));
        }

        // --- つながっていない所を分ける(凹んだ岩で 1 つの種が離れた 2 か所を取る時)---
        SplitDisconnected(object, all, 0, workspace);
        std::vector<uint32_t> chunkIds(object.chunks.size());
        for (size_t i = 0; i < chunkIds.size(); ++i)
            chunkIds[i] = static_cast<uint32_t>(i);
        UpdateChunkInfo(object, all, chunkIds);
    }

    std::vector<uint32_t> SplitDisconnected(VoxelObject& object, const std::vector<uint32_t>& voxels,
                                            uint32_t firstNewChunk, Workspace& workspace) {
        if (workspace.visitStamp.size() != object.chunkOf.size()) {
            workspace.visitStamp.assign(object.chunkOf.size(), 0);
            workspace.stamp = 0;
        }
        workspace.stamp += 1;
        const uint32_t stamp = workspace.stamp;

        std::vector<uint8_t> claimed(object.chunks.size(), 0);
        std::vector<uint32_t> created;
        for (const uint32_t start : voxels) {
            if (workspace.visitStamp[start] == stamp)
                continue;

            // 同じ番号の最初のつながりは番号を残し、2 つ目からは新しい塊にする
            const uint32_t label = object.chunkOf[start];
            uint32_t target = label;
            if (claimed[label] != 0) {
                target = static_cast<uint32_t>(object.chunks.size());
                const uint32_t origin = label < firstNewChunk ? label : object.chunks[label].origin;
                object.chunks.push_back(Chunk{.seed = object.chunks[label].seed, .origin = origin});
                claimed.push_back(1);
                created.push_back(target);
            }
            claimed[label] = 1;

            // --- 6 近傍の幅優先 ---
            workspace.queue.clear();
            workspace.queue.push_back(start);
            workspace.visitStamp[start] = stamp;
            for (size_t head = 0; head < workspace.queue.size(); ++head) {
                const uint32_t index = workspace.queue[head];
                object.chunkOf[index] = target;
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                for (const auto& step : NEIGHBOR_STEPS) {
                    const int nx = x + step[0];
                    const int ny = y + step[1];
                    const int nz = z + step[2];
                    if (!object.InRange(nx, ny, nz))
                        continue;

                    const auto neighbor = static_cast<uint32_t>(object.Index(nx, ny, nz));
                    if (workspace.visitStamp[neighbor] == stamp || object.chunkOf[neighbor] != label)
                        continue;

                    workspace.visitStamp[neighbor] = stamp;
                    workspace.queue.push_back(neighbor);
                }
            }
        }
        return created;
    }

    void UpdateChunkInfo(VoxelObject& object, const std::vector<uint32_t>& voxels,
                         const std::vector<uint32_t>& chunkIds) {
        std::vector<int32_t> slot(object.chunks.size(), -1);
        for (size_t i = 0; i < chunkIds.size(); ++i)
            slot[chunkIds[i]] = static_cast<int32_t>(i);

        // --- 1 回目: 和 ---
        std::vector<ChunkSums> sums(chunkIds.size());
        for (const uint32_t index : voxels) {
            const uint32_t chunk = object.chunkOf[index];
            if (chunk == NO_CHUNK || slot[chunk] < 0)
                continue;

            int x = 0;
            int y = 0;
            int z = 0;
            object.Decode(index, x, y, z);
            AccumulateVoxel(object, x, y, z, sums[static_cast<size_t>(slot[chunk])]);
        }
        for (size_t i = 0; i < chunkIds.size(); ++i)
            FinishChunk(sums[i], object.chunks[chunkIds[i]]);

        // --- 2 回目: 主軸に沿った箱の大きさ ---
        std::vector<std::array<double, 3>> reach(chunkIds.size(), {0, 0, 0});
        for (const uint32_t index : voxels) {
            const uint32_t chunk = object.chunkOf[index];
            if (chunk == NO_CHUNK || slot[chunk] < 0)
                continue;

            int x = 0;
            int y = 0;
            int z = 0;
            object.Decode(index, x, y, z);
            const Chunk& info = object.chunks[chunk];
            const Vec3 d = object.Center(x, y, z) - info.centroid;
            auto& r = reach[static_cast<size_t>(slot[chunk])];
            for (int axis = 0; axis < 3; ++axis)
                r[static_cast<size_t>(axis)] = std::max(r[static_cast<size_t>(axis)],
                                                        std::abs(Dot(d, info.axes[static_cast<size_t>(axis)])));
        }
        const double half = object.voxelM * 0.5;
        for (size_t i = 0; i < chunkIds.size(); ++i)
            object.chunks[chunkIds[i]].halfExtents = {reach[i][0] + half, reach[i][1] + half, reach[i][2] + half};
    }

}  // namespace bicameral::impact
