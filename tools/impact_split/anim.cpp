// anim.cpp — O-3 の試作(T-1413)の動きの絵: 分け直した欠片が離れていく様子を PNG の連番に書く(GIF にするのは外で)。
// 動きは物理の本番ではない(本番は O-5)。簡単化したところ:
//   - 欠片 = 切れていないつなぎ目でつながった塊の集まり(FindPieces)。欠片は剛体で、形は変わらない。
//   - 初速の向き = 当たった点(線なら刃の線)から外へ(物の奥へ向く分は落とす)+ 打った向きの逆 + 少し上。速さ = 上限(1.5 × √物の長さ m)× √(E ÷ 強い方の E) ×
//     1 ÷ (1 + (距離 ÷ 0.6 R)²) × 小ささ(³√(8 ÷ ボクセル数)・0.2〜1)。R = 分け直しの影響の半径。
//     速さはエネルギーの保存からではなく見やすさで決めた(VMAX_PER_SQRT_M)。回転は少し(速さ ÷ 大きさ × 0.8・8 rad/s まで)。
//   - 重い欠片(物の 1 割より大きい・または速さ 0.15 m/s 未満)は落ちも回りもしない(支え・倒れは O-5)。
//     最後の打撃で床に着いている重い欠片だけ、床の上を少し(≤ 0.3 m/s・摩擦で止まる)滑らせる。
//   - 軽い欠片: 重力・床(跳ね 0.25・摩擦 0.6)・重い欠片との当たり(ボクセルの中心で見る・押し戻し。飛び出して 0.3 秒の間に
//     穴の壁に当たったら、打った向きの逆へ向け直す)。軽い欠片どうしは当たらない。
// 使い方: impact_anim [--out フォルダ(既定は BICAMERAL_OUT か .)] [--only 場面名] [--size 幅 高さ] [--fps n] [--debug]
// 書き出し: <out>/<場面>/f_000.png …(無圧縮 PNG)・<out>/<場面>/info.txt(欠片の数など)。
// 場面: <形>_<point|line>_<E>J(形 4 × 点・線、エネルギーは o3_images の強い方)と plate_point_twice_40J。
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "image_out.h"
#include "impact_split.h"
#include "voxel_object.h"

using namespace bicameral::impact;
namespace fs = std::filesystem;

namespace {

    constexpr double VOXEL_M = 0.025;
    constexpr double GRAVITY_MS2 = 9.8;
    constexpr int SUBSTEPS = 10;                // 1 フレームの刻みの数
    constexpr double VMAX_PER_SQRT_M = 1.5;     // 一番速い欠片の速さ = これ × √(物の一番長い辺 m)(見やすさで決めた)
    constexpr double HEAVY_SHARE = 0.1;         // これより大きい欠片は重い(落ちない・回らない)
    constexpr double HEAVY_SPEED_MS = 0.15;     // これより遅い欠片も重い
    constexpr double SLIDE_MAX_MS = 0.3;        // 重い欠片の床の上の滑りの上限
    constexpr double BOUNCE = 0.25;             // 床での跳ね
    constexpr double FRICTION = 0.6;            // 床・重い欠片の上の摩擦
    constexpr double SPIN_FACTOR = 0.8;
    constexpr double SPIN_MAX = 8.0;
    constexpr int CAPTION_PX = 26;              // 上の題の帯(文字は GIF にする時に入れる)

    constexpr Rgb BACKGROUND = {246, 246, 244};
    constexpr Rgb MARK = {220, 30, 30};

    // --- 3 × 3 の回転 ---
    struct Mat3 {
        std::array<double, 9> m{1, 0, 0, 0, 1, 0, 0, 0, 1};
    };

    Vec3 Apply(const Mat3& a, Vec3 v) {
        return {a.m[0] * v.x + a.m[1] * v.y + a.m[2] * v.z, a.m[3] * v.x + a.m[4] * v.y + a.m[5] * v.z,
                a.m[6] * v.x + a.m[7] * v.y + a.m[8] * v.z};
    }

    Mat3 Multiply(const Mat3& a, const Mat3& b) {
        Mat3 r;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                double sum = 0;
                for (int k = 0; k < 3; ++k)
                    sum += a.m[static_cast<size_t>(i * 3 + k)] * b.m[static_cast<size_t>(k * 3 + j)];
                r.m[static_cast<size_t>(i * 3 + j)] = sum;
            }
        }
        return r;
    }

    // 単位の軸 axis の回りに angle(ロドリゲス)
    Mat3 Rotation(Vec3 axis, double angle) {
        const double c = std::cos(angle);
        const double s = std::sin(angle);
        const double t = 1 - c;
        Mat3 r;
        r.m = {t * axis.x * axis.x + c,          t * axis.x * axis.y - s * axis.z, t * axis.x * axis.z + s * axis.y,
               t * axis.x * axis.y + s * axis.z, t * axis.y * axis.y + c,          t * axis.y * axis.z - s * axis.x,
               t * axis.x * axis.z - s * axis.y, t * axis.y * axis.z + s * axis.x, t * axis.z * axis.z + c};
        return r;
    }

    // --- 場面 ---
    struct Hit {
        ImpactRecord impact;
        double timeS = 0;
    };

    // 打った後の分け方(ボクセルごとの塊と欠片)
    struct SplitState {
        std::vector<uint32_t> chunkOf;
        std::vector<uint32_t> pieceOf;  // ボクセルごとの欠片(NO_CHUNK = 空)
        double radiusM = 0;
        uint32_t pieces = 0;
    };

    struct Case {
        std::string name;
        VoxelObject object;  // 打つ前
        std::vector<Hit> hits;
        std::vector<SplitState> states;  // hits と同じ数
        double strongJ = 0;
        double seconds = 2.8;
    };

    ImpactRecord MakeImpact(Vec3 point, Vec3 direction, uint64_t key, double energyJ) {
        ImpactRecord impact;
        impact.pointM = point;
        impact.direction = Normalize(direction);
        impact.key = key;
        impact.energyJ = energyJ;
        return impact;
    }

    ImpactRecord MakeBlade(Vec3 point, Vec3 direction, Vec3 lineDirection, double lengthM, uint64_t key,
                           double energyJ) {
        ImpactRecord impact = MakeImpact(point, direction, key, energyJ);
        impact.line = true;
        impact.lineDirection = Normalize(lineDirection);
        impact.lineLengthM = lengthM;
        return impact;
    }

    // impact_main.cpp の RockTop と同じ点
    Vec3 RockTop(const VoxelObject& rock) {
        const int x = rock.sizeX / 2 + 3;
        const int y = rock.sizeY / 2;
        for (int z = rock.sizeZ - 1; z >= 0; --z) {
            if (rock.ChunkAt(x, y, z) != NO_CHUNK)
                return rock.Center(x, y, z) + Vec3{0, 0, rock.voxelM * 0.5};
        }
        return rock.Center(x, y, 0);
    }

    SplitState Capture(const VoxelObject& object, const std::vector<Joint>& joints, const SplitReport& report) {
        SplitState state;
        uint32_t pieceCount = 0;
        const std::vector<uint32_t> pieceOfChunk = FindPieces(object, joints, pieceCount);
        state.chunkOf = object.chunkOf;
        state.pieceOf.assign(object.chunkOf.size(), NO_CHUNK);
        for (size_t v = 0; v < object.chunkOf.size(); ++v) {
            if (object.chunkOf[v] != NO_CHUNK)
                state.pieceOf[v] = pieceOfChunk[object.chunkOf[v]];
        }
        state.radiusM = report.radiusM;
        state.pieces = pieceCount;
        return state;
    }

    // o3_images と同じ形・粗い塊・打ち方(impact_main.cpp の MakeScenes と同じ値)。エネルギーは強い方
    std::vector<Case> MakeCases() {
        const Material material;
        const SplitParameters parameters;
        Workspace workspace;
        std::vector<Case> cases;

        struct Shape {
            std::string name;
            VoxelObject object;
            ImpactRecord point;
            ImpactRecord line;
            double strongJ;
        };
        std::vector<Shape> shapes;
        {
            VoxelObject rock = MakeRock(0.6, VOXEL_M, 11);
            const Vec3 top = RockTop(rock);
            shapes.push_back({"rock", rock, MakeImpact(top, {0.25, 0.1, -1}, 101, 240),
                              MakeBlade(top, {0, 0, -1}, {0, 1, 0}, 0.5, 102, 240), 240});
        }
        shapes.push_back({"plate", MakeBox("plate", {2.0, 1.0, 0.1}, VOXEL_M),
                          MakeImpact({1.0, 0.5, 0.1}, {0, 0, -1}, 201, 40),
                          MakeBlade({1.0, 0.5, 0.1}, {0, 0, -1}, {0, 1, 0}, 1.2, 202, 40), 40});
        shapes.push_back({"beam", MakeBox("beam", {3.0, 0.2, 0.3}, VOXEL_M),
                          MakeImpact({1.5, 0.1, 0.3}, {0, 0, -1}, 301, 24),
                          MakeBlade({1.5, 0.1, 0.3}, {0, 0, -1}, {0, 1, 0}, 0.4, 302, 24), 24});
        shapes.push_back({"column", MakeBox("column", {0.4, 0.4, 2.4}, VOXEL_M),
                          MakeImpact({0.4, 0.2, 1.0}, {-1, 0, 0}, 401, 64),
                          MakeBlade({0.4, 0.2, 1.0}, {-1, 0, 0}, {0, 1, 0}, 0.6, 402, 64), 64});

        for (size_t i = 0; i < shapes.size(); ++i) {
            Shape& shape = shapes[i];
            SplitCoarse(shape.object, material, 7000 + i, workspace);
            const std::vector<Joint> baseJoints = BuildAllJoints(shape.object);
            for (const bool line : {false, true}) {
                Case c;
                c.name = std::format("{}_{}_{:.0f}J", shape.name, line ? "line" : "point", shape.strongJ);
                c.object = shape.object;
                c.strongJ = shape.strongJ;
                c.hits.push_back({line ? shape.line : shape.point, 0.4});
                VoxelObject object = shape.object;
                std::vector<Joint> joints = baseJoints;
                const SplitReport report = SplitAtImpact(object, joints, c.hits[0].impact, material, parameters,
                                                         workspace);
                c.states.push_back(Capture(object, joints, report));
                cases.push_back(std::move(c));
            }
            if (shape.name == "plate") {
                // 板の真ん中と、その 0.25 m 横をもう一度(impact_main.cpp の 2 回打つと同じ)
                Case c;
                c.name = "plate_point_twice_40J";
                c.object = shape.object;
                c.strongJ = shape.strongJ;
                c.seconds = 3.2;
                c.hits.push_back({shape.point, 0.4});
                c.hits.push_back({MakeImpact({1.25, 0.5, 0.1}, {0, 0, -1}, 203, 40), 1.4});
                VoxelObject object = shape.object;
                std::vector<Joint> joints = baseJoints;
                for (const Hit& hit : c.hits) {
                    const SplitReport report = SplitAtImpact(object, joints, hit.impact, material, parameters,
                                                             workspace);
                    c.states.push_back(Capture(object, joints, report));
                }
                cases.push_back(std::move(c));
            }
        }
        return cases;
    }

    // --- 動き ---
    struct LocalFace {
        std::array<Vec3, 4> corners;  // 欠片の休みの重心から
        Vec3 normal;
        uint32_t chunk = 0;      // 色
        bool fracture = false;   // 別の欠片に触れていた面(割れた面)
    };

    struct Body {
        std::vector<uint32_t> voxels;  // 格子の番号
        Vec3 rest;                     // 作った時の重心(物の座標)
        Vec3 position;                 // 今の重心
        Mat3 rotation;
        Vec3 velocity;
        Vec3 spin;  // 角速度(rad/s)
        Vec3 outward;           // 打った向きの逆(穴から出る向き)
        double launchS = -1;    // 飛び出した時刻
        double launchSpeed = 0;
        double fallMs = 0;      // 重い欠片のまっすぐ落ちる速さ
        bool heavy = true;
        bool sliding = false;
        bool asleep = false;
        bool alive = true;
        std::vector<LocalFace> faces;
        std::array<Vec3, 2> localBounds;  // 休みの重心からの箱(ボクセルの角まで)
    };

    class World {
    public:
        explicit World(const Case& c) : case_(c), object_(c.object) {
            colorOf_ = object_.chunkOf;
            bodyOf_.assign(object_.chunkOf.size(), NO_CHUNK);
            floorZ_ = std::numeric_limits<double>::max();
            Body body;
            for (size_t v = 0; v < object_.chunkOf.size(); ++v) {
                if (object_.chunkOf[v] == NO_CHUNK)
                    continue;
                body.voxels.push_back(static_cast<uint32_t>(v));
                int x = 0;
                int y = 0;
                int z = 0;
                object_.Decode(v, x, y, z);
                floorZ_ = std::min(floorZ_, z * object_.voxelM);
                total_ += 1;
            }
            body.rest = Centroid(body.voxels);
            body.position = body.rest;
            const Vec3 extent = object_.Extent();
            speedScale_ = VMAX_PER_SQRT_M * std::sqrt(std::max({extent.x, extent.y, extent.z}));
            bodies_.push_back(std::move(body));
            for (uint32_t v : bodies_[0].voxels)
                bodyOf_[v] = 0;
            BuildFaces(bodies_[0]);
        }

        double FloorZ() const { return floorZ_; }
        const std::vector<Body>& Bodies() const { return bodies_; }
        const std::vector<uint32_t>& ColorOf() const { return colorOf_; }
        const VoxelObject& Object() const { return object_; }
        size_t NextHit() const { return nextHit_; }
        size_t LightCount() const {
            return static_cast<size_t>(std::ranges::count_if(bodies_, [](const Body& b) { return b.alive && !b.heavy; }));
        }

        // 時刻 t まで進める(打撃の時刻を跨いだら分け直しを当てる)
        void AdvanceTo(double timeS, double dt) {
            while (time_ + dt * 0.5 < timeS) {
                if (nextHit_ < case_.hits.size() && time_ + 1e-9 >= case_.hits[nextHit_].timeS) {
                    ApplyHit(nextHit_);
                    ++nextHit_;
                }
                Step(dt);
                time_ += dt;
            }
        }

    private:
        Vec3 VoxelCenter(uint32_t v) const {
            int x = 0;
            int y = 0;
            int z = 0;
            object_.Decode(v, x, y, z);
            return object_.Center(x, y, z);
        }

        Vec3 Centroid(const std::vector<uint32_t>& voxels) const {
            Vec3 sum;
            for (uint32_t v : voxels)
                sum = sum + VoxelCenter(v);
            return sum * (1.0 / std::max<size_t>(1, voxels.size()));
        }

        void BuildFaces(Body& body) const {
            body.faces.clear();
            const double half = object_.voxelM * 0.5;
            const uint32_t self = bodyOf_[body.voxels.front()];
            Vec3 lo{1e30, 1e30, 1e30};
            Vec3 hi{-1e30, -1e30, -1e30};
            for (uint32_t v : body.voxels) {
                int x = 0;
                int y = 0;
                int z = 0;
                object_.Decode(v, x, y, z);
                const Vec3 center = object_.Center(x, y, z) - body.rest;
                lo = {std::min(lo.x, center.x - half), std::min(lo.y, center.y - half), std::min(lo.z, center.z - half)};
                hi = {std::max(hi.x, center.x + half), std::max(hi.y, center.y + half), std::max(hi.z, center.z + half)};
                for (size_t d = 0; d < NEIGHBOR_STEPS.size(); ++d) {
                    const auto& step = NEIGHBOR_STEPS[d];
                    const int nx = x + step[0];
                    const int ny = y + step[1];
                    const int nz = z + step[2];
                    uint32_t other = NO_CHUNK;
                    if (object_.InRange(nx, ny, nz))
                        other = bodyOf_[object_.Index(nx, ny, nz)];
                    if (other == self)
                        continue;
                    const Vec3 normal = {static_cast<double>(step[0]), static_cast<double>(step[1]),
                                         static_cast<double>(step[2])};
                    const int axis = static_cast<int>(d / 2);
                    const Vec3 t1 = axis == 0 ? Vec3{0, half, 0} : Vec3{half, 0, 0};
                    const Vec3 t2 = axis == 2 ? Vec3{0, half, 0} : Vec3{0, 0, half};
                    const Vec3 c = center + normal * half;
                    LocalFace face;
                    face.corners = {c - t1 - t2, c + t1 - t2, c + t1 + t2, c - t1 + t2};
                    face.normal = normal;
                    face.chunk = colorOf_[v];
                    face.fracture = other != NO_CHUNK;
                    body.faces.push_back(face);
                }
            }
            body.localBounds = {lo, hi};
        }

        void ApplyHit(size_t index) {
            const Hit& hit = case_.hits[index];
            const SplitState& state = case_.states[index];
            const bool last = index + 1 == case_.hits.size();
            const ImpactRecord& impact = hit.impact;
            const Vec3 lineA = impact.pointM - impact.lineDirection * (impact.lineLengthM * 0.5);
            const Vec3 lineB = impact.pointM + impact.lineDirection * (impact.lineLengthM * 0.5);

            // 重い(止まっている)欠片だけを、新しい欠片ごとに分け直す。飛んでいる欠片はそのまま
            std::vector<Body> created;
            for (Body& body : bodies_) {
                if (!body.alive || !body.heavy)
                    continue;
                body.alive = false;
                const Vec3 offset = body.position - body.rest;
                std::vector<std::pair<uint32_t, uint32_t>> byPiece;  // (欠片, ボクセル)
                byPiece.reserve(body.voxels.size());
                for (uint32_t v : body.voxels) {
                    byPiece.emplace_back(state.pieceOf[v], v);
                    colorOf_[v] = state.chunkOf[v];
                }
                std::ranges::sort(byPiece);
                for (size_t i = 0; i < byPiece.size();) {
                    Body piece;
                    size_t j = i;
                    while (j < byPiece.size() && byPiece[j].first == byPiece[i].first)
                        piece.voxels.push_back(byPiece[j++].second);
                    piece.rest = Centroid(piece.voxels);
                    piece.position = piece.rest + offset;
                    created.push_back(std::move(piece));
                    i = j;
                }
            }

            const uint32_t firstNew = static_cast<uint32_t>(bodies_.size());
            for (size_t b = 0; b < created.size(); ++b) {
                Body& body = created[b];
                for (uint32_t v : body.voxels)
                    bodyOf_[v] = firstNew + static_cast<uint32_t>(b);
            }

            for (size_t b = 0; b < created.size(); ++b) {
                Body& body = created[b];
                Vec3 nearest = impact.pointM;
                if (impact.line) {
                    const Vec3 ab = lineB - lineA;
                    const double t = std::clamp(Dot(body.rest - lineA, ab) / std::max(1e-12, Dot(ab, ab)), 0.0, 1.0);
                    nearest = lineA + ab * t;
                }
                const double distance = Length(body.rest - nearest);
                Vec3 away = Normalize(body.rest - nearest);
                if (Length(away) == 0)
                    away = impact.direction * -1.0;
                const double count = static_cast<double>(body.voxels.size());
                const double falloff = 1.0 / (1.0 + std::pow(distance / std::max(0.05, 0.6 * state.radiusM), 2.0));
                const double small = std::clamp(std::cbrt(8.0 / count), 0.2, 1.0);
                const double speed = speedScale_ * std::sqrt(impact.energyJ / case_.strongJ) * falloff * small;

                body.heavy = count > HEAVY_SHARE * total_ || speed < HEAVY_SPEED_MS;
                if (body.heavy) {
                    double bottom = 1e30;
                    for (uint32_t v : body.voxels)
                        bottom = std::min(bottom, VoxelCenter(v).z - object_.voxelM * 0.5);
                    if (last && bottom <= floorZ_ + 1e-6) {
                        const Vec3 flat = Normalize({away.x, away.y, 0});
                        body.velocity = flat * std::min(SLIDE_MAX_MS, 0.5 * speed);
                        body.sliding = Length(body.velocity) > 0;
                    }
                } else {
                    // 物の奥へ向く分は落とす(奥は重い欠片で塞がっている)。打った向きの逆 + 少し上へ
                    const double inward = std::max(0.0, Dot(away, impact.direction));
                    const Vec3 sideways = away - impact.direction * inward;
                    const Vec3 direction = Normalize(sideways + impact.direction * -1.0 + Vec3{0, 0, 0.35});
                    body.velocity = direction * speed;
                    body.outward = impact.direction * -1.0;
                    body.launchS = time_;
                    body.launchSpeed = speed;
                    const uint64_t hash = HashKey(impact.key, 0xA11Eull + b);
                    const Vec3 axis = Normalize({Unit(Mix64(hash)) - 0.5, Unit(Mix64(hash + 1)) - 0.5,
                                                 Unit(Mix64(hash + 2)) - 0.5});
                    const double size = std::cbrt(count) * object_.voxelM * 0.5;
                    body.spin = axis * std::min(SPIN_MAX, SPIN_FACTOR * speed / std::max(0.05, size));
                }
            }
            for (Body& body : created) {
                BuildFaces(body);
                bodies_.push_back(std::move(body));
            }
            // 別の欠片に触れる面が変わるので、残っている飛んでいない欠片は全部作り直した。飛んでいる欠片の面はそのまま
        }

        // ボクセルの中心が重い欠片の中にあるか(欠片のボクセルの 1/4 より多く入ったら当たり。角の掛かりは見逃す)
        bool HitsHeavy(const Body& body, Vec3 position, const Mat3& rotation, bool strict = false) const {
            const double vm = object_.voxelM;
            const size_t limit = strict ? 0 : body.voxels.size() / 4;
            size_t inside = 0;
            for (uint32_t v : body.voxels) {
                const Vec3 q = position + Apply(rotation, VoxelCenter(v) - body.rest);
                for (const Body* heavy : heavyList_) {
                    if (heavy == &body)
                        continue;
                    const Vec3 p = q - (heavy->position - heavy->rest);
                    const int x = static_cast<int>(std::floor(p.x / vm));
                    const int y = static_cast<int>(std::floor(p.y / vm));
                    const int z = static_cast<int>(std::floor(p.z / vm));
                    if (!object_.InRange(x, y, z))
                        continue;
                    const uint32_t owner = bodyOf_[object_.Index(x, y, z)];
                    if (owner != NO_CHUNK && &bodies_[owner] == heavy && ++inside > limit)
                        return true;
                }
            }
            return false;
        }

        double LowestPoint(const Body& body, Vec3 position, const Mat3& rotation) const {
            const double half = object_.voxelM * 0.5;
            const double reach = half * (std::abs(rotation.m[6]) + std::abs(rotation.m[7]) + std::abs(rotation.m[8]));
            double lowest = 1e30;
            for (uint32_t v : body.voxels) {
                const Vec3 q = position + Apply(rotation, VoxelCenter(v) - body.rest);
                lowest = std::min(lowest, q.z - reach);
            }
            return lowest;
        }

        static void Rub(Body& body, double dt) {
            const double horizontal = std::hypot(body.velocity.x, body.velocity.y);
            if (horizontal > 0) {
                const double reduced = std::max(0.0, horizontal - FRICTION * GRAVITY_MS2 * dt);
                body.velocity.x *= reduced / horizontal;
                body.velocity.y *= reduced / horizontal;
            }
            body.spin = body.spin * 0.96;
        }

        void Step(double dt) {
            heavyList_.clear();
            for (const Body& body : bodies_) {
                if (body.alive && body.heavy)
                    heavyList_.push_back(&body);
            }
            // 重い欠片: 床の上を滑る・支えが無ければ回らずにまっすぐ落ちる
            for (Body& body : bodies_) {
                if (!body.alive || !body.heavy)
                    continue;
                if (body.sliding) {
                    body.position = body.position + body.velocity * dt;
                    Rub(body, dt);
                    if (Length(body.velocity) < 1e-3)
                        body.sliding = false;
                }
                if (body.asleep || nextHit_ == 0)
                    continue;
                const Vec3 previous = body.position;
                const double fallSpeed = body.fallMs - GRAVITY_MS2 * dt;
                body.position.z += fallSpeed * dt;
                const double lowest = LowestPoint(body, body.position, body.rotation);
                if (lowest < floorZ_ || HitsHeavy(body, body.position, body.rotation, true)) {
                    body.position = previous;
                    if (body.fallMs > -1e-6)
                        body.asleep = true;  // 落ち始めずに支えられている
                    body.fallMs = 0;
                } else {
                    body.fallMs = fallSpeed;
                }
            }
            for (Body& body : bodies_) {
                if (!body.alive || body.heavy || body.asleep)
                    continue;
                const Vec3 previous = body.position;
                const Mat3 previousRotation = body.rotation;
                body.velocity.z -= GRAVITY_MS2 * dt;
                body.position = body.position + body.velocity * dt;
                const double angle = Length(body.spin) * dt;
                if (angle > 0)
                    body.rotation = Multiply(Rotation(Normalize(body.spin), angle), body.rotation);

                bool contact = false;
                if (!heavyList_.empty() && HitsHeavy(body, body.position, body.rotation)) {
                    body.rotation = previousRotation;
                    const double speed = Length(body.velocity);
                    const Vec3 out = previous + body.outward * (speed * dt);
                    const Vec3 vertical = {previous.x, previous.y, body.position.z};
                    if (time_ - body.launchS < 0.3 && !HitsHeavy(body, out, body.rotation)) {
                        // 飛び出す途中で穴の壁に当たった: 穴から出る向き(打った向きの逆)へ向け直す。回りは止める
                        body.position = out;
                        body.velocity = body.outward * speed;
                        body.spin = {};
                    } else if (!HitsHeavy(body, vertical, body.rotation)) {
                        // 縦だけ動かす(重い欠片の横を落ちる・上に載る)
                        body.position = vertical;
                        body.velocity.x *= -0.3;
                        body.velocity.y *= -0.3;
                        contact = true;
                    } else {
                        body.position = previous;
                        body.velocity.z = body.velocity.z < 0 ? 0 : -0.2 * body.velocity.z;
                        body.velocity.x *= -0.3;
                        body.velocity.y *= -0.3;
                        contact = true;
                    }
                }
                const double lowest = LowestPoint(body, body.position, body.rotation);
                if (lowest < floorZ_) {
                    body.position.z += floorZ_ - lowest;
                    if (body.velocity.z < 0) {
                        body.velocity.z = -BOUNCE * body.velocity.z;
                        if (body.velocity.z < 0.4)
                            body.velocity.z = 0;
                    }
                    contact = true;
                }
                if (contact) {
                    Rub(body, dt);
                    if (Length(body.velocity) < 0.05 && Length(body.spin) < 0.5) {
                        body.velocity = {};
                        body.spin = {};
                        body.asleep = true;
                    }
                }
            }
        }

        const Case& case_;
        VoxelObject object_;
        std::vector<uint32_t> colorOf_;  // ボクセルごとの色の塊
        std::vector<uint32_t> bodyOf_;   // ボクセルごとの欠片
        std::vector<Body> bodies_;
        std::vector<const Body*> heavyList_;
        double floorZ_ = 0;
        double total_ = 0;
        double speedScale_ = 2.0;
        double time_ = 0;
        size_t nextHit_ = 0;
    };

    // --- 絵 ---
    Rgb HsvToRgb(double hue, double saturation, double value) {
        const double h6 = hue * 6.0;
        const int sector = static_cast<int>(h6) % 6;
        const double f = h6 - std::floor(h6);
        const double p = value * (1 - saturation);
        const double q = value * (1 - saturation * f);
        const double t = value * (1 - saturation * (1 - f));
        double r = value;
        double g = t;
        double b = p;
        switch (sector) {
            case 1: r = q, g = value, b = p; break;
            case 2: r = p, g = value, b = t; break;
            case 3: r = p, g = q, b = value; break;
            case 4: r = t, g = p, b = value; break;
            case 5: r = value, g = p, b = q; break;
            default: break;
        }
        return {static_cast<uint8_t>(r * 255), static_cast<uint8_t>(g * 255), static_cast<uint8_t>(b * 255)};
    }

    // image_out.cpp の斜めの図と同じ色
    Rgb LabelColor(uint32_t label) {
        const uint64_t hash = HashKey(0xC4A1ull, label);
        return HsvToRgb(Unit(Mix64(hash)), 0.45 + 0.4 * Unit(Mix64(hash + 1)), 0.72 + 0.25 * Unit(Mix64(hash + 2)));
    }

    Rgb Shade(Rgb color, double factor) {
        auto scale = [&](uint8_t c) {
            return static_cast<uint8_t>(std::clamp(c * factor, 0.0, 255.0));
        };
        return {scale(color.r), scale(color.g), scale(color.b)};
    }

    struct Camera {
        Vec3 view = Normalize({-1.0, 1.45, -1.05});  // image_out.cpp の斜めの図と同じ向き
        Vec3 right;
        Vec3 up;
        double minX = 1e30;
        double maxX = -1e30;
        double minY = 1e30;
        double maxY = -1e30;
        double scale = 1;
        double left = 0;
        double top = 0;

        Camera() {
            right = Normalize(Cross(view, {0, 0, 1}));
            up = Cross(right, view);
        }

        void Include(Vec3 p) {
            minX = std::min(minX, Dot(p, right));
            maxX = std::max(maxX, Dot(p, right));
            minY = std::min(minY, Dot(p, up));
            maxY = std::max(maxY, Dot(p, up));
        }

        void Fit(int width, int height) {
            const double margin = 14;
            scale = std::min((width - 2 * margin) / std::max(1e-6, maxX - minX),
                             (height - CAPTION_PX - 2 * margin) / std::max(1e-6, maxY - minY));
            left = (width - (maxX - minX) * scale) * 0.5;
            top = CAPTION_PX + (height - CAPTION_PX - (maxY - minY) * scale) * 0.5;
        }

        std::pair<double, double> Project(Vec3 p) const {
            return {left + (Dot(p, right) - minX) * scale, top + (maxY - Dot(p, up)) * scale};
        }
    };

    void IncludeBodies(Camera& camera, const World& world) {
        for (const Body& body : world.Bodies()) {
            if (!body.alive)
                continue;
            const auto& [lo, hi] = body.localBounds;
            for (int k = 0; k < 8; ++k) {
                const Vec3 corner = {(k & 1) != 0 ? hi.x : lo.x, (k & 2) != 0 ? hi.y : lo.y, (k & 4) != 0 ? hi.z : lo.z};
                camera.Include(body.position + Apply(body.rotation, corner));
            }
        }
    }

    void DrawDisc(Image& image, double cx, double cy, double radius, Rgb color) {
        const int r = static_cast<int>(std::ceil(radius));
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if (dx * dx + dy * dy <= radius * radius)
                    image.Set(static_cast<int>(cx) + dx, static_cast<int>(cy) + dy, color);
            }
        }
    }

    void DrawSegment(Image& image, double x0, double y0, double x1, double y1, double width, Rgb color) {
        const int steps = std::max(1, static_cast<int>(std::hypot(x1 - x0, y1 - y0)));
        for (int i = 0; i <= steps; ++i) {
            const double t = static_cast<double>(i) / steps;
            DrawDisc(image, x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, width, color);
        }
    }

    // image_out.cpp の RasterQuad と同じ(面ごとの奥行きで前後)
    void RasterQuad(Image& image, std::vector<double>& depth, const std::array<std::pair<double, double>, 4>& p,
                    double faceDepth, Rgb color) {
        double area = 0;
        for (size_t i = 0; i < 4; ++i)
            area += p[i].first * p[(i + 1) % 4].second - p[(i + 1) % 4].first * p[i].second;
        const double sign = area >= 0 ? 1.0 : -1.0;
        double minX = p[0].first;
        double maxX = p[0].first;
        double minY = p[0].second;
        double maxY = p[0].second;
        for (const auto& [x, y] : p) {
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
        const int x0 = std::max(0, static_cast<int>(std::floor(minX)));
        const int x1 = std::min(image.width - 1, static_cast<int>(std::ceil(maxX)));
        const int y0 = std::max(0, static_cast<int>(std::floor(minY)));
        const int y1 = std::min(image.height - 1, static_cast<int>(std::ceil(maxY)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                bool inside = true;
                for (size_t i = 0; i < 4 && inside; ++i) {
                    const auto& a = p[i];
                    const auto& b = p[(i + 1) % 4];
                    const double edge = (b.first - a.first) * (y + 0.5 - a.second) - (b.second - a.second) * (x + 0.5 - a.first);
                    inside = sign * edge >= -0.01;
                }
                const size_t pixel = static_cast<size_t>(y) * static_cast<size_t>(image.width) + static_cast<size_t>(x);
                if (!inside || faceDepth >= depth[pixel])
                    continue;
                depth[pixel] = faceDepth;
                image.Set(x, y, color);
            }
        }
    }

    // 床(市松 0.25 m)。奥行きの欄も返す
    Image DrawFloor(const Camera& camera, int width, int height, double floorZ, std::vector<double>& depth) {
        Image image(width, height, BACKGROUND);
        depth.assign(static_cast<size_t>(width) * height, std::numeric_limits<double>::max());
        for (int py = CAPTION_PX; py < height; ++py) {
            for (int px = 0; px < width; ++px) {
                const double u = camera.minX + (px + 0.5 - camera.left) / camera.scale;
                const double v = camera.maxY - (py + 0.5 - camera.top) / camera.scale;
                const Vec3 onPlane = camera.right * u + camera.up * v;
                const double s = (floorZ - onPlane.z) / camera.view.z;
                const Vec3 p = onPlane + camera.view * s;
                const bool dark = ((static_cast<int>(std::floor(p.x / 0.25)) + static_cast<int>(std::floor(p.y / 0.25))) & 1) != 0;
                image.Set(px, py, dark ? Rgb{214, 212, 206} : Rgb{232, 230, 225});
                depth[static_cast<size_t>(py) * width + px] = s;
            }
        }
        return image;
    }

    Image DrawFrame(const Camera& camera, const World& world, const Image& floor, const std::vector<double>& floorDepth,
                    const Case& c, double timeS) {
        Image image = floor;
        std::vector<double> depth = floorDepth;
        const VoxelObject& object = world.Object();
        const double half = object.voxelM * 0.5;
        const Vec3 light = Normalize({0.35, -0.75, 1.0});

        // 宙にある軽い欠片の影(真下の床を暗く)
        std::vector<uint8_t> shadow(static_cast<size_t>(image.width) * image.height, 0);
        const double shadowRadius = std::max(1.0, half * camera.scale * 1.1);
        for (const Body& body : world.Bodies()) {
            if (!body.alive || body.heavy)
                continue;
            for (uint32_t v : body.voxels) {
                int x = 0;
                int y = 0;
                int z = 0;
                object.Decode(v, x, y, z);
                const Vec3 q = body.position + Apply(body.rotation, object.Center(x, y, z) - body.rest);
                if (q.z < world.FloorZ() + half * 1.5)
                    continue;
                const auto [sx, sy] = camera.Project({q.x, q.y, world.FloorZ()});
                const int r = static_cast<int>(std::ceil(shadowRadius));
                for (int dy = -r; dy <= r; ++dy) {
                    for (int dx = -r; dx <= r; ++dx) {
                        const int px = static_cast<int>(sx) + dx;
                        const int py = static_cast<int>(sy) + dy;
                        if (px >= 0 && py >= CAPTION_PX && px < image.width && py < image.height)
                            shadow[static_cast<size_t>(py) * image.width + px] = 1;
                    }
                }
            }
        }
        for (int py = 0; py < image.height; ++py) {
            for (int px = 0; px < image.width; ++px) {
                const size_t i = static_cast<size_t>(py) * image.width + px;
                if (shadow[i] == 0)
                    continue;
                const size_t o = i * 3;
                image.rgb[o] = static_cast<uint8_t>(image.rgb[o] * 0.78);
                image.rgb[o + 1] = static_cast<uint8_t>(image.rgb[o + 1] * 0.78);
                image.rgb[o + 2] = static_cast<uint8_t>(image.rgb[o + 2] * 0.78);
            }
        }

        for (const Body& body : world.Bodies()) {
            if (!body.alive)
                continue;
            for (const LocalFace& face : body.faces) {
                const Vec3 normal = Apply(body.rotation, face.normal);
                if (Dot(normal, camera.view) >= 0)
                    continue;
                std::array<std::pair<double, double>, 4> corners;
                Vec3 center;
                for (size_t i = 0; i < 4; ++i) {
                    const Vec3 p = body.position + Apply(body.rotation, face.corners[i]);
                    center = center + p * 0.25;
                    corners[i] = camera.Project(p);
                }
                const double lambert = std::max(0.0, Dot(normal, light));
                const double factor = (0.5 + 0.5 * lambert) * (face.fracture ? 0.85 : 1.0);
                RasterQuad(image, depth, corners, Dot(center, camera.view), Shade(LabelColor(face.chunk), factor));
            }
        }

        // 当たる瞬間の印(打つ 0.15 秒前から 0.35 秒後まで)
        for (const Hit& hit : c.hits) {
            if (timeS < hit.timeS - 0.15 || timeS > hit.timeS + 0.35)
                continue;
            const ImpactRecord& impact = hit.impact;
            const auto [px, py] = camera.Project(impact.pointM);
            if (impact.line) {
                const auto [ax, ay] = camera.Project(impact.pointM - impact.lineDirection * (impact.lineLengthM * 0.5));
                const auto [bx, by] = camera.Project(impact.pointM + impact.lineDirection * (impact.lineLengthM * 0.5));
                DrawSegment(image, ax, ay, bx, by, 1.8, MARK);
            }
            const double grow = timeS < hit.timeS ? 1.0 : 1.0 + 4.0 * (timeS - hit.timeS);  // 打った後は輪が広がる
            for (int step = 0; step < 120; ++step) {
                const double angle = step * (6.283185307179586 / 120);
                DrawDisc(image, px + 10 * grow * std::cos(angle), py + 10 * grow * std::sin(angle), 1.3, MARK);
            }
            DrawDisc(image, px, py, 2.5, MARK);
        }
        return image;
    }

    struct AnimOptions {
        fs::path outputDirectory = ".";
        std::string only;
        int width = 576;
        int height = 432;
        int fps = 25;
        bool debug = false;  // 欠片ごとの動いた距離を出す
    };

    fs::path EnvironmentOutput() {
#ifdef _MSC_VER
        char* value = nullptr;
        size_t length = 0;
        if (_dupenv_s(&value, &length, "BICAMERAL_OUT") != 0 || value == nullptr)
            return ".";
        fs::path path = value;
        std::free(value);
        return path;
#else
        const char* value = std::getenv("BICAMERAL_OUT");
        return value != nullptr ? fs::path(value) : fs::path(".");
#endif
    }

    AnimOptions ParseOptions(int argc, char** argv) {
        AnimOptions options;
        options.outputDirectory = EnvironmentOutput();
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--out" && i + 1 < argc)
                options.outputDirectory = argv[++i];
            else if (arg == "--only" && i + 1 < argc)
                options.only = argv[++i];
            else if (arg == "--size" && i + 2 < argc) {
                options.width = std::max(64, std::atoi(argv[++i]));
                options.height = std::max(64, std::atoi(argv[++i]));
            } else if (arg == "--fps" && i + 1 < argc)
                options.fps = std::max(1, std::atoi(argv[++i]));
            else if (arg == "--debug")
                options.debug = true;
        }
        return options;
    }

    void RenderCase(const Case& c, const AnimOptions& options) {
        const int frames = static_cast<int>(std::lround(c.seconds * options.fps));
        const double frameS = 1.0 / options.fps;
        const double dt = frameS / SUBSTEPS;

        // 1 回目: 全部のフレームが収まる写し方を決める(同じ入力で同じ動き)
        Camera camera;
        {
            World world(c);
            for (int f = 0; f < frames; ++f) {
                world.AdvanceTo(f * frameS, dt);
                IncludeBodies(camera, world);
            }
        }
        camera.Fit(options.width, options.height);

        // 2 回目: 描く
        const fs::path directory = options.outputDirectory / c.name;
        fs::create_directories(directory);
        World world(c);
        std::vector<double> floorDepth;
        const Image floor = DrawFloor(camera, options.width, options.height, world.FloorZ(), floorDepth);
        for (int f = 0; f < frames; ++f) {
            world.AdvanceTo(f * frameS, dt);
            WritePng(DrawFrame(camera, world, floor, floorDepth, c, f * frameS), directory / std::format("f_{:03d}.png", f));
        }

        std::ofstream info(directory / "info.txt");
        size_t heavy = 0;
        for (const Body& body : world.Bodies()) {
            heavy += body.alive && body.heavy ? 1 : 0;
            if (options.debug && body.alive)
                std::printf("  body n=%zu heavy=%d moved=%.3f z=%.3f asleep=%d v0=%.2f\n", body.voxels.size(), body.heavy ? 1 : 0,
                            Length(body.position - body.rest), body.position.z, body.asleep ? 1 : 0, body.launchSpeed);
        }
        info << std::format("case={} frames={} fps={} seconds={:.2f} pieces={} light={} heavy={} radius_m={:.3f}\n", c.name,
                            frames, options.fps, c.seconds, c.states.back().pieces, world.LightCount(), heavy,
                            c.states.back().radiusM);
        std::printf("%s: %d frames, pieces %u (light %zu / heavy %zu)\n", c.name.c_str(), frames, c.states.back().pieces,
                    world.LightCount(), heavy);
    }

}  // namespace

int main(int argc, char** argv) {
    const AnimOptions options = ParseOptions(argc, argv);
    fs::create_directories(options.outputDirectory);
    const std::vector<Case> cases = MakeCases();
    for (const Case& c : cases) {
        if (!options.only.empty() && c.name != options.only)
            continue;
        RenderCase(c, options);
    }
    std::printf("done -> %s\n", options.outputDirectory.string().c_str());
    return 0;
}
