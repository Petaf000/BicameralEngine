// physics_scene.cpp — 物理の原理の確認の場面(physics_scene.h)。乱数は FxHash64(R6)なので、同じ種からは同じ場面になる。
#include "sim/physics_scene.h"

#include <algorithm>

#include "common/fixed.hlsli"
#include "common/units.hlsli"

namespace bicameral::sim {

    namespace {

        using namespace bicameral::fx;

        constexpr int64_t METER = (int64_t)1 << POSITION_FRACTION_BITS;
        constexpr uint64_t MILLIGRAMS_PER_KG = 1000000;

        // --- 乱数の用途(FxHash64)---
        constexpr uint32_t PURPOSE_SIZE = 0x50480001u;
        constexpr uint32_t PURPOSE_DENSITY = 0x50480002u;
        constexpr uint32_t PURPOSE_ANGLE = 0x50480003u;
        constexpr uint32_t PURPOSE_JITTER = 0x50480004u;

        // 辺の長さ(mm)から半分の辺(2^-20 m)
        int64_t HalfExtentFromMillimeters(int64_t sideMillimeters) {
            return (sideMillimeters * METER) / 2000;
        }

        // 地面: 100 m 四方・厚さ 1 m、上の面が y = 0
        PhysicsSceneBody MakeGround() {
            return {
                .halfExtent = {50 * METER, METER / 2, 50 * METER},
                .position = {0, -METER / 2, 0},
            };
        }

        // 立方体(辺 1 m)を、底が y = bottom(2^-20 m)になる高さに置く
        PhysicsSceneBody MakeMeterCube(uint64_t massKg, int64_t bottom) {
            return {
                .halfExtent = {METER / 2, METER / 2, METER / 2},
                .massMilligrams = massKg * MILLIGRAMS_PER_KG,
                .position = {0, bottom + METER / 2, 0},
            };
        }

        // Q1.30 の四元数の積 a × b
        std::array<int32_t, 4> MultiplyQuaternion(const std::array<int32_t, 4>& a, const std::array<int32_t, 4>& b) {
            const auto product = [](int32_t x, int32_t y) {
                return (int64_t)x * y;
            };
            const int64_t x = product(a[3], b[0]) + product(a[0], b[3]) + product(a[1], b[2]) - product(a[2], b[1]);
            const int64_t y = product(a[3], b[1]) - product(a[0], b[2]) + product(a[1], b[3]) + product(a[2], b[0]);
            const int64_t z = product(a[3], b[2]) + product(a[0], b[1]) - product(a[1], b[0]) + product(a[2], b[3]);
            const int64_t w = product(a[3], b[3]) - product(a[0], b[0]) - product(a[1], b[1]) - product(a[2], b[2]);

            return {(int32_t)(x >> 30), (int32_t)(y >> 30), (int32_t)(z >> 30), (int32_t)(w >> 30)};
        }

        // 軸(0 = x, 1 = y, 2 = z)まわりに angle(1 周 = 2^32)回す四元数
        std::array<int32_t, 4> AxisRotation(uint32_t axis, uint32_t angle) {
            const FxSinCos halfAngle = FxSinCosTurn32(angle / 2);
            std::array<int32_t, 4> rotation{0, 0, 0, halfAngle.cosine};
            rotation[axis] = halfAngle.sine;

            return rotation;
        }

        // 乱数の向き(y → x → z の順に回す)
        std::array<int32_t, 4> RandomRotation(uint64_t seed, uint64_t id) {
            const auto angle = [&](uint32_t axis) {
                return (uint32_t)FxHash64(seed, axis, id, PURPOSE_ANGLE);
            };
            const auto yaw = AxisRotation(1, angle(1));
            const auto pitch = AxisRotation(0, angle(0));
            const auto roll = AxisRotation(2, angle(2));

            return MultiplyQuaternion(roll, MultiplyQuaternion(pitch, yaw));
        }

        // 囲い: 内側 3 m 四方、壁は厚さ 0.2 m・高さ 3 m。番号 0 の壁(+x)を後で消す
        void AddPen(PhysicsScene& scene, uint64_t removeTick) {
            constexpr int64_t INNER_HALF = 3 * METER / 2;
            constexpr int64_t THICK_HALF = METER / 10;
            constexpr int64_t HEIGHT_HALF = 3 * METER / 2;
            constexpr int64_t OFFSET = INNER_HALF + THICK_HALF;
            constexpr int64_t LONG_HALF = INNER_HALF + 2 * THICK_HALF;

            const std::array<PhysicsSceneBody, 4> walls{{
                {.halfExtent = {THICK_HALF, HEIGHT_HALF, LONG_HALF}, .position = {OFFSET, HEIGHT_HALF, 0}},
                {.halfExtent = {THICK_HALF, HEIGHT_HALF, LONG_HALF}, .position = {-OFFSET, HEIGHT_HALF, 0}},
                {.halfExtent = {LONG_HALF, HEIGHT_HALF, THICK_HALF}, .position = {0, HEIGHT_HALF, OFFSET}},
                {.halfExtent = {LONG_HALF, HEIGHT_HALF, THICK_HALF}, .position = {0, HEIGHT_HALF, -OFFSET}},
            }};

            for (const PhysicsSceneBody& wall : walls)
                scene.bodies.push_back(wall);

            scene.bodies[scene.bodies.size() - 4].removeTick = removeTick;
        }

        // 落とす箱 1 つ: 辺 250〜1000 mm、密度は木(300 kg/m³)か岩(2700 kg/m³)
        PhysicsSceneBody MakeFallingBox(uint64_t seed, uint64_t index) {
            std::array<int64_t, 3> sideMillimeters{};
            for (uint32_t axis = 0; axis < 3; ++axis)
                sideMillimeters[axis] = 250 + FxRandomBelow(FxHash64(seed, axis, index, PURPOSE_SIZE), 751);

            const bool isRock = FxRandomBelow(FxHash64(seed, 0, index, PURPOSE_DENSITY), 2) == 1;
            const uint64_t densityKgPerCubicMeter = isRock ? 2700 : 300;
            const auto volumeCubicMillimeters = (uint64_t)(sideMillimeters[0] * sideMillimeters[1] *
                                                           sideMillimeters[2]);

            // 落とす場所: 4 か所を対角に跳びながら回り、少しずらす(±5 cm)。
            // 続けて落とす 2 つは対角(1.98 m 離れる)、2 つ前は隣(1.4 m)だが 0.5 s 先に落ちているので、外接球(半径 0.87 m)が重ならない
            constexpr std::array<std::array<int64_t, 2>, 4> COLUMNS{{{1, 1}, {-1, -1}, {-1, 1}, {1, -1}}};
            const auto& column = COLUMNS[index % 4];
            const auto jitter = [&](uint32_t axis) {
                return (int64_t)FxRandomBelow(FxHash64(seed, axis, index, PURPOSE_JITTER), (uint32_t)(METER / 10)) -
                       METER / 20;
            };

            return {
                .halfExtent = {HalfExtentFromMillimeters(sideMillimeters[0]),
                               HalfExtentFromMillimeters(sideMillimeters[1]),
                               HalfExtentFromMillimeters(sideMillimeters[2])},
                .massMilligrams = densityKgPerCubicMeter * volumeCubicMillimeters / 1000,
                .position = {column[0] * 7 * METER / 10 + jitter(0), 7 * METER, column[1] * 7 * METER / 10 + jitter(2)},
                .rotation = RandomRotation(seed, index),
            };
        }

        // --- ジョイントの場面(T-1556)---
        constexpr std::array<int64_t, 6> BALL_JOINT = {SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD, 0, 0, 0};
        constexpr std::array<int64_t, 6> WELD_JOINT = {SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD,
                                                       SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD};
        constexpr int64_t CENTIMETER = METER / 100;
        constexpr uint64_t JOINT_SCENE_TICKS = (uint64_t)10 * TICKS_PER_SECOND;

        // 動かない留め具(辺 0.1 m)
        PhysicsSceneBody MakeAnchor(int64_t x, int64_t y) {
            return {.halfExtent = {5 * CENTIMETER, 5 * CENTIMETER, 5 * CENTIMETER}, .position = {x, y, 0}};
        }

    }  // namespace

    PhysicsScene MakeStackScene() {
        PhysicsScene scene{.name = "stack", .tickCount = (uint64_t)60 * TICKS_PER_SECOND};
        scene.bodies.push_back(MakeGround());

        for (int64_t level = 0; level < 10; ++level)
            scene.bodies.push_back(MakeMeterCube(500, level * METER));

        return scene;
    }

    PhysicsScene MakeLayoutPhysicsScene(const WorldLayout& layout) {
        constexpr int64_t MILLIMETERS_PER_METER = 1000;
        constexpr uint64_t MILLIGRAMS_PER_GRAM = 1000;

        PhysicsScene scene{.name = "world_layout", .tickCount = (uint64_t)60 * TICKS_PER_SECOND};
        for (const WorldBodyDefinition& body : layout.bodies) {
            PhysicsSceneBody sceneBody{.massMilligrams = body.massGrams * MILLIGRAMS_PER_GRAM};
            for (uint32_t axis = 0; axis < 3; ++axis) {
                sceneBody.halfExtent[axis] = HalfExtentFromMillimeters(body.sizeMillimeters[axis]);
                sceneBody.position[axis] = (body.positionMillimeters[axis] * METER) / MILLIMETERS_PER_METER;
            }

            scene.bodies.push_back(sceneBody);
        }

        return scene;
    }

    PhysicsScene MakeMassRatioScene() {
        PhysicsScene scene{.name = "mass_ratio", .tickCount = (uint64_t)10 * TICKS_PER_SECOND};
        scene.bodies.push_back(MakeGround());
        scene.bodies.push_back(MakeMeterCube(1, 0));
        scene.bodies.push_back(MakeMeterCube(100, METER));

        return scene;
    }

    PhysicsScene MakePileScene(uint64_t seed) {
        // 0.25 s ごとに 1 つ落とす(50 個で 12.5 s)→ 16 s で壁を消す → 30 s まで
        constexpr uint64_t BOX_COUNT = 50;
        constexpr uint64_t SPAWN_INTERVAL_TICKS = 15;
        constexpr uint64_t REMOVE_TICK = (uint64_t)16 * TICKS_PER_SECOND;

        PhysicsScene scene{.name = "pile", .tickCount = (uint64_t)30 * TICKS_PER_SECOND};
        scene.bodies.push_back(MakeGround());
        AddPen(scene, REMOVE_TICK);

        for (uint64_t index = 0; index < BOX_COUNT; ++index) {
            PhysicsSceneBody box = MakeFallingBox(seed, index);
            box.spawnTick = index * SPAWN_INTERVAL_TICKS;
            scene.bodies.push_back(box);
        }

        return scene;
    }

    PhysicsScene MakePendulumScene() {
        PhysicsScene scene{.name = "pendulum", .tickCount = JOINT_SCENE_TICKS};
        scene.bodies.push_back(MakeGround());
        scene.bodies.push_back(MakeAnchor(0, 3 * METER));
        scene.bodies.push_back({
            .halfExtent = {10 * CENTIMETER, 10 * CENTIMETER, 10 * CENTIMETER},
            .massMilligrams = 10 * MILLIGRAMS_PER_KG,
            .position = {METER, 3 * METER, 0},
        });
        scene.joints.push_back({.bodyA = 1, .bodyB = 2, .localB = {-METER, 0, 0}, .stiffness = BALL_JOINT});

        return scene;
    }

    PhysicsScene MakeChainScene() {
        constexpr uint32_t LINK_COUNT = 10;
        constexpr int64_t LINK_HALF = 15 * CENTIMETER;

        PhysicsScene scene{.name = "chain", .tickCount = JOINT_SCENE_TICKS};
        scene.bodies.push_back(MakeGround());
        scene.bodies.push_back(MakeAnchor(0, 5 * METER));
        for (uint32_t link = 0; link < LINK_COUNT; ++link) {
            scene.bodies.push_back({
                .halfExtent = {LINK_HALF, 3 * CENTIMETER, 3 * CENTIMETER},
                .massMilligrams = 2 * MILLIGRAMS_PER_KG,
                .position = {LINK_HALF + 2 * LINK_HALF * link, 5 * METER, 0},
            });

            // 留め具の真ん中 → 1 本目の左の端 / 前の棒の右の端 → この棒の左の端
            const uint32_t previous = link + 1;
            const int64_t previousEnd = link == 0 ? 0 : LINK_HALF;
            scene.joints.push_back({.bodyA = previous,
                                    .bodyB = link + 2,
                                    .localA = {previousEnd, 0, 0},
                                    .localB = {-LINK_HALF, 0, 0},
                                    .stiffness = BALL_JOINT});
        }

        return scene;
    }

    namespace {

        // 橋の場面の共通(MakeBridgeScene・MakeBridgeBreakScene)。middle は板どうしのジョイントの強さを入れる元、
        // pillar は柱と板のジョイントの行の硬さ
        PhysicsScene MakeBridge(std::string name, uint64_t boxMilligrams, const PhysicsSceneJoint& middle,
                                const std::array<int64_t, 6>& pillar) {
            constexpr int64_t PILLAR_HALF_X = 10 * CENTIMETER;
            constexpr int64_t PILLAR_HALF_Y = METER / 2;
            constexpr int64_t PLANK_HALF_X = METER / 2;
            constexpr int64_t PLANK_HALF_Y = 25 * METER / 1000;
            constexpr int64_t DECK_Y = 2 * PILLAR_HALF_Y + PLANK_HALF_Y;  // 板の真ん中の高さ(柱の上の面に載せる)
            // 板どうしの曲げ(y・z の回り)の硬さ 5000 N·m/rad(有限の行を通す。ねじれは硬い)
            constexpr int64_t BEND_STIFFNESS = 5000 * 256;
            constexpr std::array<int64_t, 6> MIDDLE_JOINT = {SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD,
                                                             SCENE_JOINT_HARD, BEND_STIFFNESS,   BEND_STIFFNESS};

            PhysicsScene scene{.name = std::move(name), .tickCount = JOINT_SCENE_TICKS};
            scene.bodies.push_back(MakeGround());
            for (const int64_t side : {-1, 1}) {
                scene.bodies.push_back({
                    .halfExtent = {PILLAR_HALF_X, PILLAR_HALF_Y, 20 * CENTIMETER},
                    .position = {side * (2 * PLANK_HALF_X + PILLAR_HALF_X), PILLAR_HALF_Y, 0},
                });
            }

            for (const int64_t side : {-1, 1}) {
                scene.bodies.push_back({
                    .halfExtent = {PLANK_HALF_X, PLANK_HALF_Y, 15 * CENTIMETER},
                    .massMilligrams = 20 * MILLIGRAMS_PER_KG,
                    .position = {side * PLANK_HALF_X, DECK_Y, 0},
                });
            }

            scene.bodies.push_back({
                .halfExtent = {15 * CENTIMETER, 15 * CENTIMETER, 15 * CENTIMETER},
                .massMilligrams = boxMilligrams,
                .position = {METER / 4, 2 * METER, 0},
                .spawnTick = TICKS_PER_SECOND,
            });

            // 左の柱(1)→ 左の板(3)→ 右の板(4)→ 右の柱(2)。留める点は柱の上の面の内側の縁・板の端
            const int64_t pillarTopToDeck = PILLAR_HALF_Y + PLANK_HALF_Y;
            scene.joints.push_back({.bodyA = 1,
                                    .bodyB = 3,
                                    .localA = {PILLAR_HALF_X, pillarTopToDeck, 0},
                                    .localB = {-PLANK_HALF_X, 0, 0},
                                    .stiffness = pillar});
            PhysicsSceneJoint joint = middle;
            joint.bodyA = 3;
            joint.bodyB = 4;
            joint.localA = {PLANK_HALF_X, 0, 0};
            joint.localB = {-PLANK_HALF_X, 0, 0};
            joint.stiffness = MIDDLE_JOINT;
            scene.joints.push_back(joint);
            scene.joints.push_back({.bodyA = 4,
                                    .bodyB = 2,
                                    .localA = {PLANK_HALF_X, 0, 0},
                                    .localB = {-PILLAR_HALF_X, pillarTopToDeck, 0},
                                    .stiffness = pillar});

            return scene;
        }

    }  // namespace

    PhysicsScene MakeBridgeScene() {
        return MakeBridge("bridge", 30 * MILLIGRAMS_PER_KG, {}, WELD_JOINT);
    }

    // 柱と板は z の回り(縦の面の曲げ)だけ自由な蝶番。板どうしのジョイントが曲げを受け持つ(柱を固めると板 2 枚がそれぞれ
    // 片持ちの梁になり、真ん中はほとんど力を受けない)。曲げの強さ 400 N·m: 板 2 枚の重さだけで真ん中の曲げ wL²/8 ≈ 98 N·m
    // (力の比 0.25 < θ 0.5)、200 kg の箱が x = 0.25 m に載ると約 0.375 × 1960 + 98 ≈ 830 N·m(2 倍)。T-1570
    PhysicsScene MakeBridgeBreakScene() {
        constexpr std::array<int64_t, 6> HINGE_Z = {SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD,
                                                    SCENE_JOINT_HARD, SCENE_JOINT_HARD, 0};
        return MakeBridge("bridge_break", 200 * MILLIGRAMS_PER_KG, {.breakTorque = (int64_t)400 << 16}, HINGE_Z);
    }

    PhysicsScene MakeBridgeBreakMaterialScene() {
        constexpr std::array<int64_t, 6> HINGE_Z = {SCENE_JOINT_HARD, SCENE_JOINT_HARD, SCENE_JOINT_HARD,
                                                    SCENE_JOINT_HARD, SCENE_JOINT_HARD, 0};
        constexpr int64_t STRENGTH_PA = 3200000;

        // 板の断面(MakeBridge の板と同じ: 奥行き 2 × 15 cm・厚さ 2 × 2.5 cm)
        const PhysicsJointSection section = MakeRectangleJointSection(2 * 15 * (METER / 100), 2 * (25 * METER / 1000));
        const PhysicsSceneJoint middle{
            .material = {.strengthPa = STRENGTH_PA, .sectionArea = section.area, .sectionModulus = section.modulus}};
        return MakeBridge("bridge_break_material", 200 * MILLIGRAMS_PER_KG, middle, HINGE_Z);
    }

    PhysicsJointSection MakeRectangleJointSection(int64_t width, int64_t height) {
        if (width <= 0 || height <= 0)
            return {};

        // 長さは 2^-20 m なので b × h は 2^-40 m²、b × h × min ÷ 6 は 2^-60 m³ → 2^-48 m³ へ 2^12 で割る
        const auto area = (uint64_t)width * (uint64_t)height;
        const FxU128 cubic = FxMulU64Full(area, (uint64_t)std::min(width, height));
        constexpr uint64_t MODULUS_DIVISOR = (uint64_t)6 << 12;
        if (cubic.hi >= MODULUS_DIVISOR || area > (uint64_t)INT64_MAX)
            return {};

        const uint64_t modulus = FxDivU128By64(cubic, MODULUS_DIVISOR).quotient;
        return {.area = (int64_t)area, .modulus = modulus > (uint64_t)INT64_MAX ? 0 : (int64_t)modulus};
    }

    PhysicsScene MakeWallScene() {
        // れんが 1 個: 幅 1 m・高さ 0.5 m・奥行き 1 m・500 kg。段ごとに横に半分ずらし、同じ段のれんがの間は 10 cm 空ける
        // (横どうしは触れず、上下の 2 個ずつと触れて全部が 1 つの島になる)
        constexpr int64_t COLUMNS = 20;
        constexpr int64_t ROWS = 15;
        constexpr int64_t HALF_WIDTH = METER / 2;
        constexpr int64_t HALF_HEIGHT = METER / 4;
        constexpr int64_t PITCH = METER + METER / 10;

        PhysicsScene scene{.name = "wall", .tickCount = (uint64_t)5 * TICKS_PER_SECOND};
        scene.bodies.push_back(MakeGround());
        for (int64_t row = 0; row < ROWS; ++row) {
            const int64_t shift = (row % 2) * PITCH / 2;
            for (int64_t column = 0; column < COLUMNS; ++column) {
                scene.bodies.push_back({
                    .halfExtent = {HALF_WIDTH, HALF_HEIGHT, HALF_WIDTH},
                    .massMilligrams = 500 * MILLIGRAMS_PER_KG,
                    .position = {(column - COLUMNS / 2) * PITCH + shift, row * 2 * HALF_HEIGHT + HALF_HEIGHT, 0},
                });
            }
        }

        return scene;
    }

}  // namespace bicameral::sim
