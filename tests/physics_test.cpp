// physics_test.cpp — 整数の AVBD(T-0016 研究 R-PHYS-1、08 §6)の CPU のテスト。
//   math: 128bit の平方根が厳密 / 6×6 の解(2 の冪の対称スケーリング + Q62 の Cholesky)が、値の幅の広い行列でも
//         double の解と 1e-6 以内(硬さ M/h²〜M/h² × 2^20 と質量の項が混ざる行列を真似る)
//   energy: 散逸の帳簿(T-0519)。落とした物・滑る物で、失った力学的エネルギーと帳簿の散逸がビット単位で同じで、量が m g h・½ m v² と合う
//   joints: ジョイント(T-1556)。振り子・鎖 10 本・板 2 枚の橋で、留める点が離れない・振れる・橋が箱を支えて止まる・2 回の実行で一致
//   joint_break: ジョイントの傷みと切れ(T-1570)。力の比が θ を超えると傷みが進んで後から切れる・強さ以上ですぐ切れる・
//         切れる橋(100 kg の箱)で板どうしのジョイントが箱で切れ、切れる前は板どうしの接触が無く、切れた後にできる
//   joint_strength: ジョイントの強さを材料の強さと断面から(T-1621・D-761)。手の計算 σA・σA/2・σS と一致・直接の値はそのまま・
//         書き間違い(負・欠け・両方の書き方・桁あふれ)は理由の文で止まる・直接の値で書き直した場面とハッシュが同じ・材料で書いた橋が箱で切れる
//   rolling: 転がりの抵抗(T-1555・D-748)。丸めた凸の柱は係数 0.5 で立ったまま・0 で倒れる・箱の柱には効かない
//   convex: 丸めた凸の当たり(T-1586)。凸包の数・角のある凸の立方体が箱と同じ所に止まる・丸めた立方体が丸めの分外に止まる・
//         丸めの印・丸めた凸の山が地面を抜けない・2 回の実行で一致
//   objects: 物の連立(T-1555 本 4・(B2))。整数のブロックの LDLᵀ が double の解と合う・物の無い場面はハッシュが変わらない・
//         鎖と橋を物にまとめて解いても離れない・止まる・2 回の実行で一致
//   scene <名前>: 場面(stack・mass_ratio・pile)を整数で走らせ、チケットの基準を判定する。
//         同じ場面をもう 1 回(最初の 600 刻み)走らせて、60 刻みごとの状態のハッシュが一致する(決定性)
// 判定のための量(エネルギー・速さ・傾き)は double で計算する(テストだけ。シミュは整数)。
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/physics_math.hlsli"
#include "core/log.h"
#include "core/singleton.h"
#include "sim/physics_convex.h"
#include "sim/physics_object.h"
#include "sim/physics_scene.h"
#include "sim/physics_world.h"
#include "sim/world_physics.h"
#include "standard_world_physics.h"

using namespace bicameral;
using namespace bicameral::physics;

namespace {

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        Log(Channel::Physics, Level::Error, "FAILED: {}", text);
        ++failureCount;
    }

    // テストの中だけの乱数(決まった列)
    struct TestRandom {
        uint64_t state = 1;

        uint64_t Next() {
            state = FxMix64(state + FX_GOLDEN_GAMMA);
            return state;
        }

        double Unit() { return (double)(Next() >> 11) / 9007199254740992.0; }
    };

    // --- math ---------------------------------------------------------------------------------
    void TestSqrt128() {
        TestRandom random;
        for (int i = 0; i < 20000; ++i) {
            const uint32_t bits = (uint32_t)(random.Next() % 126) + 1;
            FxU128 value = {.hi = random.Next(), .lo = random.Next()};
            if (bits <= 64) {
                value.hi = 0;
                value.lo = bits == 64 ? value.lo : value.lo & ((1ull << bits) - 1);
            } else
                value.hi &= (1ull << (bits - 64)) - 1;

            const uint64_t root = PxSqrtU128(value);
            const FxU128 square = FxMulU64Full(root, root);
            const FxU128 next = FxMulU64Full(root + 1, root + 1);
            const bool notAbove = square.hi < value.hi || (square.hi == value.hi && square.lo <= value.lo);
            const bool nextAbove = next.hi > value.hi || (next.hi == value.hi && next.lo > value.lo);
            if (!notAbove || !nextAbove) {
                Expect(false, std::format("PxSqrtU128 が floor の平方根でない(hi {:x} lo {:x} → {})", value.hi,
                                          value.lo, root));
                return;
            }
        }
    }

    // 接触の行を何本か足した 6×6 を作る(試作の値の範囲: 質量 1〜3000 kg・慣性・硬さ M/h² 〜 M/h² × 2^20・腕 0〜0.8 m)
    PxMat6 MakeContactLikeMatrix(TestRandom& random) {
        std::array<std::array<double, 6>, 6> a{};
        const double mass = std::pow(10.0, random.Unit() * 3.5) * 3600 * 256;
        const double inertia = mass * (0.01 + random.Unit() * 0.3);
        for (int i = 0; i < 3; ++i) {
            a[i][i] = mass;
            a[i + 3][i + 3] = inertia;
        }

        const int rows = (int)(random.Next() % 13);
        for (int r = 0; r < rows; ++r) {
            // 硬さは組の上限(M/h² × 2^20、PxParameters::penaltyRatioShift)まで
            const double penalty = mass * std::pow(2.0, random.Unit() * 20);
            std::array<double, 6> j{};
            for (int k = 0; k < 3; ++k)
                j[k] = random.Unit() * 2 - 1;

            const double length = std::sqrt(j[0] * j[0] + j[1] * j[1] + j[2] * j[2]);
            for (int k = 0; k < 3; ++k) {
                j[k] /= length;
                j[k + 3] = (random.Unit() * 2 - 1) * 0.8;  // r × b(m)
            }

            for (int p = 0; p < 6; ++p) {
                for (int q = 0; q < 6; ++q)
                    a[p][q] += penalty * j[p] * j[q];
            }
        }

        PxMat6 result{};
        for (int p = 0; p < 6; ++p) {
            for (int q = 0; q < 6; ++q)
                result.m[p * 6 + q] = (int64_t)std::llround(a[p][q]);
        }

        return result;
    }

    // double の Cholesky で解く(比べる相手)
    std::array<double, 6> SolveInDouble(const PxMat6& matrix, const PxVec6& g, int gainShift) {
        std::array<std::array<double, 6>, 6> l{};
        std::array<double, 6> x{};
        for (int i = 0; i < 6; ++i) {
            x[i] = (double)g.v[i] * std::pow(2.0, gainShift);
            for (int j = 0; j < 6; ++j)
                l[i][j] = (double)matrix.m[i * 6 + j];
        }

        for (int j = 0; j < 6; ++j) {
            for (int k = 0; k < j; ++k)
                l[j][j] -= l[j][k] * l[j][k];

            l[j][j] = std::sqrt(l[j][j]);
            for (int i = j + 1; i < 6; ++i) {
                for (int k = 0; k < j; ++k)
                    l[i][j] -= l[i][k] * l[j][k];

                l[i][j] /= l[j][j];
            }
        }

        for (int i = 0; i < 6; ++i) {
            for (int k = 0; k < i; ++k)
                x[i] -= l[i][k] * x[k];

            x[i] /= l[i][i];
        }

        for (int i = 5; i >= 0; --i) {
            for (int k = i + 1; k < 6; ++k)
                x[i] -= l[k][i] * x[k];

            x[i] /= l[i][i];
        }

        return x;
    }

    // 整数の解と double の解の差を、解の一番大きい成分で割る(差が 16 単位以下なら 0 とみなす: 2^-32 m の丸め)
    void TestSolve6() {
        TestRandom random{.state = 7};
        double worstError = 0;
        uint32_t worstBits = 0;
        for (int trial = 0; trial < 20000; ++trial) {
            const PxMat6 a = MakeContactLikeMatrix(random);
            PxVec6 g{};
            for (int64_t& value : g.v)
                value = (int64_t)((random.Unit() * 2 - 1) * std::pow(2.0, 10 + random.Unit() * 30));

            const PxSolveResult solved = PxSolveSymmetric6(a, g, 24);
            const std::array<double, 6> expected = SolveInDouble(a, g, 24);
            Expect(solved.ok, "6×6 の分解で対角が 0 以下になった");
            worstBits = std::max(worstBits, solved.maxBits);

            double largest = 1;
            double difference = 0;
            for (int i = 0; i < 6; ++i) {
                largest = std::max(largest, std::abs(expected[i]));
                const double error = std::abs((double)solved.x.v[i] - expected[i]);
                difference = std::max(difference, error <= 16 ? 0.0 : error);
            }

            worstError = std::max(worstError, difference / largest);
        }

        Log(Channel::Physics, Level::Info,
            "6×6: double との最悪の差 {:.2e}(解の最大の成分に対して)/ 途中の解の最大 {} bit", worstError, worstBits);
        Expect(worstError < 1e-6, "6×6 の解が double と 1e-6 以上ずれた");
        Expect(worstBits < 62, "6×6 の途中の解が 62bit に達した(溢れの手前)");
    }

    // --- scene --------------------------------------------------------------------------------
    struct SceneResult {
        double maxPenetration = 0;   // m
        double latePenetration = 0;  // 判定の区間(止まっている時)の食い込み
        double maxSpeed = 0;         // m/s(重心 + 角速度 × 外接球の半径)
        double lateSpeed = 0;
        double energyExcess = 0;  // J(現れた物の位置エネルギーを、力学的エネルギーが超えた最大)
        double spawnedEnergy = 0;
        double topDrift = 0;  // 最後の物の水平のずれ(m)
        double topTiltDegrees = 0;
        double topHeight = 0;
        std::vector<uint64_t> hashes;  // 60 刻みごと
    };

    constexpr double METER = 1 << 20;
    constexpr double GRAVITY = 9.80665;

    double Meters(int64_t value) {
        return (double)value / METER;
    }

    double LengthInMeters(const PxVec3& v) {
        return std::sqrt(Meters(v.x) * Meters(v.x) + Meters(v.y) * Meters(v.y) + Meters(v.z) * Meters(v.z));
    }

    double SpeedOf(const sim::PhysicsBody& body) {
        return LengthInMeters(body.velocity) + LengthInMeters(body.angularVelocity) * LengthInMeters(body.halfExtent);
    }

    // 力学的エネルギー(回転は主軸の慣性の平均を使う目安。判定の許容は 0.1%)
    double EnergyOf(const sim::PhysicsBody& body) {
        const double mass = (double)body.massMilligrams / 1e6;
        const double halfSquared = LengthInMeters(body.halfExtent) * LengthInMeters(body.halfExtent);
        const double inertia = mass / 3 * halfSquared * 2 / 3;
        const double speed = LengthInMeters(body.velocity);
        const double spin = LengthInMeters(body.angularVelocity);

        return 0.5 * mass * speed * speed + 0.5 * inertia * spin * spin + mass * GRAVITY * Meters(body.position.y);
    }

    // 1 刻みの量を結果に足す
    void Accumulate(SceneResult& result, const sim::PhysicsWorld& world, bool late) {
        const double penetration = Meters(world.Stats().maxPenetration);
        double speed = 0;
        double energy = 0;
        for (const sim::PhysicsBody& body : world.Bodies()) {
            if (!physics::PxIsDynamic(body) || body.active == 0)
                continue;

            speed = std::max(speed, SpeedOf(body));
            energy += EnergyOf(body);
        }

        result.maxPenetration = std::max(result.maxPenetration, penetration);
        result.maxSpeed = std::max(result.maxSpeed, speed);
        result.energyExcess = std::max(result.energyExcess, energy - result.spawnedEnergy);
        if (late) {
            result.latePenetration = std::max(result.latePenetration, penetration);
            result.lateSpeed = std::max(result.lateSpeed, speed);
        }

        if (world.Tick() % 60 == 0)
            result.hashes.push_back(world.StateHash());
    }

    SceneResult RunScene(const sim::PhysicsScene& scene, uint64_t tickCount) {
        sim::PhysicsWorld world(scene,
                                sim::PhysicsParametersFor(sim::StandardWorldPhysics()));  // 標準の重力の世界(D-480)
        SceneResult result;
        const bool isPile = scene.name == "pile";

        for (uint64_t tick = 0; tick < tickCount; ++tick) {
            for (const sim::PhysicsSceneBody& source : scene.bodies) {
                if (source.spawnTick == tick && source.massMilligrams > 0)
                    result.spawnedEnergy += (double)source.massMilligrams / 1e6 * GRAVITY * Meters(source.position[1]);
            }

            world.Step();
            const bool late = isPile ? world.Tick() + (uint64_t)5 * 60 >= scene.tickCount : world.Tick() >= 60;
            Accumulate(result, world, late);
        }

        // 最後の物(stack・mass_ratio では一番上の箱)のずれ・高さ・傾き
        const sim::PhysicsBody& top = world.Bodies().back();
        const auto& start = scene.bodies.back().position;
        result.topDrift = std::hypot(Meters(top.position.x - start[0]), Meters(top.position.z - start[2]));
        result.topHeight = Meters(top.position.y);
        const double qx = (double)top.rotation.x / (double)(1 << 30);
        const double qz = (double)top.rotation.z / (double)(1 << 30);
        result.topTiltDegrees = std::acos(std::clamp(1 - 2 * (qx * qx + qz * qz), -1.0, 1.0)) * 180 / 3.14159265358979;

        return result;
    }

    // debug は release の約 20 倍遅い(128bit の計算がインライン化されない)ので、ctest では初めの部分だけを走らせて
    // 桁あふれの検査(FX_ASSERT)と決定性だけを見る。基準の判定は release(全部の刻み)で行う。--full で debug でも全部
#ifdef NDEBUG
    constexpr bool FULL_BY_DEFAULT = true;
#else
    constexpr bool FULL_BY_DEFAULT = false;
#endif
    constexpr uint64_t DEBUG_TICKS = 480;

    void TestScene(std::string_view name, bool full) {
        sim::PhysicsScene scene;
        if (name == "stack")
            scene = sim::MakeStackScene();
        else if (name == "mass_ratio")
            scene = sim::MakeMassRatioScene();
        else
            scene = sim::MakePileScene(1);

        if (!full) {
            const uint64_t ticks = std::min(DEBUG_TICKS, scene.tickCount);
            const SceneResult first = RunScene(scene, ticks);
            const SceneResult second = RunScene(scene, ticks);
            Expect(first.hashes == second.hashes, "2 回目の実行の状態が食い違った");
            Log(Channel::Physics, Level::Info,
                "{}: 初めの {} 刻みだけ(debug。基準は release で判定)/ 食い込み {:.2f} mm", scene.name, ticks,
                first.maxPenetration * 1000);
            return;
        }

        const SceneResult r = RunScene(scene, scene.tickCount);
        const double tolerance = std::abs(r.spawnedEnergy) * 1e-3 + 1;
        Log(Channel::Physics, Level::Info,
            "{}: 食い込み {:.2f} mm(終盤 {:.2f} mm)/ 速さ {:.3f} m/s(終盤 {:.4f})/ エネルギーの超過 {:.2f} J(許容 "
            "{:.1f})/ "
            "最後の物 ずれ {:.2f} mm・傾き {:.3f}°・高さ {:.3f} m",
            scene.name, r.maxPenetration * 1000, r.latePenetration * 1000, r.maxSpeed, r.lateSpeed, r.energyExcess,
            tolerance, r.topDrift * 1000, r.topTiltDegrees, r.topHeight);

        // --- 基準(docs/tickets/T-0016)---
        Expect(r.energyExcess < tolerance, "力学的エネルギーが増えた");
        if (name == "stack") {
            Expect(r.lateSpeed < 0.01, "止まるべき区間で 1 cm/s 以上で動いている(振動)");
            Expect(r.maxPenetration < 0.005, "食い込みが 5 mm を超えた");
            Expect(r.topDrift < 0.01 && r.topTiltDegrees < 0.5, "最上段がずれた・傾いた");
        } else if (name == "mass_ratio") {
            Expect(r.lateSpeed < 0.01, "止まるべき区間で 1 cm/s 以上で動いている(振動)");
            Expect(r.maxPenetration < 0.005, "食い込みが 5 mm を超えた");
            Expect(r.topHeight > 1.4, "重い箱が軽い箱に沈んだ");
        } else {
            // 衝突の瞬間の食い込みと最後の 5 s の速さは T-0091 で基準に戻した(種 1。ほかの種での割合は 08 §6)
            Expect(r.maxSpeed < 20, "速さが 20 m/s を超えた(発散)");
            Expect(r.lateSpeed < 0.01, "最後の 5 s に 1 cm/s 以上で動いている(止まらない)");
            Expect(r.maxPenetration < 0.02, "衝突の瞬間の食い込みが 2 cm を超えた");
            Expect(r.latePenetration < 0.005, "止まった後の食い込みが 5 mm を超えた");
        }

        // --- 決定性: 最初の 600 刻みをもう 1 回 ---
        const SceneResult again = RunScene(scene, std::min<uint64_t>(600, scene.tickCount));
        for (size_t i = 0; i < again.hashes.size(); ++i) {
            if (again.hashes[i] != r.hashes[i]) {
                Expect(false, std::format("2 回目の実行の状態が {} 刻みで食い違った", (i + 1) * 60));
                break;
            }
        }
    }

    // --- 重力を変えた世界(T-0423・D-480・ADR-0171)-------------------------------------------------
    constexpr int64_t METER_UNITS = (int64_t)1 << 20;  // 位置の単位(2^-20 m)
    constexpr uint32_t MOON_GRAVITY = 1620000;         // 月の重力 1.62 m/s²(µm/s²)

    // 地面と、底が地面から 10 m 上にある 1 m の立方体(500 kg。積み木の場面の 1 段目を持ち上げたもの)
    sim::PhysicsScene MakeFallScene() {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "fall";
        scene.bodies.resize(2);
        scene.bodies[1].position[1] += 10 * METER_UNITS;
        return scene;
    }

    // 重力 gravity(µm/s²)の世界で ticks 刻み進め、最後の物が落ちた距離(2^-20 m)
    int64_t FallDistance(const sim::PhysicsScene& scene, uint32_t gravity, uint64_t ticks) {
        sim::PhysicsWorld world(scene, sim::PhysicsParametersFor({.gravityMicrometersPerSecond2 = gravity}));
        for (uint64_t tick = 0; tick < ticks; ++tick)
            world.Step();

        return scene.bodies.back().position[1] - world.Bodies().back().position.y;
    }

    // 無重力: 浮いた物も積んだ物も動かない(位置と向きがビット単位で初めのまま)
    void TestZeroGravity() {
        Expect(FallDistance(MakeFallScene(), 0, 120) == 0, "無重力で浮いた物が動いた");

        const sim::PhysicsScene stack = sim::MakeStackScene();
        sim::PhysicsWorld world(stack, sim::PhysicsParametersFor(sim::WorldPhysics{}));
        for (int tick = 0; tick < 300; ++tick)
            world.Step();

        bool still = true;
        for (size_t index = 0; index < stack.bodies.size(); ++index) {
            const sim::PhysicsBody& body = world.Bodies()[index];
            const auto& source = stack.bodies[index];
            still = still && body.position.x == source.position[0] && body.position.y == source.position[1] &&
                    body.position.z == source.position[2] && body.rotation.x == source.rotation[0] &&
                    body.rotation.y == source.rotation[1] && body.rotation.z == source.rotation[2] &&
                    body.rotation.w == source.rotation[3];
        }

        Expect(still, "無重力で積んだ物が動いた(力の無い所に力が出た)");
    }

    // 落ちる距離は重力に比例し(月と地球の比が重力の比と 0.1% で一致)、½ g t² に近い(陰的な積分の分 3% 以内)
    void TestFallScalesWithGravity() {
        constexpr uint64_t FALL_TICKS = 60;  // 1 s(地球で約 4.9 m 落ちる。地面には届かない)
        const sim::PhysicsScene scene = MakeFallScene();
        const double earth = Meters(FallDistance(scene, sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2, FALL_TICKS));
        const double moon = Meters(FallDistance(scene, MOON_GRAVITY, FALL_TICKS));
        const double gravityRatio = (double)MOON_GRAVITY / (double)sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2;
        const double seconds = (double)FALL_TICKS / 60.0;
        const double theoryEarth = 0.5 * GRAVITY * seconds * seconds;

        Log(Channel::Physics, Level::Info,
            "落下 1 s: 地球 {:.4f} m(½gt² {:.4f})・月 {:.4f} m / 比 {:.5f}(重力の比 {:.5f})", earth, theoryEarth, moon,
            moon / earth, gravityRatio);
        Expect(std::abs(moon / earth - gravityRatio) < gravityRatio * 1e-3, "落ちる距離が重力に比例しない");
        Expect(std::abs(earth - theoryEarth) < theoryEarth * 0.03,
               "地球の重力で 1 s に落ちる距離が ½gt² から 3% 以上ずれた");
    }

    // 重力の上限(100 m/s²)でも積み木が桁あふれせず(physics_checked_test の FX_ASSERT)、止まり、同じ入力で同じ結果
    void TestMaxGravity() {
        const sim::PhysicsScene stack = sim::MakeStackScene();
        const auto run = [&](uint64_t ticks) {
            sim::PhysicsWorld world(
                stack,
                sim::PhysicsParametersFor({.gravityMicrometersPerSecond2 = fx::GRAVITY_MAX_MICROMETERS_PER_SECOND2}));
            SceneResult result;
            for (uint64_t tick = 0; tick < ticks; ++tick) {
                world.Step();
                Accumulate(result, world, world.Tick() >= 240);
            }

            return result;
        };

        const uint64_t ticks = FULL_BY_DEFAULT ? 600 : 120;
        const SceneResult first = run(ticks);
        const SceneResult second = run(ticks);
        Log(Channel::Physics, Level::Info,
            "重力 100 m/s² の積み木 {} 刻み: 食い込み {:.2f} mm / 速さ {:.4f} m/s(終盤 {:.4f})", ticks,
            first.maxPenetration * 1000, first.maxSpeed, first.lateSpeed);
        Expect(first.hashes == second.hashes, "重力 100 m/s² で 2 回目の実行の状態が食い違った");
        if (FULL_BY_DEFAULT)
            Expect(first.lateSpeed < 0.01, "重力 100 m/s² の積み木が止まらない");
    }

    void TestGravity() {
        TestZeroGravity();
        TestFallScalesWithGravity();
        TestMaxGravity();
    }

    // --- 散逸の帳簿(T-0519)--------------------------------------------------------------------------
    constexpr double ENERGY_UNIT_JOULES = 1e-6 / 1024;  // 2^-10 µJ(physics::PX_ENERGY_FRACTION_BITS)

    // 世界にいる動く物の力学的エネルギーを物の状態から数え直した和(帳簿の「直近に数えた値」に頼らない)
    int64_t MechanicalEnergyNow(const sim::PhysicsWorld& world, int64_t gravity) {
        int64_t sum = 0;
        for (const sim::PhysicsBody& body : world.Bodies())
            sum += PxMechanicalEnergy(body, gravity);

        return sum;
    }

    double DoubleEnergyNow(const sim::PhysicsWorld& world) {
        double sum = 0;
        for (const sim::PhysicsBody& body : world.Bodies()) {
            if (PxIsDynamic(body) && body.active != 0)
                sum += EnergyOf(body);
        }

        return sum;
    }

    struct EnergyRun {
        int64_t lost = 0;              // 区間で減った力学的エネルギー(初め − 終わり。数え直した値)
        int64_t dissipated = 0;        // 区間で帳簿に載った散逸(Σ dissipatedEnergy の増え)
        int64_t mostCreated = 0;       // 1 刻みで帳簿が減った最大(解き方が生んだエネルギー。正の値)
        double doubleLost = 0;         // double の目安で減った量(J)
        double finalSpeed = 0;         // 終わりの最大の速さ(m/s)
        std::vector<int64_t> perTick;  // 刻みごとの帳簿の合計(2 回の実行の一致)
    };

    // 今の状態から ticks 刻み進め、帳簿と数え直しを比べる
    EnergyRun RunEnergy(sim::PhysicsWorld& world, int64_t gravity, uint64_t ticks) {
        EnergyRun run;
        const int64_t startEnergy = MechanicalEnergyNow(world, gravity);
        const int64_t startDissipated = sim::SumPhysicsEnergy(world.Bodies()).dissipatedEnergy;
        const double startDouble = DoubleEnergyNow(world);
        int64_t previous = startDissipated;
        for (uint64_t tick = 0; tick < ticks; ++tick) {
            world.Step();
            const sim::PhysicsEnergyLedger ledger = sim::SumPhysicsEnergy(world.Bodies());
            run.mostCreated = std::max(run.mostCreated, previous - ledger.dissipatedEnergy);
            previous = ledger.dissipatedEnergy;
            run.perTick.push_back(ledger.dissipatedEnergy);
        }

        const sim::PhysicsEnergyLedger ledger = sim::SumPhysicsEnergy(world.Bodies());
        Expect(ledger.mechanicalEnergy == MechanicalEnergyNow(world, gravity),
               "帳簿の力学的エネルギーが物の状態から数え直した値と違う");
        run.lost = startEnergy - MechanicalEnergyNow(world, gravity);
        run.dissipated = ledger.dissipatedEnergy - startDissipated;
        run.doubleLost = startDouble - DoubleEnergyNow(world);
        for (const sim::PhysicsBody& body : world.Bodies()) {
            if (PxIsDynamic(body))
                run.finalSpeed = std::max(run.finalSpeed, SpeedOf(body));
        }

        return run;
    }

    // 帳簿の式(失った力学的エネルギー = 帳簿に載った散逸)がビット単位で合い、量が物理の目安(J)と合う
    void CheckEnergyRun(std::string_view name, const EnergyRun& run, double expectedJoules, double tolerance) {
        const double lostJoules = (double)run.lost * ENERGY_UNIT_JOULES;
        Log(Channel::Physics, Level::Info,
            "{}: 失った力学的エネルギー {} = 帳簿 {}(2^-10 µJ)= {:.3f} J(目安 {:.3f} J・double の数え {:.3f} J)/ "
            "1 刻みで生まれた最大 {:.6f} J / 終わりの速さ {:.4f} m/s",
            name, run.lost, run.dissipated, lostJoules, expectedJoules, run.doubleLost,
            (double)run.mostCreated * ENERGY_UNIT_JOULES, run.finalSpeed);
        Expect(run.lost == run.dissipated,
               std::format("{}: 失った力学的エネルギーと帳簿の散逸がビット単位で違う", name));
        Expect(std::abs(lostJoules - expectedJoules) < expectedJoules * tolerance,
               std::format("{}: 失った量が目安から {}% 以上ずれた", name, tolerance * 100));
        Expect(std::abs(lostJoules - run.doubleLost) < expectedJoules * 1e-3,
               std::format("{}: 整数の数えと double の数えが 0.1% 以上ずれた", name));
    }

    // 落とした物: 10 m 上の 500 kg の立方体が落ちて止まる → 失った = m g × 10 m(止まれば運動は 0)
    EnergyRun RunDrop() {
        const sim::PhysicsScene scene = MakeFallScene();
        const physics::PxParameters parameters = sim::PhysicsParametersFor(
            {.gravityMicrometersPerSecond2 = sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2});
        sim::PhysicsWorld world(scene, parameters);
        world.Step();  // 物が世界に入る(初めの 1 刻みは落ちるだけ。散逸は 0 に近い)

        return RunEnergy(world, parameters.gravity, 239);
    }

    // 滑る物: 地面に置いた 500 kg の立方体を重心の高さで横に 2500 N·s(5 m/s)押す → 摩擦で止まる。失った = ½ m v²
    EnergyRun RunSlide() {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "slide";
        scene.bodies.resize(2);
        const physics::PxParameters parameters = sim::PhysicsParametersFor(
            {.gravityMicrometersPerSecond2 = sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2});
        sim::PhysicsWorld world(scene, parameters);
        for (int tick = 0; tick < 30; ++tick)
            world.Step();

        constexpr int64_t UNIT = (int64_t)1 << 30;  // Q1.30 の 1
        const uint32_t hit = world.Push(PxMakeVec3(-5 * METER_UNITS, METER_UNITS / 2, 0), PxMakeVec3(UNIT, 0, 0),
                                        2500000);
        Expect(hit == 1, "滑る物: 押す光線が立方体に当たらない");

        return RunEnergy(world, parameters.gravity, 120);
    }

    void TestEnergy() {
        const EnergyRun drop = RunDrop();
        CheckEnergyRun("落とした物", drop, 500 * GRAVITY * 10, 0.01);
        Expect(drop.finalSpeed < 0.01, "落とした物が止まらない");
        Expect(RunDrop().perTick == drop.perTick, "落とした物: 2 回目の実行の帳簿が食い違った");

        const EnergyRun slide = RunSlide();
        CheckEnergyRun("滑る物", slide, 0.5 * 500 * 5 * 5, 0.02);
        Expect(slide.finalSpeed < 0.01, "滑る物が止まらない");
        Expect(RunSlide().perTick == slide.perTick, "滑る物: 2 回目の実行の帳簿が食い違った");
    }

    // --- 転がりの抵抗(T-1555・D-740)---
    // 地面に、細い柱(0.2 × 1 × 0.2 m・100 kg)を z の回りに 20° 傾けて角 1 本で立てる。重心は角より外にあり、
    // 抵抗が無ければ倒れる。転がりの抵抗は丸めた凸の当たりの点だけに効く(D-748・T-1586)ので、柱は丸めた凸
    // (芯 0.15 × 0.95 × 0.15 m を半径 0.025 m で丸めた形。重心は角の接触より 0.092 m 外)。
    // 係数 0.5 なら抵抗の回る力の上限が倒す力 m g × 0.092 m を超えて立ったまま。箱の柱は係数 0.5 でも倒れる(箱には付けない)
    constexpr int64_t TILTED_ROTATION_Z = 186453311;     // sin 10°(Q1.30)
    constexpr int64_t TILTED_ROTATION_W = 1057429273;    // cos 10°
    constexpr int64_t TILTED_BOX_CENTER_Y = 529583;      // 箱: 角の高さ 0.50405 m + 1 mm(2^-20 m)
    constexpr int64_t TILTED_ROUNDED_CENTER_Y = 522197;  // 丸めた凸: 芯の角の高さ 0.47201 m + 丸め 0.025 m + 1 mm
    constexpr int64_t COLUMN_ROUNDING = 26214;           // 0.025 m(格子の 1 つも同じ)
    constexpr int64_t FALLEN_ROTATION_Z = 500000000;     // 約 55°(sin 27.7°)
    constexpr int64_t STANDING_ROTATION_Z = 230000000;   // 約 25°

    sim::PhysicsScene MakeTiltedColumnScene(uint32_t rollingResistanceQ16, bool rounded) {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "tilted_column";
        scene.bodies.resize(2);
        sim::PhysicsSceneBody& column = scene.bodies[1];
        column.halfExtent = {METER_UNITS / 10, METER_UNITS / 2, METER_UNITS / 10};
        column.massMilligrams = 100 * 1000000ull;
        column.position = {0, rounded ? TILTED_ROUNDED_CENTER_Y : TILTED_BOX_CENTER_Y, 0};
        column.rotation = {0, 0, (int32_t)TILTED_ROTATION_Z, (int32_t)TILTED_ROTATION_W};
        for (sim::PhysicsSceneBody& body : scene.bodies)
            body.rollingResistanceQ16 = rollingResistanceQ16;

        if (rounded) {
            sim::PhysicsSceneConvex shape{.latticeStep = COLUMN_ROUNDING, .rounding = COLUMN_ROUNDING};
            for (int corner = 0; corner < 8; ++corner)
                shape.lattice.push_back({corner & 1 ? 3 : -3, corner & 2 ? 19 : -19, corner & 4 ? 3 : -3});

            scene.convexShapes.push_back(shape);
            column.convex = 0;
        }

        return scene;
    }

    // 3 s 進めた柱の向き(四元数の z。Q1.30)と、最後の刻みの速さ(各軸の最大。2^-20 m/s)
    std::pair<int64_t, int64_t> RunTiltedColumn(uint32_t rollingResistanceQ16, bool rounded) {
        const sim::PhysicsScene scene = MakeTiltedColumnScene(rollingResistanceQ16, rounded);
        sim::PhysicsWorld world(
            scene,
            sim::PhysicsParametersFor({.gravityMicrometersPerSecond2 = sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2}));
        for (int tick = 0; tick < 180; ++tick)
            world.Step();

        const sim::PhysicsBody& column = world.Bodies()[1];
        const int64_t speed = std::max(
            {std::abs(column.velocity.x), std::abs(column.velocity.y), std::abs(column.velocity.z)});
        Log(Channel::Physics, Level::Info, "転がりの抵抗 {}(Q16)・{}: 柱の向き z = {}・速さ {}", rollingResistanceQ16,
            rounded ? "丸めた凸" : "箱", column.rotation.z, speed);
        return {column.rotation.z, speed};
    }

    void TestRolling() {
        const auto [freeRotation, freeSpeed] = RunTiltedColumn(0, true);
        Expect(freeRotation > FALLEN_ROTATION_Z, "転がりの抵抗 0 で、傾けた丸めた凸の柱が倒れない");

        const auto [heldRotation, heldSpeed] = RunTiltedColumn(32768, true);
        Expect(heldRotation < STANDING_ROTATION_Z, "転がりの抵抗 0.5 で、傾けた丸めた凸の柱が倒れた");
        Expect(heldSpeed < METER_UNITS / 100, "転がりの抵抗 0.5 で、傾けた丸めた凸の柱が止まらない(1 cm/s 以上)");
        Expect(RunTiltedColumn(32768, true).first == heldRotation, "転がりの抵抗: 2 回目の実行が食い違った");

        // 箱どうしの接触には転がりの行を付けない(D-748): 係数 0.5 でも、抵抗 0 の箱と同じ結果
        const auto [boxRotation, boxSpeed] = RunTiltedColumn(32768, false);
        Expect(boxRotation > FALLEN_ROTATION_Z, "転がりの抵抗 0.5 の箱の柱が倒れない(箱に転がりの行が付いた)");
        Expect(RunTiltedColumn(0, false).first == boxRotation, "箱の柱: 転がりの抵抗で結果が変わった(D-748)");
    }

    // --- 丸めた凸の当たり(T-1586・D-748・D-749)---
    // 形: 格子の点の凸包の数(立方体 3 × 3 × 3 から角 8 つを除いた点 = 立方八面体: 頂点 12・辺 24・面 14)
    void TestConvexHull() {
        sim::PhysicsSceneConvex shape{.latticeStep = METER_UNITS / 4};
        for (int x = -1; x <= 1; ++x) {
            for (int y = -1; y <= 1; ++y) {
                for (int z = -1; z <= 1; ++z) {
                    if (std::abs(x) + std::abs(y) + std::abs(z) < 3)
                        shape.lattice.push_back({x, y, z});
                }
            }
        }

        sim::PhysicsConvexPool pool;
        const PxConvexHull hull = pool.Hull(pool.AddLatticeHull(shape));
        Expect(hull.vertexCount == 12 && hull.edgeCount == 24 && hull.faceCount == 14,
               std::format("立方八面体の凸包の数が違う(頂点 {}・辺 {}・面 {})", hull.vertexCount, hull.edgeCount,
                           hull.faceCount));
        const PxConvexPool view = pool.View();
        for (uint32_t e = 0; e < hull.edgeCount; ++e) {
            const PxConvexEdge& edge = view.edges[hull.firstEdge + e];
            Expect(edge.faceA != edge.faceB, "凸包の辺が 2 つの面に挟まれていない");
        }
    }

    // 地面の上に、丸めた凸(または箱)を 1 つ落とす場面。core = 芯の半分の辺(2^-20 m)・rounding = 丸め
    sim::PhysicsScene MakeDropScene(bool convex, int64_t core, int64_t rounding) {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "convex_drop";
        scene.bodies.resize(2);
        sim::PhysicsSceneBody& body = scene.bodies[1];
        body.halfExtent = {core + rounding, core + rounding, core + rounding};
        body.massMilligrams = 100 * 1000000ull;
        body.position = {0, core + rounding + METER_UNITS / 20, 0};
        if (convex) {
            sim::PhysicsSceneConvex shape{.latticeStep = core, .rounding = rounding};
            for (int corner = 0; corner < 8; ++corner)
                shape.lattice.push_back({corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});

            scene.convexShapes.push_back(shape);
            body.convex = 0;
        }

        return scene;
    }

    sim::PhysicsWorld RunScene(const sim::PhysicsScene& scene, int ticks) {
        sim::PhysicsWorld world(
            scene,
            sim::PhysicsParametersFor({.gravityMicrometersPerSecond2 = sim::STANDARD_GRAVITY_MICROMETERS_PER_SECOND2}));
        for (int tick = 0; tick < ticks; ++tick)
            world.Step();

        return world;
    }

    bool AllPointsRounded(const sim::PhysicsWorld& world, bool rounded) {
        bool all = !world.Manifolds().empty();
        for (const auto& [key, manifold] : world.Manifolds()) {
            for (uint32_t k = 0; k < manifold.count; ++k)
                all = all && ((manifold.points[k].feature & PX_FEATURE_ROUNDED) != 0) == rounded;
        }

        return all;
    }

    // 角のある凸(丸め 0)の立方体は、箱の式と同じ所に止まる(凸の式の芯が箱と合う)。丸めた立方体は丸めの分だけ外に止まる
    void TestConvexDrop() {
        const sim::PhysicsWorld box = RunScene(MakeDropScene(false, METER_UNITS / 2, 0), 120);
        const sim::PhysicsWorld sharp = RunScene(MakeDropScene(true, METER_UNITS / 2, 0), 120);
        const int64_t boxY = box.Bodies()[1].position.y;
        const int64_t sharpY = sharp.Bodies()[1].position.y;
        Log(Channel::Physics, Level::Info, "落とした立方体の高さ: 箱 {:.5f} m・角のある凸 {:.5f} m", Meters(boxY),
            Meters(sharpY));
        Expect(std::abs(boxY - sharpY) < METER_UNITS / 1000, "角のある凸の立方体が箱と 1 mm 以上違う所に止まった");
        Expect(AllPointsRounded(sharp, false), "丸め 0 の凸の点に丸めの印が付いた");

        const sim::PhysicsScene roundedScene = MakeDropScene(true, METER_UNITS * 2 / 5, METER_UNITS / 10);
        const sim::PhysicsWorld rounded = RunScene(roundedScene, 120);
        const sim::PhysicsBody& body = rounded.Bodies()[1];
        const int64_t speed = std::max(
            {std::abs(body.velocity.x), std::abs(body.velocity.y), std::abs(body.velocity.z)});
        Log(Channel::Physics, Level::Info,
            "丸めた立方体(芯 0.8 m・丸め 0.1 m): 高さ {:.5f} m・速さ {:.5f} m/s・食い込み {:.5f} m",
            Meters(body.position.y), Meters(speed), Meters(rounded.Stats().maxPenetration));
        Expect(std::abs(body.position.y - METER_UNITS / 2) < METER_UNITS * 3 / 1000,
               "丸めた立方体が 0.5 m ± 3 mm に止まらない");
        Expect(speed < METER_UNITS / 100, "丸めた立方体が止まらない(1 cm/s 以上)");
        Expect(AllPointsRounded(rounded, true), "丸めた凸の点に丸めの印が無い");
        Expect(RunScene(roundedScene, 120).StateHash() == rounded.StateHash(), "丸めた凸: 2 回目の実行が食い違った");
    }

    // 丸めた立方八面体 6 つを少しずつずらして積み落とす: 地面を抜けない・食い込みが小さい・2 回の実行で一致
    void TestConvexPile() {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "convex_pile";
        scene.bodies.resize(1);
        sim::PhysicsSceneConvex shape{.latticeStep = METER_UNITS / 4, .rounding = METER_UNITS / 16};
        for (int x = -1; x <= 1; ++x) {
            for (int y = -1; y <= 1; ++y) {
                for (int z = -1; z <= 1; ++z) {
                    if (std::abs(x) + std::abs(y) + std::abs(z) < 3)
                        shape.lattice.push_back({x, y, z});
                }
            }
        }

        scene.convexShapes.push_back(shape);
        for (int64_t i = 0; i < 6; ++i) {
            sim::PhysicsSceneBody body{
                .halfExtent = {METER_UNITS / 4, METER_UNITS / 4, METER_UNITS / 4},
                .massMilligrams = 20 * 1000000ull,
                .position = {(i % 3 - 1) * METER_UNITS / 8, METER_UNITS / 2 + i * METER_UNITS * 7 / 10,
                             (i % 2) * METER_UNITS / 10},
                .convex = 0};
            scene.bodies.push_back(body);
        }

        const sim::PhysicsWorld world = RunScene(scene, 240);
        int64_t lowest = std::numeric_limits<int64_t>::max();
        for (size_t i = 1; i < world.Bodies().size(); ++i)
            lowest = std::min(lowest, world.Bodies()[i].position.y);

        Log(Channel::Physics, Level::Info, "丸めた凸の山(6 つ・4 s): 一番低い中心 {:.4f} m・食い込み {:.5f} m・接触 {}",
            Meters(lowest), Meters(world.Stats().maxPenetration), world.Stats().contactCount);
        Expect(lowest > METER_UNITS / 8, "丸めた凸が地面を抜けた");
        Expect(world.Stats().maxPenetration < METER_UNITS / 100, "丸めた凸の山の食い込みが 1 cm 以上");
        Expect(RunScene(scene, 240).StateHash() == world.StateHash(), "丸めた凸の山: 2 回目の実行が食い違った");
    }

    // --- ジョイント(T-1556)---
    // 物の局所の点を世界の点へ(m。テストだけ double)
    std::array<double, 3> WorldPoint(const sim::PhysicsBody& body, const PxVec3& local) {
        const double unit = (double)(1 << 30);
        const double x = (double)body.rotation.x / unit;
        const double y = (double)body.rotation.y / unit;
        const double z = (double)body.rotation.z / unit;
        const double w = (double)body.rotation.w / unit;
        const std::array<double, 3> v = {Meters(local.x), Meters(local.y), Meters(local.z)};
        const std::array<std::array<double, 3>, 3> r = {{
            {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
            {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
            {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)},
        }};
        const std::array<double, 3> center = {Meters(body.position.x), Meters(body.position.y),
                                              Meters(body.position.z)};
        std::array<double, 3> point{};
        for (size_t i = 0; i < 3; ++i)
            point[i] = center[i] + r[i][0] * v[0] + r[i][1] * v[1] + r[i][2] * v[2];

        return point;
    }

    // 全部のジョイントの留める点の間の最大の距離(m)
    double MaxJointGap(const sim::PhysicsWorld& world) {
        double gap = 0;
        for (const sim::PhysicsJoint& joint : world.Joints()) {
            const auto a = WorldPoint(world.Bodies()[joint.bodyA], joint.localA);
            const auto b = WorldPoint(world.Bodies()[joint.bodyB], joint.localB);
            gap = std::max(gap, std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]));
        }

        return gap;
    }

    struct JointRun {
        double maxGap = 0;       // 全部の刻みのジョイントの留める点の最大の距離(m)
        double lateGap = 0;      // 最後の 2 s
        double maxSpeed = 0;     // m/s
        double lateSpeed = 0;    // 最後の 2 s
        double minX = 0;         // 最後の物の x の最小(m。振り子が反対へ振れたか)
        double lateMaxY = -1e9;  // 2 s 以降の最後の物の高さの最大(m。振り子のエネルギーが増えないか)
        double lastY = 0;        // 最後の物の終わりの高さ(m)
        uint64_t hash = 0;
    };

    JointRun RunJointScene(const sim::PhysicsScene& scene) {
        sim::PhysicsWorld world(scene, sim::PhysicsParametersFor(sim::StandardWorldPhysics()));
        JointRun run;
        run.minX = 1e9;
        const uint64_t lateStart = scene.tickCount - 2 * 60;
        for (uint64_t tick = 0; tick < scene.tickCount; ++tick) {
            world.Step();
            const double gap = MaxJointGap(world);
            double speed = 0;
            for (const sim::PhysicsBody& body : world.Bodies()) {
                if (physics::PxIsDynamic(body) && body.active != 0)
                    speed = std::max(speed, SpeedOf(body));
            }

            const sim::PhysicsBody& last = world.Bodies().back();
            run.maxGap = std::max(run.maxGap, gap);
            run.maxSpeed = std::max(run.maxSpeed, speed);
            run.minX = std::min(run.minX, Meters(last.position.x));
            if (tick >= 120)
                run.lateMaxY = std::max(run.lateMaxY, Meters(last.position.y));

            if (tick >= lateStart) {
                run.lateGap = std::max(run.lateGap, gap);
                run.lateSpeed = std::max(run.lateSpeed, speed);
            }
        }

        run.lastY = Meters(world.Bodies().back().position.y);
        run.hash = world.StateHash();
        Log(Channel::Physics, Level::Info,
            "{}: 留める点の離れ 最大 {:.2f} mm(最後の 2 s {:.2f} mm)/ 速さ 最大 {:.3f} m/s(最後の 2 s {:.4f})/ "
            "最後の物 x の最小 {:.3f} m・2 s 以降の高さの最大 {:.4f} m・終わりの高さ {:.4f} m / 色 {}・ハッシュ "
            "{:016x}",
            scene.name, run.maxGap * 1000, run.lateGap * 1000, run.maxSpeed, run.lateSpeed, run.minX, run.lateMaxY,
            run.lastY, world.Stats().colorCount, run.hash);
        return run;
    }

    void TestJoints() {
        // 振り子: 留める点が 5 mm 以内・反対側(x < -0.5 m)まで振れる・最初の高さ(3 m)を 1 cm 超えて上がらない
        const sim::PhysicsScene pendulum = sim::MakePendulumScene();
        const JointRun swing = RunJointScene(pendulum);
        Expect(swing.maxGap < 0.005, "振り子: 留める点が 5 mm 以上離れた");
        Expect(swing.minX < -0.5, "振り子: 反対側まで振れない");
        Expect(swing.lateMaxY < 3.01, "振り子: 最初の高さより上がった(エネルギーが増えた)");
        Expect(RunJointScene(pendulum).hash == swing.hash, "振り子: 2 回目の実行が食い違った");

        // 鎖: 留める点が 2 cm 以内・発散しない
        const sim::PhysicsScene chain = sim::MakeChainScene();
        const JointRun hang = RunJointScene(chain);
        Expect(hang.maxGap < 0.02, "鎖: 留める点が 2 cm 以上離れた");
        Expect(hang.maxSpeed < 20, "鎖: 速さが 20 m/s を超えた(発散)");
        Expect(RunJointScene(chain).hash == hang.hash, "鎖: 2 回目の実行が食い違った");

        // 橋: 留める点が 5 mm 以内・箱が板の上で止まる(箱の真ん中 = 板の上の面 1.05 m + 0.15 m の近く)
        const sim::PhysicsScene bridge = sim::MakeBridgeScene();
        const JointRun hold = RunJointScene(bridge);
        Expect(hold.maxGap < 0.005, "橋: 留める点が 5 mm 以上離れた");
        Expect(hold.lateSpeed < 0.01, "橋: 最後の 2 s に 1 cm/s 以上で動いている");
        Expect(hold.lastY > 1.15 && hold.lastY < 1.25, "橋: 箱が板の上に載っていない");
        Expect(RunJointScene(bridge).hash == hold.hash, "橋: 2 回目の実行が食い違った");
    }

    // --- ジョイントの傷みと切れ(T-1570)---
    constexpr int64_t NEWTON = (int64_t)1 << 16;  // 力の単位(2^-16 N)

    // 刻みの終わりの傷みの進みを、決めた力で回す(解きは通さない)。切れた刻みの番号(切れなければ ticks)
    uint64_t TicksUntilBreak(physics::PxJoint joint, uint64_t ticks, std::vector<uint32_t>* ratios) {
        for (uint64_t tick = 0; tick < ticks; ++tick) {
            const physics::PxJoint before = joint;
            joint = physics::PxJointDamageStep(joint);
            if (ratios != nullptr)
                ratios->push_back(joint.loadRatioQ16);

            if ((joint.flags & physics::PX_JOINT_BROKEN) != 0)
                return tick;

            std::ranges::copy(before.force, joint.force);  // 同じ力をかけ続ける
        }

        return ticks;
    }

    void TestJointDamageStep() {
        physics::PxJoint joint{};
        joint.breakForce = 1000 * NEWTON;
        joint.breakTorque = 100 * NEWTON;
        joint.damageThresholdQ16 = 1u << 15;  // θ 0.5
        joint.damageRateQ16 = 1u << 16;       // 1/s
        joint.lever = (int64_t)1 << 19;       // 0.5 m

        // θ より下(0.4)は傷まない
        physics::PxJoint low = joint;
        low.force[0] = 400 * NEWTON;
        Expect(TicksUntilBreak(low, 600, nullptr) == 600, "力の比 0.4 で切れた");
        Expect(physics::PxJointDamageStep(low).damage == 0, "力の比 0.4 で傷んだ");

        // 0.75: 傷みが進み、力の比が上がってから切れる(dd/dt = 0.75/(1 − d) − 0.5。約 0.7 s。前触れの秒)
        physics::PxJoint middle = joint;
        middle.force[0] = 750 * NEWTON;
        std::vector<uint32_t> ratios;
        const uint64_t breakTick = TicksUntilBreak(middle, 600, &ratios);
        Log(Channel::Physics, Level::Info, "傷み: 力の比 0.75 で {} 刻み目に切れた(力の比 {:.3f} → {:.3f})", breakTick,
            ratios.front() / 65536.0, ratios.size() > 1 ? ratios[ratios.size() - 2] / 65536.0 : 0.0);
        Expect(breakTick >= 30 && breakTick <= 90, "力の比 0.75 で 0.5〜1.5 s の間に切れない");
        Expect(std::ranges::is_sorted(ratios), "傷みで力の比が上がっていかない");

        // 強さ以上はその刻みで切れ、λ と最後の力を 0 に
        physics::PxJoint over = joint;
        over.force[0] = 1000 * NEWTON;
        over.rows[0].lambda = 1000 * NEWTON;
        const physics::PxJoint broken = physics::PxJointDamageStep(over);
        Expect((broken.flags & physics::PX_JOINT_BROKEN) != 0, "強さ以上の力で切れない");
        Expect(broken.rows[0].lambda == 0 && broken.force[0] == 0, "切れた後に λ か最後の力が残った");

        // 曲げ: 腕の位置の力 × lever。300 N × 0.5 m = 150 N·m > 100 で切れ、100 N × 0.5 m = 50 N·m(0.5)では傷まない
        physics::PxJoint bend = joint;
        bend.force[4] = 300 * NEWTON;
        Expect((physics::PxJointDamageStep(bend).flags & physics::PX_JOINT_BROKEN) != 0, "曲げが強さを超えて切れない");
        bend.force[4] = 60 * NEWTON;
        bend.force[5] = 80 * NEWTON;  // 大きさ 100 N
        const physics::PxJoint bent = physics::PxJointDamageStep(bend);
        Expect(bent.loadRatioQ16 == 1u << 15 && bent.damage == 0, "曲げ 50 N·m の力の比が 0.5 でない");

        // 傷みで柔らかく: 硬さ × (1 − d)²
        Expect(physics::PxJointDamagedStiffness(4000, 1u << 15) == 1000, "傷み 0.5 で有限の硬さが 1/4 にならない");
        Expect(physics::PxJointDamagedStiffness(4000, 0) == 4000, "傷み 0 で硬さが変わった");
    }

    bool HasManifold(const sim::PhysicsWorld& world, uint32_t a, uint32_t b) {
        return world.Manifolds().contains({a, b}) || world.Manifolds().contains({b, a});
    }

    // 切れる橋(T-1570)。scene は MakeBridgeBreakScene か、同じ形を材料で書いた MakeBridgeBreakMaterialScene(T-1621)
    uint64_t TestBridgeBreak(const sim::PhysicsScene& scene) {
        auto run = [&scene]() {
            sim::PhysicsWorld world(scene, sim::PhysicsParametersFor(sim::StandardWorldPhysics()));
            uint64_t breakTick = scene.tickCount;
            uint32_t ratioBeforeBox = 0;
            bool contactWhileJoined = false;
            bool contactAfterBreak = false;
            double maxSpeed = 0;
            for (uint64_t tick = 0; tick < scene.tickCount; ++tick) {
                world.Step();
                const sim::PhysicsJoint& middle = world.Joints()[1];
                const bool broken = (middle.flags & physics::PX_JOINT_BROKEN) != 0;
                if (tick < TICKS_PER_SECOND)
                    ratioBeforeBox = std::max(ratioBeforeBox, middle.loadRatioQ16);

                if (broken && breakTick == scene.tickCount)
                    breakTick = tick;

                // 接触は刻みの初めに作る: 切れた刻みの次の刻みから
                const bool touching = HasManifold(world, 3, 4);
                contactWhileJoined = contactWhileJoined || (touching && breakTick + 1 > tick);
                contactAfterBreak = contactAfterBreak || (touching && breakTick < tick);
                for (const sim::PhysicsBody& body : world.Bodies()) {
                    if (physics::PxIsDynamic(body) && body.active != 0)
                        maxSpeed = std::max(maxSpeed, SpeedOf(body));
                }
            }

            Log(Channel::Physics, Level::Info,
                "切れる橋({}): 箱の前の力の比の最大 {:.3f}・{} 刻み目に切れた・切れる前の板どうしの接触 {}・切れた後 "
                "{}・"
                "速さ 最大 {:.3f} m/s・ハッシュ {:016x}",
                scene.name, ratioBeforeBox / 65536.0, breakTick, contactWhileJoined, contactAfterBreak, maxSpeed,
                world.StateHash());
            Expect(ratioBeforeBox < 1u << 15, "切れる橋: 箱が載る前に力の比が θ(0.5)を超えた");
            Expect(breakTick >= TICKS_PER_SECOND && breakTick < 3 * TICKS_PER_SECOND,
                   "切れる橋: 箱が載ってから 2 s の間に切れない");
            Expect(!contactWhileJoined, "切れる橋: つながっている間に板どうしの接触ができた(D-739)");
            Expect(contactAfterBreak, "切れる橋: 切れた後に板どうしの接触ができない");
            Expect(maxSpeed < 20, "切れる橋: 速さが 20 m/s を超えた(発散)");
            return world.StateHash();
        };

        const uint64_t hash = run();
        Expect(run() == hash, "切れる橋: 2 回目の実行が食い違った");
        return hash;
    }

    // --- ジョイントの強さを材料と断面から(T-1621・D-761・ADR-0636)---

    bool Rejects(const sim::PhysicsSceneJoint& joint, std::string_view what) {
        const auto strength = sim::ResolveJointStrength(joint);
        if (strength) {
            Log(Channel::Physics, Level::Error, "強さの書き間違い({})が通ってしまった", what);
            return false;
        }

        Log(Channel::Physics, Level::Info, "強さの書き間違い({}): {}", what, strength.error());
        return true;
    }

    // 手の計算と合うか・直接の値がそのまま通るか・0 に切れた向きは 1 か
    void TestJointStrengthValues() {
        // 12.5 cm 角(2^17 × 2^-20 m): A = 1/64 m² = 2^34(2^-40 m²)・S = 0.125³ ÷ 6 m³ = 2^51 ÷ 6 ÷ 2^12(2^-48 m³)
        constexpr int64_t SIDE = (int64_t)1 << 17;
        constexpr int64_t AREA = (int64_t)1 << 34;
        constexpr int64_t MODULUS = ((int64_t)1 << 39) / 6;
        const sim::PhysicsJointSection square = sim::MakeRectangleJointSection(SIDE, SIDE);
        Expect(square.area == AREA, "長方形の断面: 12.5 cm 角の断面積が 1/64 m² でない");
        Expect(square.modulus == MODULUS, "長方形の断面: 12.5 cm 角の断面係数が b h² / 6 でない");

        const sim::PhysicsJointSection flat = sim::MakeRectangleJointSection(4 * SIDE, SIDE);
        Expect(flat.modulus == ((int64_t)1 << 41) / 6,
               "長方形の断面: 平たい断面の断面係数が弱い軸(b h² / 6)の値でない");
        Expect(sim::MakeRectangleJointSection(0, SIDE).area == 0, "長方形の断面: 幅 0 で断面ができた");

        // σ 40 MPa: 引き σA = 625 kN・ずれ σA/2 = 312.5 kN・曲げ σS ≈ 13020.8 N·m
        constexpr int64_t SIGMA = 40000000;
        sim::PhysicsSceneJoint joint{.material = {.strengthPa = SIGMA, .sectionArea = AREA, .sectionModulus = MODULUS}};
        const auto strength = sim::ResolveJointStrength(joint);
        Expect(strength.has_value(), "材料の強さと断面で書いたジョイントが通らない");
        if (!strength)
            return;

        const int64_t torque = (SIGMA * MODULUS) >> 32;
        Log(Channel::Physics, Level::Info,
            "材料の強さ 40 MPa・12.5 cm 角: 引き {:.1f} N・ずれ {:.1f} N・曲げ {:.3f} N·m", strength->force / 65536.0,
            strength->shear / 65536.0, strength->torque / 65536.0);
        Expect(strength->force == 625000 * NEWTON, "引きの強さが手の計算 σA = 625 kN と合わない");
        Expect(strength->shear == 312500 * NEWTON, "ずれの強さが手の計算 σA/2 = 312.5 kN と合わない");
        Expect(strength->torque == torque, "曲げの強さが手の計算 σS と合わない");
        Expect(std::abs(strength->torque / 65536.0 - 40e6 * 0.125 * 0.125 * 0.125 / 6) < 0.01,
               "曲げの強さが σ b h² / 6 ≈ 13020.8 N·m から離れた");

        // ずれの強さ τ を書いた時は τA(10 MPa → 156.25 kN)
        joint.material.shearStrengthPa = 10000000;
        Expect(sim::ResolveJointStrength(joint).value_or(sim::PhysicsJointStrength{}).shear == 156250 * NEWTON,
               "ずれの強さ τ を書いた時の τA が合わない");

        // 0 に切れる小さい値は 1(0 は「切れない」なので、いちばん弱い値にする)
        const sim::PhysicsSceneJoint tiny{.material = {.strengthPa = 1, .sectionArea = 1, .sectionModulus = 1}};
        const sim::PhysicsJointStrength weakest = sim::ResolveJointStrength(tiny).value_or(sim::PhysicsJointStrength{});
        Expect(weakest.force == 1 && weakest.shear == 1 && weakest.torque == 1, "0 に切れた強さが 1 にならない");

        // 直接の値はそのまま(切れる橋の書き方)
        const sim::PhysicsSceneJoint direct{.breakForce = 7, .breakTorque = 400 * NEWTON};
        const sim::PhysicsJointStrength passed = sim::ResolveJointStrength(direct).value_or(
            sim::PhysicsJointStrength{});
        Expect(passed.force == 7 && passed.shear == 0 && passed.torque == 400 * NEWTON, "直接の値が変わった");
    }

    // 書き間違いは理由の文で止まり、世界を作る所(CPU の PhysicsWorld・GPU の Create が通る MakePhysicsJoint)で例外になる
    void TestJointStrengthMistakes() {
        const sim::PhysicsSceneJointMaterial good{
            .strengthPa = 1000000, .sectionArea = 1 << 30, .sectionModulus = 1 << 30};
        sim::PhysicsSceneJoint joint{.material = good};

        joint.breakForce = -1;
        Expect(Rejects(joint, "直接の値が負"), "直接の値が負でも通った");
        joint.breakForce = 0;

        joint.material.strengthPa = -1;
        Expect(Rejects(joint, "材料の強さが負"), "材料の強さが負でも通った");
        joint.material = good;

        joint.material.sectionModulus = 0;
        Expect(Rejects(joint, "断面係数が欠け"), "断面係数が無くても通った");
        joint.material = good;

        joint.material.strengthPa = 0;
        Expect(Rejects(joint, "材料の強さが欠け"), "断面だけで通った");
        joint.material = good;

        joint.breakTorque = 400 * NEWTON;
        Expect(Rejects(joint, "両方の書き方"), "直接の値と材料の両方で通った");
        joint.breakTorque = 0;

        joint.material.strengthPa = std::numeric_limits<int64_t>::max();
        joint.material.sectionArea = std::numeric_limits<int64_t>::max();
        Expect(Rejects(joint, "桁あふれ"), "収まらない強さが通った");

        // 世界を作る所で止まる
        sim::PhysicsScene scene = sim::MakeBridgeBreakMaterialScene();
        scene.joints[1].breakTorque = 400 * NEWTON;
        bool threw = false;
        try {
            [[maybe_unused]] const sim::PhysicsWorld world(scene,
                                                           sim::PhysicsParametersFor(sim::StandardWorldPhysics()));
        } catch (const std::invalid_argument& error) {
            threw = true;
            Log(Channel::Physics, Level::Info, "書き間違いの場面で世界を作ると: {}", error.what());
        }

        Expect(threw, "書き間違いの場面で世界ができてしまった");
    }

    // 材料で書いた橋 = 同じ値を直接書いた橋(ハッシュが同じ)・材料で書いた橋も箱で切れる
    void TestJointStrengthScene() {
        const sim::PhysicsScene material = sim::MakeBridgeBreakMaterialScene();
        sim::PhysicsScene direct = material;
        for (sim::PhysicsSceneJoint& joint : direct.joints) {
            const sim::PhysicsJointStrength strength = sim::ResolveJointStrength(joint).value_or(
                sim::PhysicsJointStrength{});
            joint.material = {};
            joint.breakForce = strength.force;
            joint.breakShear = strength.shear;
            joint.breakTorque = strength.torque;
        }

        const sim::PhysicsJointStrength middle = sim::ResolveJointStrength(material.joints[1])
                                                     .value_or(sim::PhysicsJointStrength{});
        Log(Channel::Physics, Level::Info, "材料で書いた橋の真ん中: 引き {:.1f} N・ずれ {:.1f} N・曲げ {:.3f} N·m",
            middle.force / 65536.0, middle.shear / 65536.0, middle.torque / 65536.0);
        Expect(std::abs(middle.torque / 65536.0 - 400) < 1, "材料で書いた橋の曲げの強さが約 400 N·m でない");

        Expect(TestBridgeBreak(material) == TestBridgeBreak(direct),
               "材料で書いた橋と、同じ値を直接書いた橋のハッシュが違う");
    }

    // --- 物の連立(T-1555 本 4・ADR-0591 の (B2))---

    // 3 塊の列(18 × 18)の連立を、整数のブロックの LDLᵀ と double の密な消去で解いて比べる(1e-6 以内)
    void TestObjectLdlt() {
        TestRandom random;
        constexpr int32_t n = 3;
        constexpr int32_t size = n * 6;
        std::vector<std::vector<double>> dense(size, std::vector<double>(size, 0.0));
        sim::PhysicsObjectMatrix matrix;
        matrix.diagonal.assign(n, PxMat6{});
        for (int32_t k = 0; k < n; ++k) {
            for (int32_t i = 0; i < 6; ++i)
                matrix.diagonal[k].m[i * 6 + i] = (int64_t)1 << (20 + 3 * k + (i % 3));
        }

        // 塊 k と k + 1 をつなぐ行 4 本ずつ(k J Jᵀ。硬さは対角の 2^4〜2^16 倍)
        for (int32_t k = 0; k + 1 < n; ++k) {
            PxMat6 between{};
            for (int32_t row = 0; row < 4; ++row) {
                int64_t ja[6], jb[6];
                for (int32_t i = 0; i < 6; ++i) {
                    ja[i] = (int64_t)((random.Unit() * 2 - 1) * (double)(1 << 30));
                    jb[i] = (int64_t)((random.Unit() * 2 - 1) * (double)(1 << 30));
                }

                const int64_t penalty = (int64_t)1 << (24 + 3 * row);
                for (int32_t i = 0; i < 6; ++i) {
                    const int64_t sa = FxMulShiftS64(penalty, ja[i], PX_UNIT_SHIFT);
                    const int64_t sb = FxMulShiftS64(penalty, jb[i], PX_UNIT_SHIFT);
                    for (int32_t j = 0; j < 6; ++j) {
                        matrix.diagonal[k].m[i * 6 + j] += FxMulShiftS64(sa, ja[j], PX_UNIT_SHIFT);
                        matrix.diagonal[k + 1].m[i * 6 + j] += FxMulShiftS64(sb, jb[j], PX_UNIT_SHIFT);
                        between.m[i * 6 + j] += FxMulShiftS64(sb, ja[j], PX_UNIT_SHIFT);
                    }
                }
            }

            matrix.offDiagonal.push_back({.row = k + 1, .column = k, .block = between});
            for (int32_t i = 0; i < 6; ++i) {
                for (int32_t j = 0; j < 6; ++j) {
                    dense[(k + 1) * 6 + i][k * 6 + j] = (double)between.m[i * 6 + j];
                    dense[k * 6 + j][(k + 1) * 6 + i] = (double)between.m[i * 6 + j];
                }
            }
        }

        std::vector<PxVec6> rhs(n);
        std::vector<double> g(size);
        for (int32_t k = 0; k < n; ++k) {
            for (int32_t i = 0; i < 6; ++i) {
                for (int32_t j = 0; j < 6; ++j)
                    dense[k * 6 + i][k * 6 + j] = (double)matrix.diagonal[k].m[i * 6 + j];

                rhs[k].v[i] = (int64_t)((random.Unit() * 2 - 1) * (double)((int64_t)1 << 40));
                g[k * 6 + i] = (double)rhs[k].v[i];
            }
        }

        const sim::PhysicsObjectPlan plan = sim::BuildPhysicsObjectPlan(n, {{0, 1}, {1, 2}});
        std::vector<int64_t> words(plan.Words());
        sim::LoadPhysicsObjectMatrix(plan, matrix, words);
        sim::FactorPhysicsObject(plan, words);
        const int32_t exponent = sim::LoadPhysicsObjectRhs(plan, rhs, words);
        sim::SolvePhysicsObject(plan, words);
        const std::vector<PxVec6> solution = sim::ReadPhysicsObjectSolution(plan, exponent, words);

        // double の Gauss の消去(部分ピボットなし。対称正定値)
        for (int32_t c = 0; c < size; ++c) {
            for (int32_t r = c + 1; r < size; ++r) {
                const double factor = dense[r][c] / dense[c][c];
                for (int32_t j = c; j < size; ++j)
                    dense[r][j] -= factor * dense[c][j];

                g[r] -= factor * g[c];
            }
        }

        std::vector<double> x(size);
        for (int32_t r = size - 1; r >= 0; --r) {
            double sum = g[r];
            for (int32_t j = r + 1; j < size; ++j)
                sum -= dense[r][j] * x[j];

            x[r] = sum / dense[r][r];
        }

        double largest = 0;
        double error = 0;
        for (int32_t k = 0; k < n; ++k) {
            for (int32_t i = 0; i < 6; ++i) {
                const double expected = x[k * 6 + i] * (double)(1 << 24);  // Δ の解は H X = g × 2^24
                largest = std::max(largest, std::abs(expected));
                error = std::max(error, std::abs(expected - (double)solution[k].v[i]));
            }
        }

        Log(Channel::Physics, Level::Info, "物の連立の解: 段 {}・ブロック {}・最大の解 {:.3e}・誤差 {:.3e}(比 {:.2e})",
            plan.levelCount, plan.blockCount, largest, error, error / largest);
        Expect(error <= largest * 1e-6, "物の連立の解が double の解と 1e-6 を超えて違う");
    }

    sim::PhysicsScene WithObjects(sim::PhysicsScene scene) {
        scene.objectDirectSolve = true;
        scene.name += "(物の連立)";
        return scene;
    }

    void TestObjects() {
        TestObjectLdlt();

        // 物の無い場面(積み木)は、物の連立を入れても前の版とビット一致
        const sim::PhysicsScene stack = sim::MakeStackScene();
        const auto hashOf = [](const sim::PhysicsScene& scene, uint64_t ticks) {
            sim::PhysicsWorld world(scene, sim::PhysicsParametersFor(sim::StandardWorldPhysics()));
            for (uint64_t tick = 0; tick < ticks; ++tick)
                world.Step();

            return world.StateHash();
        };
        Expect(hashOf(WithObjects(stack), 300) == hashOf(stack, 300), "積み木: 物の連立を入れるとハッシュが変わった");

        // 鎖 10 本(物 1 つ・10 塊): 留める点が 3 cm 以内・最後の 2 s は 2 mm 以内・発散しない・2 回の実行で一致。
        // (B2) は硬さの増えを小刻みの終わりに 1 回だけ入れるので、落ち始めの数ティックは色の解き(反復ごとに増える)より柔らかい
        // (2026-12-04: 最大の離れ 色の解き 5.0 mm → 物の連立 22.2 mm・最後の 2 s 1.1 → 1.7 mm)
        const sim::PhysicsScene chain = sim::MakeChainScene();
        const JointRun before = RunJointScene(chain);
        const JointRun hang = RunJointScene(WithObjects(chain));
        Expect(hang.maxGap < 0.03, "鎖(物の連立): 留める点が 3 cm 以上離れた");
        Expect(hang.maxSpeed < 20, "鎖(物の連立): 速さが 20 m/s を超えた(発散)");
        Expect(hang.lateGap < 0.002, "鎖(物の連立): 最後の 2 s に留める点が 2 mm 以上離れた");
        Log(Channel::Physics, Level::Info,
            "鎖の離れ(色の解き → 物の連立): 最大 {:.2f} → {:.2f} mm・最後の 2 s {:.2f} → {:.2f} mm",
            before.maxGap * 1000, hang.maxGap * 1000, before.lateGap * 1000, hang.lateGap * 1000);
        Expect(RunJointScene(WithObjects(chain)).hash == hang.hash, "鎖(物の連立): 2 回目の実行が食い違った");

        // 橋(板 2 枚が物): 留める点が 5 mm 以内・箱が板の上で止まる
        const JointRun hold = RunJointScene(WithObjects(sim::MakeBridgeScene()));
        Expect(hold.maxGap < 0.005, "橋(物の連立): 留める点が 5 mm 以上離れた");
        Expect(hold.lateSpeed < 0.01, "橋(物の連立): 最後の 2 s に 1 cm/s 以上で動いている");
        Expect(hold.lastY > 1.15 && hold.lastY < 1.25, "橋(物の連立): 箱が板の上に載っていない");

        sim::PhysicsWorld world(WithObjects(chain), sim::PhysicsParametersFor(sim::StandardWorldPhysics()));
        world.Step();
        Expect(world.Objects().size() == 1 && world.Objects()[0].bodyCount >= 2,
               "鎖(物の連立): 物が 1 つにまとまらない");
        Log(Channel::Physics, Level::Info, "鎖の物: 塊 {}・段 {}・分解 {} 回・代入 {} 回(1 刻み)",
            world.Stats().largestObject, world.Stats().objectLevels, world.Stats().objectFactors,
            world.Stats().objectSolves);
    }

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "math";
    if (mode == "math") {
        TestSqrt128();
        TestSolve6();
    } else if (mode == "scene" && argc > 2)
        TestScene(argv[2], FULL_BY_DEFAULT || (argc > 3 && std::string_view(argv[3]) == "--full"));
    else if (mode == "gravity")
        TestGravity();
    else if (mode == "energy")
        TestEnergy();
    else if (mode == "rolling")
        TestRolling();
    else if (mode == "convex") {
        TestConvexHull();
        TestConvexDrop();
        TestConvexPile();
    } else if (mode == "joints")
        TestJoints();
    else if (mode == "objects")
        TestObjects();
    else if (mode == "joint_break") {
        TestJointDamageStep();
        TestBridgeBreak(sim::MakeBridgeBreakScene());
    } else if (mode == "joint_strength") {
        TestJointStrengthValues();
        TestJointStrengthMistakes();
        TestJointStrengthScene();
    } else {
        Log(Channel::Physics, Level::Error,
            "使い方: physics_test math | gravity | energy | rolling | convex | joints | joint_break | joint_strength | "
            "objects | scene "
            "stack|mass_ratio|pile [--full]");
        failureCount = 1;
    }

    Log(Channel::Physics, failureCount == 0 ? Level::Info : Level::Error, "physics_test {}: {}", mode,
        failureCount == 0 ? "OK" : "FAILED");
    SingletonFinalizer::Finalize();
    return failureCount == 0 ? 0 : 1;
}
