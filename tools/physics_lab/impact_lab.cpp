// impact_lab.cpp — 物の列 O-5a の CPU の手本(T-1491・design-objects §2・§7 の O-5)。physics_lab --impact で走らせる。
// 板(2 m × 1 m × 0.1 m・石・形のボクセル 2.5 cm)を 1 m 上から岩に落とし、当たったティックに impact_split(O-3)で分け直して、
// 切れていないつなぎ目は硬いジョイント・切れた所は別の塊として AVBD(double)に入れる。
// 測るもの: ① 割れた直後に弾けないか(力学的エネルギーの超過)② 欠片が積もって 2 s 以内に全部スリープし、再ウェイクしないか
//           ③ D-732: 小さい欠片を寄せる上限で塊の数・止まり方がどう変わるか ④ D-727: 割れを 1〜2 ティック遅らせた時の差 ⑤ 2 回流して同じか。
// 手本の簡単化(捨てる試作): 落ちる間の板は 1 つの箱で走らせ(1 回目)、当たったティックの頭の板の状態から欠片の場面を作り直す(2 回目)。
// 塊の当たりは主軸の箱(OBB・重心が中心)、慣性は箱の式。試験の場面で、ゲームの中身ではない(D-006)。
// T-1503: --fix convex / convexpc で、塊の当たりをボクセルの角の凸包(頂点 ≤ 32。convex_collision)にする。剛体の姿勢・慣性は fit の箱のまま。
#include "impact_lab.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "avbd_solver.h"
#include "core/aliases.h"
#include "core/log.h"
#include "impact_split.h"
#include "sim/physics_scene.h"
#include "voxel_object.h"

namespace bicameral::lab {

    namespace {

        namespace imp = bicameral::impact;

        constexpr double METER = 1 << 20;
        constexpr double ROTATION_ONE = 1 << 30;
        constexpr int TICKS_PER_SECOND = 60;
        constexpr int RUN_TICKS = 10 * TICKS_PER_SECOND;  // 割れた後に走らせるティック
        constexpr int POP_WINDOW = 30;                    // 割れた直後に弾けを見るティック
        constexpr int SETTLE_LIMIT = 120;                 // 止まってから全部スリープするまでの上限(2 s)
        constexpr double VOXEL_M = 0.025;
        constexpr double DENSITY = 2600;  // 石(kg/m³)
        constexpr double DROP_M = 1.0;
        constexpr double ROCK_HALF = 0.3;
        constexpr double ROCK_X = 0.3;  // 岩を板の真ん中から少しずらす(板が傾いて落ちる)
        constexpr double ROCK_Z = 0.1;
        constexpr int GROUND = 0;
        constexpr int ROCK = 1;
        constexpr int FIRST_CHUNK = 2;

        // 塊の当たりの形(T-1503): 箱 / 塊ごとの凸包 / 寄せた塊は寄せる前の塊ごとの凸のまとまり
        enum class ConvexMode { Box, Hull, Pieces };
        // 凸包の点: ボクセルの角 / ボクセルの中心の凸包をボクセルの半分で丸める(隣の塊の芯どうしは重ならない)
        enum class HullPoints { Corners, RoundedCenters };
        constexpr int MAX_HULL_VERTICES = 32;

        struct ImpactOptions {
            double eta = 0.01;   // もろさ η: 割るのに使うエネルギー = η × 失った力学的エネルギー(未確認の値)
            double meanM = 0.1;  // 物質の欠片の平均の大きさ(D-732。これより小さい塊を寄せる)
            int cap = 8;         // 寄せた後に残してよい小さい塊の数(D-732 の上限。-1 = 寄せない)
            int delay = 0;       // 割れを当たったティックから何ティック遅らせるか(D-727)
            double sleepSpeed = 0.02;
            int sleepTicks = 30;

            // --- 解きの値(T-1504。0 以下なら SolverParameters の既定)---
            int iterations = 0;
            int substeps = 0;
            double marginM = -1;  // 先読みの余裕(collisionMargin)

            // --- 反復を増やすと発散する調べ(T-1505)---
            // 物の連立を毎反復で組み立て直して分解する(objectFactorOnce = false)。仮の既定(T-1505・ADR-0586 Proposed):
            // 固めた左辺は反復の間に増える接触・ジョイントの硬さと合わず、反復 20 で発散した。`--refactor-every 0` で前の形
            bool refactorEvery = true;
            double refactorThreshold = 0;  // 毎反復で組み立て、変わりがこれより小さければ前の分解を使う(T-1437)
            double betaPerKilogram = -1;   // 硬さの増え方 β(負なら既定)
            double refactorRatio = -1;     // objectRefactorPenaltyRatio(負なら既定)
            bool freezePenalty = false;    // objectFreezePenalty(T-1505 の案 B)
            bool deferPenalty = false;     // objectDeferPenalty(T-1505 の案 B2。freezePenalty を付ける)
            int objectSolveEvery = 1;      // 物の連立を k 反復に 1 回(T-1492)
            bool objectJacobi = false;     // 物の連立と色の解きを前の反復の値で(T-1522)
            int traceFromTick = -1;        // 欠片の場面のこのティックから反復ごとに記録する
            int traceToTick = -1;
            int onlyScene = -1;  // 7 場面のうちこの番号(0〜6)だけ流す(-1 = 全部)
            int speedEvery =
                0;  // 0 より大きければ、このティックごとに最大の速さ・力学的エネルギー・ウェイク中の塊を記録する

            // --- 割れた直後の重なりの直し(T-1491b)---
            bool allowOverlap = false;  // (1) 置いた時の重なりを初めの誤差 C0 として持つ(押し出さずにゆっくり直す)
            bool fitBoxes = false;  // (2) 塊の箱をボクセルに合わせて縮める(中心をずらす・AABB の方が小さければそちら)
            bool insideObject =
                false;  // (3) 1 つの欠片(物)の中の塊どうしは接触を取らない(硬いジョイントで形が決まっている)

            // --- 凸の当たり(T-1503)---
            ConvexMode convex = ConvexMode::Box;
            HullPoints hullPoints = HullPoints::Corners;
        };

        // 板の状態(1 回目の走りのティックの頭)
        struct PlateState {
            LabBody body;
            double energy = 0;
        };

        struct ImpactResult {
            int impactTick = -1;
            double lostEnergyJ = 0;
            double splitEnergyJ = 0;
            double impactSpeed = 0;
            uint32_t chunksAfterSplit = 0;
            uint32_t smallBefore = 0;
            uint32_t chunksAfterMerge = 0;
            uint32_t smallAfter = 0;
            uint32_t pieces = 0;
            uint32_t largestPiece = 0;  // 1 つの欠片の塊の数(Q216: 64 を超えたら切る形の確かめ)
            int joints = 0;
            double energyExcessJ = 0;  // 割れた直後 POP_WINDOW の力学的エネルギーの超過(割れた時の値から)
            double maxPenetrationM = 0;
            double maxExcessPenetrationM = 0;  // 許した初めの食い込みを超えた分(T-1491b)
            int allowedPairs = 0;
            std::string deepest;  // 一番深い食い込みの組(調べる用)
            double maxKick = 0;
            int settleTick = -1;     // 最後に maxSpeed が閾値以上だったティック + 1(割れてからの数え)
            int allAsleepTick = -1;  // 全部スリープしたティック(割れてからの数え)
            int rewoken = 0;         // 全部スリープした後にウェイクした塊の延べ数
            double microsecondsPerTick = 0;
            uint64_t hash = 0;

            // --- 凸の当たり(T-1503)---
            int hulls = 0;
            int maxHullVertices = 0;
            double initialPenetrationM = 0;  // 置いた直後(割れて最初のティック)の食い込み
            double laterPenetrationM = 0;    // POP_WINDOW の後の食い込みの最大(積もった欠片の重なり)
            int endAwake = 0;                // 最後のティックにウェイクしている塊の数
            std::string lastMover;           // 最後に閾値を超えて動いていた塊(T-1504。止まるまでが長い理由を見る)
            double endSpeed = 0;             // 最後のティックの最大の速さ
            double hullBuildMs = 0;
        };

        // --- 座標: 物の中(impact_split。z が厚さ)→ 世界の板の局所(y が上)。x 軸の回りに −90° の回転 ---
        Vec3 FromObject(imp::Vec3 v) {
            return {v.x, v.z, -v.y};
        }

        imp::Vec3 ToObject(Vec3 v) {
            return {v.x, -v.z, v.y};
        }

        Quat QuatFromMatrix(const Mat3& m) {
            const double trace = m.row[0].x + m.row[1].y + m.row[2].z;
            Quat q;
            if (trace > 0) {
                const double s = std::sqrt(trace + 1) * 2;
                q = {(m.row[2].y - m.row[1].z) / s, (m.row[0].z - m.row[2].x) / s, (m.row[1].x - m.row[0].y) / s,
                     s / 4};
            } else if (m.row[0].x > m.row[1].y && m.row[0].x > m.row[2].z) {
                const double s = std::sqrt(1 + m.row[0].x - m.row[1].y - m.row[2].z) * 2;
                q = {s / 4, (m.row[0].y + m.row[1].x) / s, (m.row[0].z + m.row[2].x) / s,
                     (m.row[2].y - m.row[1].z) / s};
            } else if (m.row[1].y > m.row[2].z) {
                const double s = std::sqrt(1 + m.row[1].y - m.row[0].x - m.row[2].z) * 2;
                q = {(m.row[0].y + m.row[1].x) / s, s / 4, (m.row[1].z + m.row[2].y) / s,
                     (m.row[0].z - m.row[2].x) / s};
            } else {
                const double s = std::sqrt(1 + m.row[2].z - m.row[0].x - m.row[1].y) * 2;
                q = {(m.row[0].z + m.row[2].x) / s, (m.row[1].z + m.row[2].y) / s, s / 4,
                     (m.row[1].x - m.row[0].y) / s};
            }

            return Normalize(q);
        }

        sim::PhysicsSceneBody SceneBody(Vec3 halfExtent, double massKg, Vec3 position, Quat rotation) {
            sim::PhysicsSceneBody body;
            body.halfExtent = {std::llround(halfExtent.x * METER), std::llround(halfExtent.y * METER),
                               std::llround(halfExtent.z * METER)};
            body.massMilligrams = (uint64_t)std::llround(massKg * 1e6);
            body.position = {std::llround(position.x * METER), std::llround(position.y * METER),
                             std::llround(position.z * METER)};
            body.rotation = {
                (int32_t)std::lround(rotation.x * ROTATION_ONE), (int32_t)std::lround(rotation.y * ROTATION_ONE),
                (int32_t)std::lround(rotation.z * ROTATION_ONE), (int32_t)std::lround(rotation.w * ROTATION_ONE)};
            return body;
        }

        // 地面と岩(動かない)
        sim::PhysicsScene BaseScene() {
            sim::PhysicsScene scene;
            scene.name = "impact";
            scene.bodies.push_back(SceneBody({10, 0.5, 10}, 0, {0, -0.5, 0}, {}));
            scene.bodies.push_back(SceneBody({ROCK_HALF, ROCK_HALF, ROCK_HALF}, 0, {ROCK_X, ROCK_HALF, ROCK_Z}, {}));
            return scene;
        }

        SolverParameters Parameters(const ImpactOptions& options) {
            SolverParameters parameters;
            parameters.objectDirectSolve = true;  // 欠片の中の硬いジョイントは物ごとに直接解く(T-1412)
            parameters.sleep = true;
            parameters.sleepSpeed = options.sleepSpeed;
            parameters.sleepTicks = options.sleepTicks;
            parameters.skipContactsInsideObject = options.insideObject;
            if (options.iterations > 0)
                parameters.iterations = options.iterations;

            if (options.substeps > 0)
                parameters.substeps = options.substeps;

            if (options.marginM >= 0)
                parameters.collisionMargin = options.marginM;

            if (options.refactorEvery || options.refactorThreshold > 0)
                parameters.objectFactorOnce = false;

            parameters.objectRefactorThreshold = options.refactorThreshold;
            if (options.refactorRatio >= 0)
                parameters.objectRefactorPenaltyRatio = options.refactorRatio;

            parameters.objectFreezePenalty = parameters.objectFreezePenalty || options.freezePenalty ||
                                             options.deferPenalty;
            parameters.objectDeferPenalty = parameters.objectDeferPenalty || options.deferPenalty;
            parameters.objectSolveEvery = options.objectSolveEvery;
            parameters.objectJacobi = options.objectJacobi;

            if (options.betaPerKilogram >= 0)
                parameters.betaPerKilogram = options.betaPerKilogram;

            parameters.traceFromTick = options.traceFromTick;
            parameters.traceToTick = options.traceToTick;
            return parameters;
        }

        // --- 1 回目: 板を 1 つの箱で落とし、岩に当たったティックとその前後の状態を取る ---
        std::vector<PlateState> DropPlate(const imp::VoxelObject& object, int& impactTick) {
            sim::PhysicsScene scene = BaseScene();
            const Vec3 half = FromObject(object.Extent() * 0.5);
            const Vec3 halfAbs{std::abs(half.x), std::abs(half.y), std::abs(half.z)};
            const double mass = (double)object.SolidCount() * DENSITY * std::pow(object.voxelM, 3);
            scene.bodies.push_back(SceneBody(halfAbs, mass, {0, 2 * ROCK_HALF + halfAbs.y + DROP_M, 0}, {}));

            SolverParameters parameters;
            AvbdSolver solver(scene, parameters);
            std::vector<PlateState> states;
            impactTick = -1;
            for (int tick = 0; tick < 2 * TICKS_PER_SECOND; ++tick) {
                const LabBody& plate = solver.Bodies()[FIRST_CHUNK];
                states.push_back({plate, MechanicalEnergy(plate, parameters.gravity)});
                solver.Step();

                const bool touching = solver.Manifolds().contains({ROCK, FIRST_CHUNK}) &&
                                      solver.Manifolds().at({ROCK, FIRST_CHUNK}).count > 0;
                if (impactTick < 0 && touching)
                    impactTick = tick;

                if (impactTick >= 0 && tick >= impactTick + 3)
                    break;
            }

            return states;
        }

        // --- D-732: 小さい塊(平均の大きさ³ 未満)が上限を超える間、一番小さい塊を一番広く接する隣へ寄せる ---
        void MergeJoint(std::vector<imp::Joint>& joints, uint32_t from, uint32_t into) {
            std::map<uint64_t, imp::Joint> merged;
            for (imp::Joint joint : joints) {
                if (joint.chunkA == from)
                    joint.chunkA = into;

                if (joint.chunkB == from)
                    joint.chunkB = into;

                if (joint.chunkA == joint.chunkB)
                    continue;

                if (joint.chunkA > joint.chunkB)
                    std::swap(joint.chunkA, joint.chunkB);

                const uint64_t key = imp::PairKey(joint.chunkA, joint.chunkB);
                auto found = merged.find(key);
                if (found == merged.end()) {
                    merged.emplace(key, joint);
                    continue;
                }

                imp::Joint& target = found->second;
                const double total = target.areaM2 + joint.areaM2;
                target.centroidM = (target.centroidM * target.areaM2 + joint.centroidM * joint.areaM2) * (1 / total);
                target.areaM2 = total;
                target.faceCount += joint.faceCount;
                target.cut = target.cut && joint.cut;  // どこか 1 つでもつながっていれば 1 つの欠片
            }

            joints.clear();
            for (const auto& [key, joint] : merged)
                joints.push_back(joint);
        }

        uint32_t CountSmall(const imp::VoxelObject& object, uint32_t smallVoxels) {
            return (uint32_t)rng::count_if(object.chunks, [&](const imp::Chunk& chunk) {
                return chunk.voxelCount > 0 && chunk.voxelCount < smallVoxels;
            });
        }

        void MergeSmallChunks(imp::VoxelObject& object, std::vector<imp::Joint>& joints, const ImpactOptions& options,
                              ImpactResult& result) {
            const uint32_t smallVoxels = (uint32_t)std::ceil(std::pow(options.meanM / object.voxelM, 3));
            result.smallBefore = CountSmall(object, smallVoxels);
            if (options.cap < 0)
                return;

            std::vector<uint32_t> touched;
            std::vector<char> isolated(object.chunks.size(), 0);  // 隣の無い塊(寄せられない。数えから外す)
            const auto countMergeable = [&] {
                uint32_t count = 0;
                for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                    const imp::Chunk& chunk = object.chunks[i];
                    if (!isolated[i] && chunk.voxelCount > 0 && chunk.voxelCount < smallVoxels)
                        ++count;
                }

                return count;
            };

            while (countMergeable() > (uint32_t)options.cap) {
                // 一番小さい塊(同じなら番号の小さい方)
                uint32_t from = imp::NO_CHUNK;
                for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                    const imp::Chunk& chunk = object.chunks[i];
                    if (isolated[i] || chunk.voxelCount == 0 || chunk.voxelCount >= smallVoxels)
                        continue;

                    if (from == imp::NO_CHUNK || chunk.voxelCount < object.chunks[from].voxelCount)
                        from = i;
                }

                // 寄せる先: 切れていないつなぎ目の隣を先に、その中で面の数が一番多い所
                uint32_t into = imp::NO_CHUNK;
                std::pair<int, uint32_t> best{-1, 0};
                for (const imp::Joint& joint : joints) {
                    if (joint.chunkA != from && joint.chunkB != from)
                        continue;

                    const std::pair<int, uint32_t> score{joint.cut ? 0 : 1, joint.faceCount};
                    if (score > best) {
                        best = score;
                        into = joint.chunkA == from ? joint.chunkB : joint.chunkA;
                    }
                }

                if (into == imp::NO_CHUNK) {
                    isolated[from] = 1;
                    continue;
                }

                for (uint32_t& owner : object.chunkOf) {
                    if (owner == from)
                        owner = into;
                }

                object.chunks[into].voxelCount += object.chunks[from].voxelCount;
                object.chunks[from].voxelCount = 0;
                MergeJoint(joints, from, into);
                touched.push_back(into);
            }

            std::vector<uint32_t> voxels;
            for (uint32_t i = 0; i < object.chunkOf.size(); ++i) {
                if (object.chunkOf[i] != imp::NO_CHUNK)
                    voxels.push_back(i);
            }

            rng::sort(touched);
            touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
            imp::UpdateChunkInfo(object, voxels, touched);
        }

        // --- 2 回目: 分け直した塊を板の状態から世界に置き、切れていないつなぎ目を硬いジョイントにする ---
        struct FragmentScene {
            sim::PhysicsScene scene;
            std::vector<uint32_t> chunkOfBody;
            std::vector<Vec3> velocity;
            std::vector<Vec3> angularVelocity;
            std::vector<Mat3> axes;            // 塊の局所 → 板の局所(列が局所の軸。凸包を局所へ移す。T-1503)
            std::vector<imp::Vec3> boxCenter;  // 塊の剛体の原点(物の中の座標)
            std::vector<Vec3> position;        // 塊の剛体の世界の位置・向き(エンジンの場面のジョイントの留め点。T-1592)
            std::vector<Quat> rotation;
        };

        // 塊の当たりの箱(物の中の座標)
        struct ChunkBox {
            imp::Vec3 center;
            std::array<imp::Vec3, 3> axes{};
            imp::Vec3 half;
        };

        // (2) ボクセルに合わせた箱: 主軸の向きの最小・最大(ボクセルの立方体の射影)で中心をずらした箱と、
        // 物の軸に沿った箱(AABB)のうち、体積の小さい方。fit でなければ今まで通り(重心が中心の対称な箱)
        std::vector<ChunkBox> FitBoxes(const imp::VoxelObject& object, bool fit) {
            std::vector<ChunkBox> boxes(object.chunks.size());
            for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                const imp::Chunk& chunk = object.chunks[i];
                boxes[i] = {chunk.centroid, chunk.axes, chunk.halfExtents};
            }

            if (!fit)
                return boxes;

            constexpr double BIG = 1e30;
            const std::array<imp::Vec3, 3> worldAxes{imp::Vec3{1, 0, 0}, imp::Vec3{0, 1, 0}, imp::Vec3{0, 0, 1}};
            std::vector<std::array<double, 6>> principal(object.chunks.size(), {BIG, BIG, BIG, -BIG, -BIG, -BIG});
            std::vector<std::array<double, 6>> aligned = principal;
            const double voxelHalf = object.voxelM * 0.5;
            for (size_t index = 0; index < object.chunkOf.size(); ++index) {
                const uint32_t owner = object.chunkOf[index];
                if (owner == imp::NO_CHUNK)
                    continue;

                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const imp::Vec3 point = object.Center(x, y, z);
                const imp::Chunk& chunk = object.chunks[owner];
                for (int k = 0; k < 3; ++k) {
                    const imp::Vec3 axis = chunk.axes[(size_t)k];
                    const double along = imp::Dot(point - chunk.centroid, axis);
                    const double reach = voxelHalf * (std::abs(axis.x) + std::abs(axis.y) + std::abs(axis.z));
                    auto& p = principal[owner];
                    p[(size_t)k] = std::min(p[(size_t)k], along - reach);
                    p[(size_t)k + 3] = std::max(p[(size_t)k + 3], along + reach);

                    const double coordinate = imp::Dot(point, worldAxes[(size_t)k]);
                    auto& a = aligned[owner];
                    a[(size_t)k] = std::min(a[(size_t)k], coordinate - voxelHalf);
                    a[(size_t)k + 3] = std::max(a[(size_t)k + 3], coordinate + voxelHalf);
                }
            }

            for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                const imp::Chunk& chunk = object.chunks[i];
                if (chunk.voxelCount == 0)
                    continue;

                const auto& p = principal[i];
                const auto& a = aligned[i];
                const double principalVolume = (p[3] - p[0]) * (p[4] - p[1]) * (p[5] - p[2]);
                const double alignedVolume = (a[3] - a[0]) * (a[4] - a[1]) * (a[5] - a[2]);
                if (alignedVolume < principalVolume) {
                    boxes[i] = {{(a[0] + a[3]) / 2, (a[1] + a[4]) / 2, (a[2] + a[5]) / 2},
                                worldAxes,
                                {(a[3] - a[0]) / 2, (a[4] - a[1]) / 2, (a[5] - a[2]) / 2}};
                    continue;
                }

                imp::Vec3 center = chunk.centroid;
                for (int k = 0; k < 3; ++k)
                    center = center + chunk.axes[(size_t)k] * ((p[(size_t)k] + p[(size_t)k + 3]) / 2);

                boxes[i] = {center, chunk.axes, {(p[3] - p[0]) / 2, (p[4] - p[1]) / 2, (p[5] - p[2]) / 2}};
            }

            return boxes;
        }

        // 簡単化: 剛体の重心を箱の中心に置く(fit の時は重心から少しずれる。本物は §1.2 の塊の欄で重心と形を分けて持つ)
        FragmentScene PlaceChunks(const imp::VoxelObject& object, const std::vector<ChunkBox>& boxes,
                                  const LabBody& plate) {
            FragmentScene fragments{.scene = BaseScene()};
            const imp::Vec3 center = object.Extent() * 0.5;
            const Mat3 plateRotation = RotationMatrix(plate.rotation);
            const double voxelMass = DENSITY * std::pow(object.voxelM, 3);
            for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                const imp::Chunk& chunk = object.chunks[i];
                if (chunk.voxelCount == 0)
                    continue;

                // 主軸(列)を板の局所へ。右手系でなければ 3 本目を裏返す
                const ChunkBox& box = boxes[i];
                std::array<Vec3, 3> axes{FromObject(box.axes[0]), FromObject(box.axes[1]), FromObject(box.axes[2])};
                if (Dot(Cross(axes[0], axes[1]), axes[2]) < 0)
                    axes[2] = -axes[2];

                const Mat3 local{{Vec3{axes[0].x, axes[1].x, axes[2].x}, Vec3{axes[0].y, axes[1].y, axes[2].y},
                                  Vec3{axes[0].z, axes[1].z, axes[2].z}}};
                const Quat rotation = Normalize(plate.rotation * QuatFromMatrix(local));
                const Vec3 offset = plateRotation * FromObject(box.center - center);
                const Vec3 half{box.half.x, box.half.y, box.half.z};
                fragments.scene.bodies.push_back(
                    SceneBody(half, chunk.voxelCount * voxelMass, plate.position + offset, rotation));
                fragments.chunkOfBody.push_back(i);
                fragments.velocity.push_back(plate.velocity + Cross(plate.angularVelocity, offset));
                fragments.angularVelocity.push_back(plate.angularVelocity);
                fragments.axes.push_back(local);
                fragments.boxCenter.push_back(box.center);
                fragments.position.push_back(plate.position + offset);
                fragments.rotation.push_back(rotation);
            }

            return fragments;
        }

        int AddJoints(AvbdSolver& solver, const FragmentScene& fragments, const std::vector<imp::Joint>& joints,
                      const imp::VoxelObject& object, const LabBody& plate) {
            std::vector<int> bodyOfChunk(object.chunks.size(), -1);
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b)
                bodyOfChunk[fragments.chunkOfBody[b]] = FIRST_CHUNK + (int)b;

            const imp::Vec3 center = object.Extent() * 0.5;
            const Mat3 plateRotation = RotationMatrix(plate.rotation);
            int count = 0;
            for (const imp::Joint& source : joints) {
                const int a = bodyOfChunk[source.chunkA];
                const int b = bodyOfChunk[source.chunkB];
                if (source.cut || a < 0 || b < 0)
                    continue;

                const LabBody& bodyA = solver.Bodies()[a];
                const LabBody& bodyB = solver.Bodies()[b];
                const Vec3 anchor = plate.position + plateRotation * FromObject(source.centroidM - center);
                Joint joint{.bodyA = a, .bodyB = b};
                joint.localA = Transpose(RotationMatrix(bodyA.rotation)) * (anchor - bodyA.position);
                joint.localB = Transpose(RotationMatrix(bodyB.rotation)) * (anchor - bodyB.position);
                joint.stiffness.fill(HARD_STIFFNESS);
                joint.area = source.areaM2;
                solver.AddJoint(joint);
                ++count;
            }

            return count;
        }

        // --- T-1503: 塊の当たりを凸包にする(地面と岩は箱の凸)。Pieces なら寄せる前の塊(splitChunkOf)ごとに凸を分ける ---
        void SetConvexShapes(AvbdSolver& solver, const FragmentScene& fragments, const imp::VoxelObject& object,
                             const std::vector<uint32_t>& splitChunkOf, ConvexMode mode, HullPoints hullPoints,
                             ImpactResult& result) {
            const auto start = chr::steady_clock::now();
            for (int body = 0; body < FIRST_CHUNK; ++body) {
                const ConvexHull box = BoxHull(solver.Bodies()[body].halfExtent);
                solver.SetConvexShape(body, std::make_shared<const ConvexCompound>(ConvexCompound{box}));
            }

            // 塊ごと・凸ごとのボクセルの角(格子の点)
            std::vector<int> bodyOfChunk(object.chunks.size(), -1);
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b)
                bodyOfChunk[fragments.chunkOfBody[b]] = (int)b;

            std::vector<std::map<uint32_t, std::vector<LatticePoint>>> corners(fragments.chunkOfBody.size());
            auto centers = corners;
            for (size_t index = 0; index < object.chunkOf.size(); ++index) {
                const uint32_t owner = object.chunkOf[index];
                if (owner == imp::NO_CHUNK || bodyOfChunk[owner] < 0)
                    continue;

                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                const uint32_t piece = mode == ConvexMode::Pieces ? splitChunkOf[index] : owner;
                // 格子は ボクセルの半分 刻み(角 = 2x、中心 = 2x + 1)
                centers[(size_t)bodyOfChunk[owner]][piece].push_back({2 * x + 1, 2 * y + 1, 2 * z + 1});
                auto& list = corners[(size_t)bodyOfChunk[owner]][piece];

                for (int corner = 0; corner < 8; ++corner)
                    list.push_back({2 * (x + (corner & 1)), 2 * (y + (corner >> 1 & 1)), 2 * (z + (corner >> 2 & 1))});
            }

            for (size_t b = 0; b < corners.size(); ++b) {
                const Mat3 toLocal = Transpose(fragments.axes[b]);
                const imp::Vec3 origin = fragments.boxCenter[b];
                const auto local = [&](const LatticePoint& p) {
                    const double step = object.voxelM / 2;
                    const imp::Vec3 point{(double)p[0] * step, (double)p[1] * step, (double)p[2] * step};
                    return toLocal * FromObject(point - origin);
                };

                ConvexCompound compound;
                for (auto& [piece, points] : corners[b]) {
                    rng::sort(points);
                    points.erase(std::unique(points.begin(), points.end()), points.end());
                    // 丸め: 中心の凸包が立体にならない(1〜2 列の細い塊)時は角の凸包に戻す
                    ConvexHull rounded;
                    if (hullPoints == HullPoints::RoundedCenters)
                        rounded = BuildLatticeHull(centers[b][piece], MAX_HULL_VERTICES, local);

                    if (rounded.faces.size() >= 4) {
                        rounded.rounding = object.voxelM / 2;
                        rounded.radius += object.voxelM / 2;
                        compound.push_back(std::move(rounded));
                    } else {
                        compound.push_back(BuildLatticeHull(points, MAX_HULL_VERTICES, local));
                    }

                    result.maxHullVertices = std::max(result.maxHullVertices, (int)compound.back().vertices.size());
                }

                result.hulls += (int)compound.size();
                solver.SetConvexShape(FIRST_CHUNK + (int)b,
                                      std::make_shared<const ConvexCompound>(std::move(compound)));
            }

            result.hullBuildMs = (double)chr::duration_cast<chr::microseconds>(chr::steady_clock::now() - start)
                                     .count() /
                                 1000;
        }

        uint64_t HashBodies(const std::vector<LabBody>& bodies) {
            uint64_t hash = 1469598103934665603ull;
            for (const LabBody& body : bodies) {
                for (const double value : {body.position.x, body.position.y, body.position.z, body.rotation.x,
                                           body.rotation.y, body.rotation.z, body.rotation.w}) {
                    uint64_t bits = 0;
                    std::memcpy(&bits, &value, sizeof(bits));
                    hash = (hash ^ bits) * 1099511628211ull;
                }
            }

            return hash;
        }

        // 一番速い塊: 番号・欠片・重心の速さ・回る速さ × 外接球の半径・高さ(T-1504)
        std::string DescribeFastest(const std::vector<LabBody>& bodies, const std::vector<uint32_t>& pieceOfBody) {
            int fastest = -1;
            double best = -1;
            for (size_t i = 0; i < bodies.size(); ++i) {
                const LabBody& body = bodies[i];
                const double speed = Length(body.velocity) + Length(body.angularVelocity) * Length(body.halfExtent);
                if (body.IsAwake() && speed > best) {
                    best = speed;
                    fastest = (int)i;
                }
            }

            if (fastest < 0)
                return "-";

            const LabBody& body = bodies[(size_t)fastest];
            return std::format("{}(欠片 {})・{:.3f} m/s・回り {:.3f} m/s・y {:.3f} m", fastest,
                               pieceOfBody[(size_t)fastest], Length(body.velocity),
                               Length(body.angularVelocity) * Length(body.halfExtent), body.position.y);
        }

        // 割れた後を走らせて測る
        void RunFragments(AvbdSolver& solver, int dynamicCount, double startEnergy, const ImpactOptions& options,
                          const std::vector<uint32_t>& pieceOfBody, ImpactResult& result) {
            const auto start = chr::steady_clock::now();
            for (int tick = 0; tick < RUN_TICKS; ++tick) {
                SetConvexRecorderTick(tick);  // T-1546 の測りの記録用(記録の受け手が無ければ何もしない)
                solver.Step();
                const StepStats& stats = solver.Stats();
                if (tick < POP_WINDOW) {
                    result.energyExcessJ = std::max(result.energyExcessJ, stats.energy - startEnergy);
                    if (stats.maxPenetration > result.maxPenetrationM) {
                        const auto kind = [&](int body) {
                            if (body == GROUND)
                                return std::string("地面");

                            if (body == ROCK)
                                return std::string("岩");

                            return std::format("欠片 {}", pieceOfBody[(size_t)body]);
                        };
                        result.deepest = std::format("{}({})–{}({})・ティック {}・新しい {}", stats.deepestBodyA,
                                                     kind(stats.deepestBodyA), stats.deepestBodyB,
                                                     kind(stats.deepestBodyB), tick, stats.deepestIsNew);
                    }

                    result.maxPenetrationM = std::max(result.maxPenetrationM, stats.maxPenetration);
                    result.maxExcessPenetrationM = std::max(result.maxExcessPenetrationM, stats.maxExcessPenetration);
                    result.maxKick = std::max(result.maxKick, stats.kick);
                }

                if (tick == 0)
                    result.initialPenetrationM = stats.maxPenetration;
                else if (tick >= POP_WINDOW)
                    result.laterPenetrationM = std::max(result.laterPenetrationM, stats.maxPenetration);

                result.endAwake = stats.awakeBodies;
                result.endSpeed = stats.maxSpeed;
                if (stats.maxSpeed >= options.sleepSpeed) {
                    result.settleTick = tick + 1;
                    result.lastMover = DescribeFastest(solver.Bodies(), pieceOfBody);
                }

                if (options.speedEvery > 0 && tick % options.speedEvery == 0)
                    Log(Channel::Physics, Level::Info,
                        "  ティック {}: 最大の速さ {:.4f} m/s・エネルギー {:.2f} J・ウェイク {}・{}", tick,
                        stats.maxSpeed, stats.energy, stats.awakeBodies, DescribeFastest(solver.Bodies(), pieceOfBody));

                if (result.allAsleepTick >= 0)
                    result.rewoken += stats.wokenBodies;
                else if (stats.sleepingBodies == dynamicCount)
                    result.allAsleepTick = tick + 1;
            }

            const double microseconds = (double)chr::duration_cast<chr::microseconds>(chr::steady_clock::now() - start)
                                            .count();
            result.microsecondsPerTick = microseconds / RUN_TICKS;
            result.hash = HashBodies(solver.Bodies());
        }

        // 割れた直後の場面の材料(RunCase と、エンジンの場面への書き出し MakeImpactEngineScene が共有。T-1592)
        struct PreparedCase {
            ImpactResult result;
            imp::VoxelObject object;
            std::vector<imp::Joint> joints;
            std::vector<uint32_t> splitChunkOf;  // 寄せる前の塊(T-1503 の Pieces)
            std::vector<uint32_t> pieceOf;
            LabBody splitPlate;
            FragmentScene fragments;
            bool split = false;  // 当たって割れた
        };

        // 板を落とし、当たったティックで割り、小さい塊を寄せ、欠片を板の状態から世界に置く
        PreparedCase PrepareCase(const ImpactOptions& options) {
            PreparedCase prepared;
            ImpactResult& result = prepared.result;
            const imp::Material material;
            imp::Workspace workspace;
            prepared.object = imp::MakeBox("plate", {2.0, 1.0, 0.1}, VOXEL_M);
            imp::VoxelObject& object = prepared.object;
            imp::SplitCoarse(object, material, 7001, workspace);
            prepared.joints = imp::BuildAllJoints(object);
            std::vector<imp::Joint>& joints = prepared.joints;

            // --- 1 回目: 当たったティック ---
            int impactTick = -1;
            const std::vector<PlateState> states = DropPlate(object, impactTick);
            if (impactTick < 0 || impactTick + options.delay >= (int)states.size())
                return prepared;

            result.impactTick = impactTick;
            const PlateState& before = states[(size_t)impactTick];
            const PlateState& after = states[(size_t)impactTick + 1];
            result.lostEnergyJ = std::max(0.0, before.energy - after.energy);
            result.splitEnergyJ = options.eta * result.lostEnergyJ;
            result.impactSpeed = Length(before.body.velocity);

            // --- 衝撃の記録: 岩の上の面の真ん中・下から板の中へ ---
            const LabBody& plate = before.body;
            const Mat3 plateRotation = RotationMatrix(plate.rotation);
            const Vec3 hitWorld{ROCK_X, 2 * ROCK_HALF, ROCK_Z};
            imp::ImpactRecord impact;
            impact.pointM = ToObject(Transpose(plateRotation) * (hitWorld - plate.position)) + object.Extent() * 0.5;
            const imp::Vec3 extent = object.Extent();  // 当たった点は板の面の上へ寄せる(岩の面は板の少し下にある)
            impact.pointM = {std::clamp(impact.pointM.x, 0.0, extent.x), std::clamp(impact.pointM.y, 0.0, extent.y),
                             std::clamp(impact.pointM.z, 0.0, extent.z)};
            impact.direction = imp::Normalize(ToObject(Transpose(plateRotation) * Vec3{0, 1, 0}));
            impact.energyJ = result.splitEnergyJ;
            impact.key = imp::HashKey(7001, (uint64_t)impactTick);
            const imp::SplitReport report = imp::SplitAtImpact(object, joints, impact, material, imp::SplitParameters{},
                                                               workspace);
            result.chunksAfterSplit = (uint32_t)object.AliveChunks();

            prepared.splitChunkOf = object.chunkOf;
            MergeSmallChunks(object, joints, options, result);
            result.chunksAfterMerge = (uint32_t)rng::count_if(object.chunks,
                                                              [](const imp::Chunk& c) { return c.voxelCount > 0; });
            result.smallAfter = CountSmall(object, (uint32_t)std::ceil(std::pow(options.meanM / object.voxelM, 3)));

            prepared.pieceOf = imp::FindPieces(object, joints, result.pieces);
            const std::vector<uint32_t>& pieceOf = prepared.pieceOf;
            std::vector<uint32_t> pieceSize(result.pieces, 0);
            for (uint32_t i = 0; i < object.chunks.size(); ++i) {
                if (object.chunks[i].voxelCount > 0 && pieceOf[i] != imp::NO_CHUNK)
                    ++pieceSize[pieceOf[i]];
            }
            result.largestPiece = pieceSize.empty() ? 0 : *rng::max_element(pieceSize);
            (void)report;

            // --- 2 回目の頭: 遅らせた分のティックの頭の板から欠片の場面 ---
            prepared.splitPlate = states[(size_t)(impactTick + options.delay)].body;
            prepared.fragments = PlaceChunks(object, FitBoxes(object, options.fitBoxes), prepared.splitPlate);
            prepared.split = true;
            return prepared;
        }

        ImpactResult RunCase(const ImpactOptions& options) {
            PreparedCase prepared = PrepareCase(options);
            ImpactResult& result = prepared.result;
            if (!prepared.split)
                return result;

            const imp::VoxelObject& object = prepared.object;
            const std::vector<imp::Joint>& joints = prepared.joints;
            const std::vector<uint32_t>& splitChunkOf = prepared.splitChunkOf;
            const std::vector<uint32_t>& pieceOf = prepared.pieceOf;
            const LabBody& splitPlate = prepared.splitPlate;
            const FragmentScene& fragments = prepared.fragments;
            AvbdSolver solver(fragments.scene, Parameters(options));
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b)
                solver.SetVelocity(FIRST_CHUNK + (int)b, fragments.velocity[b], fragments.angularVelocity[b]);

            if (options.convex != ConvexMode::Box)
                SetConvexShapes(solver, fragments, object, splitChunkOf, options.convex, options.hullPoints, result);

            result.joints = AddJoints(solver, fragments, joints, object, splitPlate);
            if (options.allowOverlap)
                result.allowedPairs = solver.AllowCurrentOverlap();
            double startEnergy = 0;  // ティックの前は active でないので、写しを active にして数える
            for (const LabBody& body : solver.Bodies()) {
                LabBody copy = body;
                copy.active = true;
                startEnergy += MechanicalEnergy(copy, Parameters(options).gravity);
            }

            std::vector<uint32_t> pieceOfBody(FIRST_CHUNK, imp::NO_CHUNK);
            for (const uint32_t chunk : fragments.chunkOfBody)
                pieceOfBody.push_back(pieceOf[chunk]);

            RunFragments(solver, (int)fragments.chunkOfBody.size(), startEnergy, options, pieceOfBody, result);
            return result;
        }

        bool Report(const std::string& name, const ImpactResult& r, double plateKineticJ) {
            const double tolerance = 0.01 * plateKineticJ + 1;  // 弾けの目安: 落ちる板の運動エネルギーの 1 % + 1 J
            const bool noPop = r.energyExcessJ <= tolerance;
            const bool asleep = r.allAsleepTick >= 0 && r.allAsleepTick - r.settleTick <= SETTLE_LIMIT &&
                                r.rewoken == 0;
            const bool passed = r.impactTick >= 0 && noPop && asleep;
            Log(Channel::Physics, Level::Info,
                "{} {}: 当たり {} ティック・{:.2f} m/s・失った {:.0f} J → 割る {:.1f} J / 塊 {} → 寄せた後 {}(小さい "
                "{} → {})・欠片 {}・一番大きい欠片 {} 塊・ジョイント {} / "
                "超過 {:.2f} J(目安 {:.1f})・食い込み {:.1f} mm(許した分を超えた {:.1f} mm・許した組 {})・飛び {:.2f} "
                "m/s / "
                "止まった {} → 全部スリープ {}(差 {})・再ウェイク {} / {:.0f} µs/ティック / 凸 {}(頂点 ≤ {}・作り "
                "{:.1f} ms)/ 食い込み 置いた時 {:.1f} mm・積もった後 {:.1f} mm / 最後 ウェイク {}・{:.3f} m/s / "
                "最後に動いた {} / 一番深い {}",
                passed ? "OK  " : "FAIL", name, r.impactTick, r.impactSpeed, r.lostEnergyJ, r.splitEnergyJ,
                r.chunksAfterSplit, r.chunksAfterMerge, r.smallBefore, r.smallAfter, r.pieces, r.largestPiece, r.joints,
                r.energyExcessJ, tolerance, r.maxPenetrationM * 1000, r.maxExcessPenetrationM * 1000, r.allowedPairs,
                r.maxKick, r.settleTick, r.allAsleepTick, r.allAsleepTick - r.settleTick, r.rewoken,
                r.microsecondsPerTick, r.hulls, r.maxHullVertices, r.hullBuildMs, r.initialPenetrationM * 1000,
                r.laterPenetrationM * 1000, r.endAwake, r.endSpeed, r.lastMover, r.deepest);
            return passed;
        }

        // 7 場面の index 番目の値と名前(0〜3 = D-732 の寄せる上限・4〜5 = D-727 の割れの遅れ・6 = 強く割る η × 4)
        ImpactOptions SceneOptions(const ImpactOptions& base, int index, std::string& name) {
            ImpactOptions options = base;
            constexpr std::array<int, 4> CAPS{-1, 16, 8, 4};
            if (index < 4) {
                options.cap = CAPS[(size_t)index];
                name = options.cap < 0 ? "寄せない" : std::format("寄せる 上限 {}", options.cap);
            } else if (index < 6) {
                options.delay = index - 3;
                name = std::format("上限 {}・遅れ {} ティック", base.cap, options.delay);
            } else {
                options.eta = base.eta * 4;
                name = std::format("上限 {}・η {}", base.cap, options.eta);
            }

            return options;
        }

        // 7 場面を 1 組の直しで流す。不合格の数を返す
        int RunScenes(const ImpactOptions& base, const std::string& fix, double plateKineticJ) {
            int failures = 0;
            for (int scene = 0; scene < IMPACT_SCENE_COUNT; ++scene) {
                if (base.onlyScene >= 0 && scene != base.onlyScene)
                    continue;

                std::string name;
                const ImpactOptions options = SceneOptions(base, scene, name);
                failures += Report(std::format("[{}] {}", fix, name), RunCase(options), plateKineticJ) ? 0 : 1;
            }

            return failures;
        }

        // --- T-1592: エンジンの場面への書き出し ---------------------------------------------------------------------
        std::array<int64_t, 3> ToUnits(Vec3 v) {
            return {std::llround(v.x * METER), std::llround(v.y * METER), std::llround(v.z * METER)};
        }

        std::array<int64_t, 3> ToUnits(imp::Vec3 v) {
            return {std::llround(v.x * METER), std::llround(v.y * METER), std::llround(v.z * METER)};
        }

        // 塊ごとのボクセル(物の中の格子の番号 x, y, z)
        std::vector<std::vector<std::array<int, 3>>> VoxelsOfBodies(const PreparedCase& prepared) {
            const imp::VoxelObject& object = prepared.object;
            const FragmentScene& fragments = prepared.fragments;
            std::vector<int> bodyOfChunk(object.chunks.size(), -1);
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b)
                bodyOfChunk[fragments.chunkOfBody[b]] = (int)b;

            std::vector<std::vector<std::array<int, 3>>> voxels(fragments.chunkOfBody.size());
            for (size_t index = 0; index < object.chunkOf.size(); ++index) {
                const uint32_t owner = object.chunkOf[index];
                if (owner == imp::NO_CHUNK || bodyOfChunk[owner] < 0)
                    continue;

                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(index, x, y, z);
                voxels[(size_t)bodyOfChunk[owner]].push_back({x, y, z});
            }

            return voxels;
        }

        // 塊 1 つの丸めた凸(格子 = ボクセルの半分。中心 2x + 1・角 2x)。中心の凸包が立体にならない細い塊は角の凸包・丸め 0(試作と同じ)
        sim::PhysicsSceneConvex RoundedShape(const std::vector<std::array<int, 3>>& voxels, double voxelM,
                                             imp::Vec3 center) {
            std::vector<LatticePoint> centers;
            std::vector<LatticePoint> corners;
            for (const auto& [x, y, z] : voxels) {
                centers.push_back({2 * x + 1, 2 * y + 1, 2 * z + 1});
                for (int corner = 0; corner < 8; ++corner)
                    corners.push_back(
                        {2 * (x + (corner & 1)), 2 * (y + (corner >> 1 & 1)), 2 * (z + (corner >> 2 & 1))});
            }

            rng::sort(corners);
            corners.erase(std::unique(corners.begin(), corners.end()), corners.end());
            const double step = voxelM / 2;
            const auto toLocal = [&](const LatticePoint& p) {
                return Vec3{(double)p[0] * step, (double)p[1] * step, (double)p[2] * step};
            };
            const bool solid = BuildLatticeHull(centers, MAX_HULL_VERTICES, toLocal).faces.size() >= 4;
            sim::PhysicsSceneConvex shape{.latticeStep = std::llround(step * METER),
                                          .rounding = solid ? std::llround(step * METER) : 0};
            const std::array<int64_t, 3> origin = ToUnits(center);
            shape.latticeOrigin = {-origin[0], -origin[1], -origin[2]};
            for (const LatticePoint& point : SelectLatticeSupportPoints(solid ? centers : corners, MAX_HULL_VERTICES))
                shape.lattice.push_back({(int32_t)point[0], (int32_t)point[1], (int32_t)point[2]});

            return shape;
        }

        // 丸めた凸の塊の物: 向きは板の格子(物の中の座標 = 物の局所)・中心はボクセルの AABB の中心
        void AddRoundedBodies(sim::PhysicsScene& scene, const PreparedCase& prepared,
                              std::vector<imp::Vec3>& centerOfBody) {
            const imp::VoxelObject& object = prepared.object;
            const LabBody& plate = prepared.splitPlate;
            const Mat3 plateRotation = RotationMatrix(plate.rotation);
            const double half = std::sqrt(0.5);
            const Quat gridRotation = Normalize(plate.rotation *
                                                Quat{-half, 0, 0, half});  // FromObject = x の回りに −90°
            const double voxelMass = DENSITY * std::pow(object.voxelM, 3);
            const imp::Vec3 objectCenter = object.Extent() * 0.5;
            for (const std::vector<std::array<int, 3>>& voxels : VoxelsOfBodies(prepared)) {
                imp::Vec3 low{1e30, 1e30, 1e30};
                imp::Vec3 high{-1e30, -1e30, -1e30};
                for (const auto& [x, y, z] : voxels) {
                    low = {std::min(low.x, x * object.voxelM), std::min(low.y, y * object.voxelM),
                           std::min(low.z, z * object.voxelM)};
                    high = {std::max(high.x, (x + 1) * object.voxelM), std::max(high.y, (y + 1) * object.voxelM),
                            std::max(high.z, (z + 1) * object.voxelM)};
                }

                const imp::Vec3 center = (low + high) * 0.5;
                const imp::Vec3 halfExtent = (high - low) * 0.5;
                const Vec3 offset = plateRotation * FromObject(center - objectCenter);
                sim::PhysicsSceneBody body = SceneBody({halfExtent.x, halfExtent.y, halfExtent.z},
                                                       (double)voxels.size() * voxelMass, plate.position + offset,
                                                       gridRotation);
                body.velocity = ToUnits(plate.velocity + Cross(plate.angularVelocity, offset));
                body.angularVelocity = ToUnits(plate.angularVelocity);
                body.convex = (int32_t)scene.convexShapes.size();
                scene.convexShapes.push_back(RoundedShape(voxels, object.voxelM, center));
                scene.bodies.push_back(body);
                centerOfBody.push_back(center);
            }
        }

        // エンジンに渡すつなぎ目: 同じ塊の対は 1 つ(面の大きい方)・欠片ごとに面の大きい順の全域木を先に・残りは両方の物のジョイントが
        // maxJointsPerBody(0 = 上限なし)に収まる時だけ。硬いジョイントの木で欠片は 1 つの硬い物になる。
        // GPU の物 1 つあたりの上限(8)は T-1602 で無くなった。既定の 8 は T-1592 の場面を変えないための場面の選び
        // (試作は全部のつなぎ目を物ごとの直接の解きで解く。エンジンの GPU にはまだ直接の解きが無い = 本 5)
        std::vector<const imp::Joint*> ChooseEngineJoints(const std::vector<imp::Joint>& joints,
                                                          const std::vector<int>& bodyOfChunk, int maxJointsPerBody) {
            const int limit = maxJointsPerBody > 0 ? maxJointsPerBody : std::numeric_limits<int>::max();
            std::map<std::pair<int, int>, const imp::Joint*> byPair;
            for (const imp::Joint& joint : joints) {
                int a = bodyOfChunk[joint.chunkA];
                int b = bodyOfChunk[joint.chunkB];
                if (joint.cut || a < 0 || b < 0 || a == b)
                    continue;

                const auto key = std::minmax(a, b);
                const auto found = byPair.find(key);
                if (found == byPair.end() || joint.areaM2 > found->second->areaM2)
                    byPair[key] = &joint;
            }

            std::vector<std::pair<std::pair<int, int>, const imp::Joint*>> order(byPair.begin(), byPair.end());
            rng::stable_sort(order, [](const auto& x, const auto& y) { return x.second->areaM2 > y.second->areaM2; });
            std::vector<int> parent(bodyOfChunk.size());
            for (size_t i = 0; i < parent.size(); ++i)
                parent[i] = (int)i;

            const auto root = [&](int i) {
                while (parent[(size_t)i] != i)
                    i = parent[(size_t)i] = parent[(size_t)parent[(size_t)i]];

                return i;
            };
            std::vector<int> degree(bodyOfChunk.size(), 0);
            std::vector<const imp::Joint*> chosen;
            std::vector<bool> used(order.size(), false);
            for (size_t k = 0; k < order.size(); ++k) {
                const auto [a, b] = order[k].first;
                if (root(a) == root(b))
                    continue;

                parent[(size_t)root(a)] = root(b);
                ++degree[(size_t)a];
                ++degree[(size_t)b];
                chosen.push_back(order[k].second);
                used[k] = true;
            }

            for (size_t k = 0; k < order.size(); ++k) {
                const auto [a, b] = order[k].first;
                if (used[k] || degree[(size_t)a] >= limit || degree[(size_t)b] >= limit)
                    continue;

                ++degree[(size_t)a];
                ++degree[(size_t)b];
                chosen.push_back(order[k].second);
            }

            return chosen;
        }

        // 切れていないつなぎ目を硬いジョイントに(試作の AddJoints と同じ留め点 = つなぎ目の重心)
        void AddEngineJoints(sim::PhysicsScene& scene, const PreparedCase& prepared, bool rounded,
                             const std::vector<imp::Vec3>& centerOfBody, int maxJointsPerBody) {
            const imp::VoxelObject& object = prepared.object;
            const FragmentScene& fragments = prepared.fragments;
            const imp::Vec3 objectCenter = object.Extent() * 0.5;
            const Mat3 plateRotation = RotationMatrix(prepared.splitPlate.rotation);
            std::vector<int> bodyOfChunk(object.chunks.size(), -1);
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b)
                bodyOfChunk[fragments.chunkOfBody[b]] = (int)b;

            const auto local = [&](int b, imp::Vec3 anchor) {
                if (rounded)
                    return ToUnits(anchor - centerOfBody[(size_t)b]);

                const Vec3 world = prepared.splitPlate.position + plateRotation * FromObject(anchor - objectCenter);
                return ToUnits(Transpose(RotationMatrix(fragments.rotation[(size_t)b])) *
                               (world - fragments.position[(size_t)b]));
            };
            for (const imp::Joint* chosen : ChooseEngineJoints(prepared.joints, bodyOfChunk, maxJointsPerBody)) {
                const imp::Joint& source = *chosen;
                const int a = bodyOfChunk[source.chunkA];
                const int b = bodyOfChunk[source.chunkB];
                sim::PhysicsSceneJoint joint{.bodyA = (uint32_t)(FIRST_CHUNK + a),
                                             .bodyB = (uint32_t)(FIRST_CHUNK + b),
                                             .localA = local(a, source.centroidM),
                                             .localB = local(b, source.centroidM)};
                joint.stiffness.fill(sim::SCENE_JOINT_HARD);
                scene.joints.push_back(joint);
            }
        }

    }  // namespace

    std::optional<sim::PhysicsScene> MakeImpactEngineScene(int sceneIndex, bool rounded, int maxJointsPerBody) {
        std::string name;
        ImpactOptions options = SceneOptions(ImpactOptions{}, sceneIndex, name);
        options.fitBoxes = true;
        const PreparedCase prepared = PrepareCase(options);
        if (!prepared.split)
            return std::nullopt;

        sim::PhysicsScene scene = BaseScene();
        scene.name = std::format("impact_{}_{}", rounded ? "rounded" : "box", sceneIndex);
        scene.tickCount = RUN_TICKS;
        std::vector<imp::Vec3> centerOfBody;
        if (rounded) {
            AddRoundedBodies(scene, prepared, centerOfBody);
        } else {
            const FragmentScene& fragments = prepared.fragments;
            for (size_t b = 0; b < fragments.chunkOfBody.size(); ++b) {
                sim::PhysicsSceneBody body = fragments.scene.bodies[FIRST_CHUNK + b];
                body.velocity = ToUnits(fragments.velocity[b]);
                body.angularVelocity = ToUnits(fragments.angularVelocity[b]);
                scene.bodies.push_back(body);
            }
        }

        AddEngineJoints(scene, prepared, rounded, centerOfBody, maxJointsPerBody);
        Log(Channel::Physics, Level::Info, "割れた欠片の場面 {}({}): 物 {}・ジョイント {}・凸 {}", scene.name, name,
            scene.bodies.size(), scene.joints.size(), scene.convexShapes.size());
        return scene;
    }

    namespace {}  // namespace

    // --fix none|c0|fit|both|fitobj|bothobj|convex|convexpc|all(T-1491b の直し。c0 = (1)・fit = (2)・obj = (3) 物の中の接触を取らない。
    // convex = fit の剛体に塊ごとの凸包の当たり・convexpc = 寄せた塊は寄せる前の塊ごとの凸のまとまり(T-1503)。
    // 既定 fit(7 場面が全部合格した組。T-1491 の 2 本目)。all は全部を流して比べ、不合格は既定の分だけ数える)
    int RunImpactLab(std::span<char*> arguments) {
        ImpactOptions base;
        constexpr const char* CHOSEN = "fit";
        std::string fix = CHOSEN;
        for (size_t i = 0; i + 1 < arguments.size(); ++i) {
            const std::string name = arguments[i];
            if (name == "--eta")
                base.eta = std::stod(arguments[++i]);
            else if (name == "--cap")
                base.cap = std::stoi(arguments[++i]);
            else if (name == "--mean")
                base.meanM = std::stod(arguments[++i]);
            else if (name == "--fix")
                fix = arguments[++i];
            else if (name == "--iterations")
                base.iterations = std::stoi(arguments[++i]);
            else if (name == "--substeps")
                base.substeps = std::stoi(arguments[++i]);
            else if (name == "--margin")
                base.marginM = std::stod(arguments[++i]);
            else if (name == "--sleep-speed")
                base.sleepSpeed = std::stod(arguments[++i]);
            else if (name == "--sleep-ticks")
                base.sleepTicks = std::stoi(arguments[++i]);
            else if (name == "--refactor-every")
                base.refactorEvery = std::stoi(arguments[++i]) != 0;
            else if (name == "--refactor-threshold")
                base.refactorThreshold = std::stod(arguments[++i]);
            else if (name == "--object-jacobi")
                base.objectJacobi = std::stoi(arguments[++i]) != 0;
            else if (name == "--object-every")
                base.objectSolveEvery = std::stoi(arguments[++i]);
            else if (name == "--defer-penalty")
                base.deferPenalty = std::stoi(arguments[++i]) != 0;
            else if (name == "--freeze-penalty")
                base.freezePenalty = std::stoi(arguments[++i]) != 0;
            else if (name == "--refactor-ratio")
                base.refactorRatio = std::stod(arguments[++i]);
            else if (name == "--beta")
                base.betaPerKilogram = std::stod(arguments[++i]);
            else if (name == "--trace-from")
                base.traceFromTick = std::stoi(arguments[++i]);
            else if (name == "--trace-to")
                base.traceToTick = std::stoi(arguments[++i]);
            else if (name == "--speed-every")
                base.speedEvery = std::stoi(arguments[++i]);
            else if (name == "--scene")
                base.onlyScene = std::stoi(arguments[++i]);
        }

        const double plateMass = 2.0 * 1.0 * 0.1 * DENSITY;
        const double plateKineticJ = plateMass * 9.80665 * DROP_M;
        const auto withFix = [&](const std::string& name) {
            ImpactOptions options = base;
            options.allowOverlap = name == "c0" || name.starts_with("both");
            const bool convex = name.starts_with("convex") || name.starts_with("rounded");
            options.fitBoxes = name.starts_with("fit") || name.starts_with("both") || convex;
            options.insideObject = name.ends_with("obj");
            options.convex = !convex ? ConvexMode::Box : (name.ends_with("pc") ? ConvexMode::Pieces : ConvexMode::Hull);
            options.hullPoints = name.starts_with("rounded") ? HullPoints::RoundedCenters : HullPoints::Corners;
            return options;
        };

        int failures = 0;
        GetObjectFactorCounter() = {};
        for (const std::string name :
             {"none", "c0", "fit", "both", "fitobj", "bothobj", "convex", "convexpc", "rounded", "roundedpc"}) {
            if (fix != "all" && fix != name)
                continue;

            const int sceneFailures = RunScenes(withFix(name), name, plateKineticJ);
            if (fix != "all" || name == CHOSEN)
                failures += sceneFailures;
        }

        Log(Channel::Physics, Level::Info, "物の連立: 分解 {} 回 / 解き {} 回", GetObjectFactorCounter().factors,
            GetObjectFactorCounter().solves);

        // --- D-709: 2 回流して同じ(1 場面だけ・記録つきの調べでは飛ばす)---
        if (base.onlyScene >= 0 || base.traceFromTick >= 0) {
            Log(Channel::Physics, Level::Info, "割れた欠片の測り: 不合格 {}", failures);
            return failures == 0 ? 0 : 1;
        }

        const ImpactOptions chosen = withFix(fix == "all" ? CHOSEN : fix);
        const ImpactResult first = RunCase(chosen);
        const ImpactResult second = RunCase(chosen);
        const bool same = first.hash == second.hash;
        Log(Channel::Physics, Level::Info, "{} 2 回流して同じ: {:016x} / {:016x}", same ? "OK  " : "FAIL", first.hash,
            second.hash);
        failures += same ? 0 : 1;

        Log(Channel::Physics, Level::Info, "割れた欠片の測り: 不合格 {}", failures);
        return failures == 0 ? 0 : 1;
    }

}  // namespace bicameral::lab
