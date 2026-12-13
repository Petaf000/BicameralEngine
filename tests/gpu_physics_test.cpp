// gpu_physics_test.cpp — 整数の AVBD の 1 刻みを GPU の Compute(sim::GpuPhysics、shaders/sim/physics_step.hlsl)で走らせ、
// CPU リファレンス(sim::PhysicsWorld)とビット一致することを確かめる(T-0090)。
// 区間(--segment 刻み)ごとに GPU の物を全部読み戻し、状態のハッシュと統計(食い込み・接触の数・色の数)を CPU と比べる。
// GPU はもう 1 回走らせ、区間ごとのハッシュが 1 回目と同じこと(2 回の実行で一致)も確かめる。
// 引数: gpu_test_options.h(--warp・--queue)と --scene stack|mass_ratio|pile|wall・--gravity µm/s²(既定は標準の重力。T-0423)・--ticks n(既定: release は場面の全部、debug は 120)・--segment n(既定 60)
//   --broadphase compute|graph: 広域の選別 → 接触の幾何を Compute の 2 パスか Work Graph か(既定 graph。T-0092)
//   --solver compute|graph|list: 色ごとの解き方を Compute の Dispatch か Work Graph か、色ごとの物の一覧の間接の Dispatch か
//     (既定 list。T-0092・T-1627)
//   --broadphase-pairs grid|all: 広域の選別の候補を格子のハッシュから探すか総当たりか(既定 grid。同じ結果。T-1627)
//   --scene wall: れんが 300 個の壁(1 つの大きな島)
//   --scene pendulum|chain|bridge|bridge_break|bridge_break_material: ジョイントの場面(振り子・鎖 10 本・板 2 枚の橋・切れる橋・材料で書いた切れる橋。T-1556・T-1570・T-1621)
//   --keep-empty-colors: 使わない色の解も投げる(述語で飛ばさない。T-0094 の比べる用)
//   --profile: CPU とは比べず、2 回目の実行でパスの種類ごとの GPU 時間(タイムスタンプ)を出す(T-0092)
//   --iterations n / --color-rounds n: 反復の回数と彩色の回数を替える(測りの口。既定は変えない。T-1410)。
//     反復を減らした時は接触の探し直しを反復の真ん中に寄せる。止まり方(最後の区間の食い込みと動き)を最後に出す
//   --gravity-change 刻み:µm/s²[,刻み:µm/s²...]: その刻みの始めから重力を替える(環境の値のホットリロード。T-0444)。
//     GPU は GpuPhysics::SetGravity、CPU は PhysicsWorld::SetGravity を同じ刻みの境目で呼ぶ
//   --scene convex_drop|convex_pile|convex_heap: 丸めた凸の場面(T-1591)。当たりの式が float(D-749)なので CPU とはビット一致でなく
//     許容誤差で比べる(D-709): 区間の終わりの接触の数の差の和 / CPU の接触の数の和 < 1 %・物の位置の差の最大 < --position-tolerance mm
//     (既定 5)。同じ機械の 2 回の実行はビット一致。convex_heap は丸めた立方八面体 --count 個(既定 64)を格子に積んで落とす(費用の測り)。
//     --tolerance-report-only: 軌跡の差を出すだけで落とさない(山のように軌跡が分かれていく場面。2 回の一致と overflow は見る)
//   --scene impact_rounded|impact_box --impact n: 試作 physics_lab --impact の 7 場面の n 番目(0〜6)の割れた直後の欠片(T-1592)。
//     丸めた凸(塊ごとに凸包 1 つ)か箱。置いた時・積もった後の食い込みと止まった刻みを試作と同じ測りで出す(--segment 1 で刻みごと)
//   --pairs-per-body n / --incident-per-body n: GPU の組の池の大きさ(物の数 × n。平均で、持ち主 1 つの上限ではない。T-1637)と
//     物の組の一覧の数(既定は GpuPhysicsOptions。T-1602)。要った組の数(GpuPhysicsStats::pairsNeeded)はいつも出し、
//     overflow の時は要った組の一覧の数(incidentNeeded)も出す
//   --joints-per-body n: impact_* の場面で全域木の後に足すジョイントの物 1 つあたりの上限(既定 8・0 = 上限なし。T-1602)
//   --penetration-trace mm: 食い込みがこれを超えた刻み(CPU は一番深い組の点も)を出す / --pile-rounding-divisor n: convex_pile の丸め(T-1592)
//   --scene convex_contacts: 当たりの有無の比べ(T-1591)。向きの違う丸めた凸(3 種)を格子に近づけて置き、無重力で 1 刻み進め、
//     組ができた物の対の集まりを CPU と GPU で比べる(違う対の数 / 両方の和集合 < 1 %)
//   --crossdevice: CPU と比べず、同じ場面を本物の GPU と WARP で回して結論の量(山の重心の高さ・頂上・広がり・床の下の物・
//     convex_drop は止まった位置)を比べる(T-1620・D-755 = 端末をまたいで法則が同じ。許容は ADR-0638。--warp は使わない)
#include "sim/gpu_physics.h"
#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/debug_ring.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu_test_options.h"
#include "impact_lab.h"
#include "sim/physics_scene.h"
#include "sim/physics_world.h"
#include "sim/world_physics.h"
#include "standard_world_physics.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace bicameral;
using namespace bicameral::physics;

namespace {

    // debug の CPU リファレンスは release の約 20 倍遅い(physics_test と同じ)ので、debug の ctest は初めの部分だけ
#ifdef NDEBUG
    constexpr uint64_t DEFAULT_TICK_LIMIT = UINT64_MAX;
#else
    constexpr uint64_t DEFAULT_TICK_LIMIT = 120;
#endif

    struct PhysicsTestOptions {
        std::string sceneName = "stack";
        uint64_t tickLimit = DEFAULT_TICK_LIMIT;
        uint64_t segmentTicks = 60;
        bool profile = false;
        bool broadphaseGraph = true;
        bool broadphaseGrid = true;                                         // T-1627
        sim::GpuPhysicsSolver solver = sim::GpuPhysicsSolver::ComputeList;  // 既定(T-1627)
        bool skipEmptyColors = true;
        uint32_t iterations = 0;                                    // 0 = 既定(PxDefaultParameters)。T-1410
        uint32_t dispatchedColors = 0;                              // 0 = 全部(T-1523 の測り)
        uint32_t colorRounds = 0;                                   // 0 = 既定(GpuPhysicsOptions)。T-1410
        uint32_t pairsPerBody = 0;                                  // 0 = 既定(GpuPhysicsOptions)。T-1637
        uint32_t incidentPerBody = 0;                               // 0 = 既定(GpuPhysicsOptions)。T-1602
        int jointsPerBody = 8;                                      // impact_* の場面のジョイントの選び(T-1602)
        uint32_t rollingResistanceQ16 = 0;                          // 全部の物の転がりの抵抗(--rolling。T-1555)
        sim::WorldPhysics world = sim::StandardWorldPhysics();      // 世界の重力(--gravity µm/s²。T-0423)
        std::vector<std::pair<uint64_t, uint32_t>> gravityChanges;  // (刻み, その刻みからの重力 µm/s²)。T-0444
        uint32_t convexCount = 64;                                  // convex_heap の物の数(T-1591)
        double positionToleranceMillimeters = 5.0;                  // 丸めた凸の場面の位置の差の上限(T-1591)
        bool tolerant = false;             // 丸めた凸の場面: CPU とは許容誤差で比べる(場面から決める。T-1591)
        bool toleranceReportOnly = false;  // 軌跡の差を出すだけ(--tolerance-report-only)
        bool crossDevice = false;          // 本物の GPU と WARP で回して結論を比べるだけ(--crossdevice。T-1620)
        int impactIndex = 0;               // impact_rounded / impact_box の 7 場面の番号(--impact。T-1592)
        // convex_pile の丸め = 一番短い半分の辺 / これ(0 = 丸め 0。T-1592 の切り分け)
        uint32_t pileRoundingDivisor = 4;
        // 0 より大きければ、食い込みがこれを超えた刻みを出す(T-1592 の切り分け)
        double penetrationTraceMillimeters = 0;
    };

    // 刻み tick の始めに替える重力があれば当てる(GpuPhysics と PhysicsWorld のどちらにも)
    template <typename Physics>
    void ApplyGravityChange(Physics& physics, const PhysicsTestOptions& options, uint64_t tick) {
        for (const auto& [changeTick, gravity] : options.gravityChanges) {
            if (changeTick == tick)
                physics.SetGravity(sim::PhysicsGravityFor({.gravityMicrometersPerSecond2 = gravity}));
        }
    }

    // 止まり方(T-1410): 最後の区間の食い込みと、最後の 2 つの区間の境の間の動き
    struct Settling {
        int64_t maxPenetrationAll = 0;    // 全区間の最大(2^-20 m)
        uint64_t maxPenetrationTick = 0;  // 最大が出た区間の終わりの刻み
        int64_t maxPenetrationLast = 0;   // 最後の区間の終わり(2^-20 m)
        int64_t maxMoveLast = 0;          // 最後の区間に一番動いた物の動き(各軸の最大。2^-20 m)
        int64_t maxSpeedLast = 0;         // 最後の区間の終わりの一番速い物(各軸の最大。2^-20 m/s)
        uint32_t overflow = 0;            // 全区間の OR
        uint32_t maxColorCount = 0;
        uint32_t maxContactCount = 0;  // 区間の終わりの接触の点の数の最大(費用の測りの組の数の目安。T-1591)
        uint32_t pairsNeeded = 0;      // 小刻みの組の数(池の全体)の最大(GpuPhysicsStats::pairsNeeded。T-1637)

        // --- 割れた欠片の場面の比べ(T-1592。試作 physics_lab --impact と同じ測り。--segment 1 で刻みごと)---
        int64_t firstPenetration = -1;  // 初めの区間の終わり(= 置いた時の重なり。2^-20 m)
        int64_t laterPenetration = 0;   // 刻み 30 より後の区間の終わりの最大(積もった後)
        uint64_t lastMovingTick = 0;    // 一番速い物が 0.02 m/s 以上だった最後の区間の終わり
    };

    constexpr uint64_t POP_WINDOW_TICKS = 30;                  // 割れた直後に弾けを見る刻み(試作の POP_WINDOW)
    constexpr int64_t SETTLE_SPEED = (int64_t)(1 << 20) / 50;  // 止まったとみなす速さ 0.02 m/s(試作の sleepSpeed)

    // 丸めた凸の場面の CPU との差(許容誤差で比べる。T-1591・D-709)
    struct Tolerance {
        uint64_t contactDifference = 0;          // 区間の終わりの接触の数の差の和
        uint64_t cpuContacts = 0;                // 区間の終わりの CPU の接触の数の和
        int64_t maxPositionDifference = 0;       // 物の位置の差(各軸の最大)の最大(2^-20 m)
        int64_t cpuMaxPenetration = 0;           // 区間の終わりの CPU の食い込みの最大(2^-20 m。GPU は止まり方に出る)
        int64_t cpuMaxPenetrationEveryTick = 0;  // 全部の刻みの CPU の食い込みの最大(2^-20 m。T-1592)
        uint64_t cpuMaxPenetrationTick = 0;      // それが出た刻み(Step の後の Tick)
    };

    struct GpuRun {
        std::vector<uint64_t> hashes;  // 区間の終わりごと
        double gpuMilliseconds = 0;    // 投げてから終わるまで(読み戻しを含む)の合計
        Settling settling;
        Tolerance tolerance;
        std::vector<sim::PhysicsBody> finalBodies;  // 最後の区間の終わり(T-1620)
    };

    int64_t AbsoluteValue(int64_t value) {
        return value < 0 ? -value : value;
    }

    int64_t MaxComponent(const physics::PxVec3& vector) {
        return std::max({AbsoluteValue(vector.x), AbsoluteValue(vector.y), AbsoluteValue(vector.z)});
    }

    // 区間の終わりの読み戻しから止まり方を更新する(previous は前の区間の終わりの物)
    void UpdateSettling(Settling& settling, const sim::GpuPhysicsStats& stats,
                        const std::vector<sim::PhysicsBody>& bodies, const std::vector<sim::PhysicsBody>& previous,
                        uint64_t tick) {
        if (stats.maxPenetration > settling.maxPenetrationAll)
            settling.maxPenetrationTick = tick;

        settling.maxPenetrationAll = std::max(settling.maxPenetrationAll, stats.maxPenetration);
        settling.maxPenetrationLast = stats.maxPenetration;
        if (settling.firstPenetration < 0)
            settling.firstPenetration = stats.maxPenetration;

        if (tick > POP_WINDOW_TICKS)
            settling.laterPenetration = std::max(settling.laterPenetration, stats.maxPenetration);

        settling.overflow |= stats.overflow;
        settling.maxColorCount = std::max(settling.maxColorCount, stats.colorCount);
        settling.maxContactCount = std::max(settling.maxContactCount, stats.contactCount);
        settling.pairsNeeded = std::max(settling.pairsNeeded, stats.pairsNeeded);
        settling.maxMoveLast = 0;
        settling.maxSpeedLast = 0;
        for (size_t index = 0; index < bodies.size(); ++index) {
            settling.maxSpeedLast = std::max(settling.maxSpeedLast, MaxComponent(bodies[index].velocity));
            if (MaxComponent(bodies[index].velocity) >= SETTLE_SPEED)
                settling.lastMovingTick = tick;

            if (index >= previous.size())
                continue;

            const physics::PxVec3 move = physics::PxMakeVec3(bodies[index].position.x - previous[index].position.x,
                                                             bodies[index].position.y - previous[index].position.y,
                                                             bodies[index].position.z - previous[index].position.z);
            settling.maxMoveLast = std::max(settling.maxMoveLast, MaxComponent(move));
        }
    }

    // 2^-20 m → mm
    double Millimeters(int64_t value) {
        return (double)value * 1000.0 / (double)(1 << 20);
    }

    void ReportSettling(const Settling& settling) {
        Log(Channel::Physics, Level::Info,
            "止まり方: 食い込み 最大 {:.3f} mm(刻み {})/ 最後 {:.3f} mm・最後の区間の動き {:.3f} mm・最後の速さ {:.3f} "
            "mm/s・"
            "色 最大 {}・接触の点 最大 {}・組 最大 {}・overflow {:#x}",
            Millimeters(settling.maxPenetrationAll), settling.maxPenetrationTick,
            Millimeters(settling.maxPenetrationLast), Millimeters(settling.maxMoveLast),
            Millimeters(settling.maxSpeedLast), settling.maxColorCount, settling.maxContactCount, settling.pairsNeeded,
            settling.overflow);
        Log(Channel::Physics, Level::Info,
            "割れた欠片の測り(T-1592): 食い込み 置いた時 {:.3f} mm・積もった後(刻み {} より後){:.3f} mm・最後に 0.02 "
            "m/s "
            "以上で動いた刻み {}",
            Millimeters(std::max<int64_t>(settling.firstPenetration, 0)), POP_WINDOW_TICKS,
            Millimeters(settling.laterPenetration), settling.lastMovingTick);
    }

    // 試験の値(--iterations)を当てた物理の値
    physics::PxParameters TestParameters(const PhysicsTestOptions& options) {
        physics::PxParameters parameters = sim::PhysicsParametersFor(options.world);
        if (options.iterations == 0)
            return parameters;

        parameters.iterations = options.iterations;
        if (parameters.recollideIteration != physics::PX_NO_RECOLLIDE &&
            parameters.recollideIteration >= options.iterations)
            parameters.recollideIteration = options.iterations / 2;

        return parameters;
    }

    // --- 丸めた凸の場面(T-1591。CPU の手本 physics_test の TestConvexDrop・TestConvexPile と同じ形)---
    constexpr int64_t METER = 1 << 20;

    // 立方体 3 × 3 × 3 から角 8 つを除いた格子の点 = 立方八面体(格子 0.25 m)
    sim::PhysicsSceneConvex MakeCuboctahedron(int64_t rounding) {
        sim::PhysicsSceneConvex shape{.latticeStep = METER / 4, .rounding = rounding};
        for (int x = -1; x <= 1; ++x) {
            for (int y = -1; y <= 1; ++y) {
                for (int z = -1; z <= 1; ++z) {
                    if (std::abs(x) + std::abs(y) + std::abs(z) < 3)
                        shape.lattice.push_back({x, y, z});
                }
            }
        }

        return shape;
    }

    // 丸めた立方体(芯 0.8 m・丸め 0.1 m)を地面へ落とす
    sim::PhysicsScene MakeConvexDropScene() {
        constexpr int64_t CORE = METER * 2 / 5;
        constexpr int64_t ROUNDING = METER / 10;
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "convex_drop";
        scene.tickCount = 120;
        scene.bodies.resize(2);
        sim::PhysicsSceneBody& body = scene.bodies[1];
        body.halfExtent = {CORE + ROUNDING, CORE + ROUNDING, CORE + ROUNDING};
        body.massMilligrams = 100 * 1000000ull;
        body.position = {0, CORE + ROUNDING + METER / 20, 0};
        sim::PhysicsSceneConvex shape{.latticeStep = CORE, .rounding = ROUNDING};
        for (int corner = 0; corner < 8; ++corner)
            shape.lattice.push_back({corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});

        scene.convexShapes.push_back(shape);
        body.convex = 0;
        return scene;
    }

    // 箱の山(pile。50 個・囲いつき)の落ちる箱を、同じ大きさの丸めた直方体に(丸め = 一番短い半分の辺の 1/roundingDivisor。既定 1/4。
    // 0 = 丸め 0 の凸。格子 1/1024 m)
    sim::PhysicsScene MakeConvexPileScene(uint32_t roundingDivisor) {
        constexpr int64_t LATTICE = METER / 1024;
        sim::PhysicsScene scene = sim::MakePileScene(1);
        scene.name = "convex_pile";
        for (sim::PhysicsSceneBody& body : scene.bodies) {
            if (body.massMilligrams == 0)
                continue;

            const int64_t shortest = std::min({body.halfExtent[0], body.halfExtent[1], body.halfExtent[2]});
            const int64_t rounding = roundingDivisor == 0 ? 0 : shortest / roundingDivisor;
            sim::PhysicsSceneConvex shape{.latticeStep = LATTICE, .rounding = rounding};
            for (int corner = 0; corner < 8; ++corner) {
                std::array<int32_t, 3> point{};
                for (int axis = 0; axis < 3; ++axis) {
                    const auto core = (int32_t)((body.halfExtent[(size_t)axis] - rounding) / LATTICE);
                    point[(size_t)axis] = (corner >> axis & 1) != 0 ? core : -core;
                }

                shape.lattice.push_back(point);
            }

            body.convex = (int32_t)scene.convexShapes.size();
            scene.convexShapes.push_back(shape);
        }

        return scene;
    }

    // 丸めた立方八面体 count 個を、0.7 m 間隔の格子(一辺 ⌈count^(1/3)⌉)に少しずつずらして積み落とす(費用の測り)
    sim::PhysicsScene MakeConvexHeapScene(uint32_t count) {
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = std::format("convex_heap_{}", count);
        scene.tickCount = 240;
        scene.bodies.resize(1);
        scene.convexShapes.push_back(MakeCuboctahedron(METER / 16));
        auto side = (int64_t)1;
        while (side * side * side < (int64_t)count)
            ++side;

        constexpr int64_t SPACING = METER * 7 / 10;
        for (int64_t i = 0; i < (int64_t)count; ++i) {
            const int64_t x = i % side;
            const int64_t z = (i / side) % side;
            const int64_t y = i / (side * side);
            const int64_t jitter = (i % 3 - 1) * METER / 32;
            scene.bodies.push_back({.halfExtent = {METER / 4, METER / 4, METER / 4},
                                    .massMilligrams = 20 * 1000000ull,
                                    .position = {(x - side / 2) * SPACING + jitter, METER / 2 + y * SPACING,
                                                 (z - side / 2) * SPACING - jitter},
                                    .convex = 0});
        }

        return scene;
    }

    // 当たりの有無の比べ(T-1591): 丸めた凸 3 種(立方八面体・丸めた立方体・細長い丸めた直方体)を、ばらばらの向きで 0.62 m 間隔(±8 cm)の
    // 格子 6 × 6 × 6 に置く(隣どうしが触れる・余裕の前後で離れる対が混ざる)。向きと位置のずれは番号のハッシュから(試験だけ double)
    sim::PhysicsScene MakeConvexContactsScene() {
        constexpr int64_t SIDE = 6;
        constexpr int64_t SPACING = METER * 62 / 100;
        sim::PhysicsScene scene = sim::MakeStackScene();
        scene.name = "convex_contacts";
        scene.tickCount = 1;
        scene.bodies.resize(1);
        scene.convexShapes.push_back(MakeCuboctahedron(METER / 16));
        sim::PhysicsSceneConvex cube{.latticeStep = METER / 5, .rounding = METER / 20};
        sim::PhysicsSceneConvex bar{.latticeStep = METER / 10, .rounding = METER / 32};
        for (int corner = 0; corner < 8; ++corner) {
            cube.lattice.push_back({corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});
            bar.lattice.push_back({corner & 1 ? 3 : -3, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1});
        }

        scene.convexShapes.push_back(cube);
        scene.convexShapes.push_back(bar);
        const auto unit = [](uint64_t i, uint32_t salt) {
            uint64_t x = i * 0x9E3779B97F4A7C15ull + salt * 0xBF58476D1CE4E5B9ull + 0x1591ull;
            x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
            x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
            x ^= x >> 31;
            return (double)(x >> 11) / (double)(1ull << 53) * 2.0 - 1.0;
        };
        for (int64_t i = 0; i < SIDE * SIDE * SIDE; ++i) {
            const auto index = (uint64_t)i;
            const std::array<double, 4> q = {unit(index, 0), unit(index, 1), unit(index, 2), unit(index, 3) + 1.5};
            const double norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            std::array<int32_t, 4> rotation{};
            for (size_t k = 0; k < 4; ++k)
                rotation[k] = (int32_t)std::lround(q[k] / norm * (double)(1 << 30));

            const auto jitter = [&](uint32_t salt) {
                return (int64_t)(unit(index, salt) * (double)(METER * 8 / 100));
            };
            scene.bodies.push_back(
                {.halfExtent = {METER / 4, METER / 4, METER / 4},
                 .massMilligrams = 20 * 1000000ull,
                 .position = {(i % SIDE) * SPACING + jitter(4), METER + (i / (SIDE * SIDE)) * SPACING + jitter(5),
                              ((i / SIDE) % SIDE) * SPACING + jitter(6)},
                 .rotation = rotation,
                 .convex = (int32_t)(i % 3)});
        }

        return scene;
    }

    sim::PhysicsScene MakeScene(std::string_view name, const PhysicsTestOptions& options) {
        if (name == "impact_rounded" || name == "impact_box") {
            auto scene = lab::MakeImpactEngineScene(options.impactIndex, name == "impact_rounded",
                                                    options.jointsPerBody);
            return scene ? *scene : sim::PhysicsScene{};
        }

        if (name == "convex_contacts")
            return MakeConvexContactsScene();

        if (name == "convex_drop")
            return MakeConvexDropScene();

        if (name == "convex_pile")
            return MakeConvexPileScene(options.pileRoundingDivisor);

        if (name == "convex_heap")
            return MakeConvexHeapScene(options.convexCount);

        if (name == "mass_ratio")
            return sim::MakeMassRatioScene();

        if (name == "pile")
            return sim::MakePileScene(1);

        if (name == "wall")
            return sim::MakeWallScene();

        if (name == "pendulum")
            return sim::MakePendulumScene();

        if (name == "chain")
            return sim::MakeChainScene();

        if (name == "bridge")
            return sim::MakeBridgeScene();

        if (name == "bridge_break")
            return sim::MakeBridgeBreakScene();

        if (name == "bridge_break_material")
            return sim::MakeBridgeBreakMaterialScene();

        return sim::MakeStackScene();
    }

    // 最初に食い違った物と欄をログに出す
    void ReportFirstDifference(const std::vector<sim::PhysicsBody>& cpu, const std::vector<sim::PhysicsBody>& gpu) {
        for (size_t i = 0; i < cpu.size() && i < gpu.size(); ++i) {
            const sim::PhysicsBody& a = cpu[i];
            const sim::PhysicsBody& b = gpu[i];
            const bool same = PxHashBody(0, a) == PxHashBody(0, b);
            if (same)
                continue;

            Log(Channel::Physics, Level::Error,
                "  物 {}: 位置 cpu ({}, {}, {}) / gpu ({}, {}, {})、速度 cpu ({}, {}, {}) / gpu ({}, {}, {})、色 cpu "
                "{} / gpu {}",
                i, a.position.x, a.position.y, a.position.z, b.position.x, b.position.y, b.position.z, a.velocity.x,
                a.velocity.y, a.velocity.z, b.velocity.x, b.velocity.y, b.velocity.z, a.color, b.color);
            return;
        }
    }

    // あふれの計器(T-1602): 印と、要った枠・一覧の数
    std::string OverflowMessage(const sim::GpuPhysicsStats& stats) {
        return std::format("GPU の固定の数が足りない(overflow {:#x}・要った組の数〔池の全体〕{}・要った組の一覧 {})",
                           stats.overflow, stats.pairsNeeded, stats.incidentNeeded);
    }

    // CPU の統計と GPU の統計を比べる(区間の最後の刻み)
    std::string CompareStats(const sim::PhysicsStepStats& cpu, const sim::GpuPhysicsStats& gpu) {
        if (gpu.overflow != 0)
            return OverflowMessage(gpu);

        if (cpu.maxPenetration != gpu.maxPenetration || cpu.contactCount != gpu.contactCount ||
            cpu.colorCount != gpu.colorCount || cpu.solveFailures != gpu.solveFailures) {
            return std::format("統計が食い違う: 食い込み {}/{}・接触 {}/{}・色 {}/{}・分解の失敗 {}/{}(cpu/gpu)",
                               cpu.maxPenetration, gpu.maxPenetration, cpu.contactCount, gpu.contactCount,
                               cpu.colorCount, gpu.colorCount, cpu.solveFailures, gpu.solveFailures);
        }

        return {};
    }

    // 散逸の帳簿(T-0519)が物ごとにビット単位で同じか
    std::string CompareEnergy(const std::vector<sim::PhysicsBody>& cpu, const std::vector<sim::PhysicsBody>& gpu) {
        for (size_t index = 0; index < cpu.size() && index < gpu.size(); ++index) {
            if (cpu[index].dissipatedEnergy != gpu[index].dissipatedEnergy ||
                cpu[index].mechanicalEnergy != gpu[index].mechanicalEnergy) {
                return std::format("物 {} の散逸の帳簿が食い違う: 失った {}/{}・力学的 {}/{}(cpu/gpu。2^-10 µJ)", index,
                                   cpu[index].dissipatedEnergy, gpu[index].dissipatedEnergy,
                                   cpu[index].mechanicalEnergy, gpu[index].mechanicalEnergy);
            }
        }

        return {};
    }

    // 熱の入口と帳簿(T-0542)が CPU と同じか。入口は重みが 0 でないものを (位置, 重み, mJ) の順に並べて比べる(並びは置き場所で違う)
    std::string CompareHeat(const sim::PhysicsWorld& world, std::vector<physics::PxHeatEntry> gpu,
                            const physics::PxHeatLedger& gpuLedger) {
        const physics::PxHeatLedger& cpuLedger = world.HeatLedger();
        if (cpuLedger.returnedMilliJoules != gpuLedger.returnedMilliJoules ||
            cpuLedger.remainder != gpuLedger.remainder || cpuLedger.weightSum != gpuLedger.weightSum ||
            cpuLedger.tickMilliJoules != gpuLedger.tickMilliJoules) {
            return std::format(
                "熱の帳簿が食い違う: 返した {}/{} mJ・残り {}/{}・重みの和 {}/{}・この刻み {}/{}(cpu/gpu)",
                cpuLedger.returnedMilliJoules, gpuLedger.returnedMilliJoules, cpuLedger.remainder, gpuLedger.remainder,
                cpuLedger.weightSum, gpuLedger.weightSum, cpuLedger.tickMilliJoules, gpuLedger.tickMilliJoules);
        }

        std::vector<physics::PxHeatEntry> cpu = world.HeatEntries();
        const auto key = [](const physics::PxHeatEntry& e) {
            return std::tuple(e.position.x, e.position.y, e.position.z, e.weight, e.milliJoules);
        };
        const auto less = [&](const physics::PxHeatEntry& a, const physics::PxHeatEntry& b) {
            return key(a) < key(b);
        };
        rng::sort(cpu, less);
        rng::sort(gpu, less);
        if (cpu.size() != gpu.size())
            return std::format("熱の入口の数が食い違う: {}/{}(cpu/gpu)", cpu.size(), gpu.size());

        for (size_t index = 0; index < cpu.size(); ++index) {
            if (key(cpu[index]) != key(gpu[index]))
                return std::format("熱の入口 {} が食い違う(重み {}/{}・mJ {}/{})", index, cpu[index].weight,
                                   gpu[index].weight, cpu[index].milliJoules, gpu[index].milliJoules);
        }

        return {};
    }

    // パスの種類ごとの GPU 時間(1 刻みあたり)
    void ReportProfile(const sim::GpuPhysics& physics, ID3D12CommandQueue* queue, uint64_t tickCount) {
        uint64_t frequency = 0;
        if (FAILED(queue->GetTimestampFrequency(&frequency)) || frequency == 0)
            return;

        const auto milliseconds = [&](const sim::GpuPhysicsPassTime& pass) {
            return (double)pass.timestampTicks * 1000.0 / (double)frequency;
        };

        double total = 0;
        for (const sim::GpuPhysicsPassTime& pass : physics.ProfileResult())
            total += milliseconds(pass);

        Log(Channel::Physics, Level::Info, "パスの GPU 時間(1 刻みあたり、合計 {:.3f} ms):", total / (double)tickCount);
        for (const sim::GpuPhysicsPassTime& pass : physics.ProfileResult()) {
            Log(Channel::Physics, Level::Info, "  {:<16} {:7.3f} ms  {:6.1f} 回  {:7.2f} µs/回  {:5.1f}%", pass.name,
                milliseconds(pass) / (double)tickCount, (double)pass.count / (double)tickCount,
                milliseconds(pass) * 1000.0 / (double)pass.count, milliseconds(pass) * 100.0 / total);
        }
    }

    struct GpuParts {
        gpu::ImmediateQueue queue;
        sim::GpuPhysics physics;
        gpu::DebugRing debugRing;
    };

    // パイプラインは 1 回だけ作る(debug のシェーダーはドライバのコンパイルに数十秒かかることがある)
    std::expected<GpuParts, std::string> CreateGpuParts(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE queueType,
                                                        const sim::PhysicsScene& scene,
                                                        const PhysicsTestOptions& testOptions) {
        auto queue = gpu::ImmediateQueue::Create(device, queueType);
        if (!queue)
            return std::unexpected(queue.error());

        sim::GpuPhysicsOptions physicsOptions{.broadphaseGraph = testOptions.broadphaseGraph,
                                              .solver = testOptions.solver,
                                              .broadphaseGrid = testOptions.broadphaseGrid,
                                              .skipEmptyColors = testOptions.skipEmptyColors};
        if (testOptions.colorRounds != 0)
            physicsOptions.colorRounds = testOptions.colorRounds;

        if (testOptions.pairsPerBody != 0)
            physicsOptions.pairsPerBody = testOptions.pairsPerBody;

        if (testOptions.incidentPerBody != 0)
            physicsOptions.incidentPerBody = testOptions.incidentPerBody;

        if (testOptions.dispatchedColors != 0)
            physicsOptions.dispatchedColors = testOptions.dispatchedColors;

        auto physics = sim::GpuPhysics::Create(device, scene, TestParameters(testOptions), physicsOptions);
        if (!physics)
            return std::unexpected(physics.error());

        auto debugRing = gpu::DebugRing::Create(device);
        if (!debugRing)
            return std::unexpected(debugRing.error());

        return GpuParts{.queue = std::move(*queue), .physics = std::move(*physics), .debugRing = std::move(*debugRing)};
    }

    // 丸めた凸の場面の区間の終わりの差を足す(D-709: 当たりの式の float の丸めが CPU と GPU で違うので、ビット一致でなく許容誤差)
    std::string Accumulate(Tolerance& tolerance, const sim::PhysicsWorld& world,
                           const std::vector<sim::PhysicsBody>& bodies, const sim::GpuPhysicsStats& stats) {
        if (stats.overflow != 0)
            return OverflowMessage(stats);

        const uint32_t cpuContacts = world.Stats().contactCount;
        tolerance.cpuContacts += cpuContacts;
        tolerance.cpuMaxPenetration = std::max(tolerance.cpuMaxPenetration, world.Stats().maxPenetration);
        tolerance.contactDifference += cpuContacts > stats.contactCount ? cpuContacts - stats.contactCount
                                                                        : stats.contactCount - cpuContacts;
        for (size_t index = 0; index < bodies.size() && index < world.Bodies().size(); ++index) {
            const physics::PxVec3& cpu = world.Bodies()[index].position;
            const physics::PxVec3& gpu = bodies[index].position;
            const int64_t difference = MaxComponent(physics::PxMakeVec3(cpu.x - gpu.x, cpu.y - gpu.y, cpu.z - gpu.z));
            tolerance.maxPositionDifference = std::max(tolerance.maxPositionDifference, difference);
        }

        return {};
    }

    // 区間を全部比べた後の合否(接触の数の差 1 % 未満・位置の差が上限まで)
    std::string JudgeTolerance(const Tolerance& tolerance, const PhysicsTestOptions& options) {
        const double contactRatio = tolerance.cpuContacts == 0
                                        ? 0.0
                                        : (double)tolerance.contactDifference / (double)tolerance.cpuContacts;
        Log(Channel::Physics, Level::Info,
            "丸めた凸の CPU との軌跡の差: 接触の数の差 {} / {}({:.3f} %)・位置の差の最大 {:.3f} mm・CPU "
            "の食い込みの最大 {:.3f} mm(全部の刻みでは {:.3f} mm・刻み {})",
            tolerance.contactDifference, tolerance.cpuContacts, contactRatio * 100.0,
            Millimeters(tolerance.maxPositionDifference), Millimeters(tolerance.cpuMaxPenetration),
            Millimeters(tolerance.cpuMaxPenetrationEveryTick), tolerance.cpuMaxPenetrationTick);
        if (options.toleranceReportOnly)
            return {};

        if (contactRatio >= 0.01)
            return std::format("接触の数の差が 1 % 以上({:.3f} %)", contactRatio * 100.0);

        if (Millimeters(tolerance.maxPositionDifference) > options.positionToleranceMillimeters)
            return std::format("位置の差が {:.3f} mm(上限 {:.3f} mm)", Millimeters(tolerance.maxPositionDifference),
                               options.positionToleranceMillimeters);

        return {};
    }

    // 食い込みが --penetration-trace を超えた刻みを出す(T-1592 の切り分け。0 なら出さない)
    void TracePenetration(const PhysicsTestOptions& options, std::string_view side, uint64_t tick,
                          int64_t penetration) {
        if (options.penetrationTraceMillimeters <= 0 || Millimeters(penetration) <= options.penetrationTraceMillimeters)
            return;

        Log(Channel::Physics, Level::Info, "食い込み {}: 刻み {} で {:.3f} mm", side, tick, Millimeters(penetration));
    }

    // 食い込みが --penetration-trace を超えた刻みの、一番深い組の点(特徴・刻みの初めの隙間・硬さ・力)を出す(T-1592 の切り分け)
    void TraceDeepestManifold(const PhysicsTestOptions& options, const sim::PhysicsWorld& world) {
        if (options.penetrationTraceMillimeters <= 0 ||
            Millimeters(world.Stats().maxPenetration) <= options.penetrationTraceMillimeters)
            return;

        const sim::PhysicsManifold* deepest = nullptr;
        int64_t deepestGap = 0;
        for (const auto& [key, manifold] : world.Manifolds()) {
            for (uint32_t k = 0; k < manifold.count; ++k) {
                if (manifold.points[k].rows[0].c0 < deepestGap) {
                    deepestGap = manifold.points[k].rows[0].c0;
                    deepest = &manifold;
                }
            }
        }

        if (deepest == nullptr)
            return;

        std::string points;
        for (uint32_t k = 0; k < deepest->count; ++k) {
            const physics::PxRow& row = deepest->points[k].rows[0];
            points += std::format(" [{:08x} 隙間 {:.3f} mm・硬さ {}・力 {:.1f} N・止まり {}]",
                                  deepest->points[k].feature, (double)row.c0 * 1000.0 / 4294967296.0, row.penalty,
                                  (double)row.lambda / 65536.0, deepest->points[k].stick);
        }

        const sim::PhysicsBody& a = world.Bodies()[deepest->bodyA];
        const sim::PhysicsBody& b = world.Bodies()[deepest->bodyB];
        Log(Channel::Physics, Level::Info, "  一番深い組 {}–{}(質量 {}/{} kg)・法線 y {:.3f}・点 {}:{}", deepest->bodyA,
            deepest->bodyB, a.massMilligrams / 1000000, b.massMilligrams / 1000000,
            (double)deepest->normal.y / (double)(1 << 30), deepest->count, points);
    }

    // CPU の食い込みを刻みごとに見る(区間の終わりだけでは衝突の瞬間を見落とす。T-1592)
    void TrackCpuPenetration(Tolerance& tolerance, const PhysicsTestOptions& options, const sim::PhysicsWorld& world) {
        const int64_t penetration = world.Stats().maxPenetration;
        TracePenetration(options, "CPU", world.Tick(), penetration);
        TraceDeepestManifold(options, world);
        if (penetration <= tolerance.cpuMaxPenetrationEveryTick)
            return;

        tolerance.cpuMaxPenetrationEveryTick = penetration;
        tolerance.cpuMaxPenetrationTick = world.Tick();
    }

    // GPU で初めから tickCount 刻み走らせる。world を渡したら、区間ごとに CPU も進めて比べる
    std::expected<GpuRun, std::string> RunGpu(GpuParts& parts, const PhysicsTestOptions& options, uint64_t tickCount,
                                              sim::PhysicsWorld* world) {
        gpu::ImmediateQueue& queue = parts.queue;
        sim::GpuPhysics& physics = parts.physics;
        gpu::DebugRing& debugRing = parts.debugRing;
        GpuRun run;
        std::vector<sim::PhysicsBody> previousBodies;
        bool initialize = true;
        while (initialize || physics.Tick() < tickCount) {
            ID3D12GraphicsCommandList10* list = queue.Begin();
            if (list == nullptr)
                return std::unexpected("コマンドリストを始められない");

            debugRing.RecordBegin(list);
            if (initialize)
                physics.RecordInitialize(list, debugRing.GpuAddress());

            initialize = false;

            const uint64_t end = std::min(tickCount, physics.Tick() + options.segmentTicks);
            while (physics.Tick() < end) {
                ApplyGravityChange(physics, options, physics.Tick());
                physics.RecordStep(list, debugRing.GpuAddress());
            }

            physics.RecordReadback(list);
            debugRing.RecordReadbackAndReset(list);

            const auto started = chr::steady_clock::now();
            if (!queue.ExecuteAndWait())
                return std::unexpected("GPU での実行に失敗(デバイスが失われた)");

            run.gpuMilliseconds += chr::duration<double, std::milli>(chr::steady_clock::now() - started).count();
            physics.AccumulateProfile();
            const gpu::DebugRingContents debugOutput = debugRing.Drain();
            if (debugOutput.assertCount > 0) {
                return std::unexpected(
                    std::format("GPU の FX_ASSERT が {} 件(刻み {} まで)", debugOutput.assertCount, end));
            }

            const std::vector<sim::PhysicsBody> bodies = physics.ReadBodies();
            const sim::GpuPhysicsStats stats = physics.ReadStats();
            run.hashes.push_back(sim::GpuPhysics::StateHash(end, bodies));
            UpdateSettling(run.settling, stats, bodies, previousBodies, end);
            TracePenetration(options, "GPU", end, stats.maxPenetration);
            previousBodies = bodies;
            run.finalBodies = bodies;
            if (world == nullptr)
                continue;

            while (world->Tick() < end) {
                ApplyGravityChange(*world, options, world->Tick());
                world->Step();
                TrackCpuPenetration(run.tolerance, options, *world);
            }

            if (options.tolerant) {
                const std::string toleranceError = Accumulate(run.tolerance, *world, bodies, stats);
                if (!toleranceError.empty())
                    return std::unexpected(std::format("刻み {}: {}", end, toleranceError));

                continue;
            }

            if (world->StateHash() != run.hashes.back()) {
                ReportFirstDifference(world->Bodies(), bodies);
                return std::unexpected(std::format("刻み {} の状態が CPU と食い違う(cpu {:016x} / gpu {:016x})", end,
                                                   world->StateHash(), run.hashes.back()));
            }

            const std::string statsError = CompareStats(world->Stats(), stats);
            if (!statsError.empty())
                return std::unexpected(std::format("刻み {}: {}", end, statsError));

            const std::string energyError = CompareEnergy(world->Bodies(), bodies);
            if (!energyError.empty())
                return std::unexpected(std::format("刻み {}: {}", end, energyError));

            const std::string heatError = CompareHeat(*world, physics.ReadHeatEntries(), physics.ReadHeatLedger());
            if (!heatError.empty())
                return std::unexpected(std::format("刻み {}: {}", end, heatError));
        }

        return run;
    }

    sim::GpuPhysicsSolver ParseSolver(std::string_view name) {
        if (name == "graph")
            return sim::GpuPhysicsSolver::Graph;

        return name == "compute" ? sim::GpuPhysicsSolver::Compute : sim::GpuPhysicsSolver::ComputeList;
    }

    // 「刻み:µm/s²」をカンマで並べたもの
    bool ParseGravityChanges(std::string_view text, std::vector<std::pair<uint64_t, uint32_t>>& changes) {
        for (const auto part : std::views::split(text, ',')) {
            const std::string item(part.begin(), part.end());
            const size_t colon = item.find(':');
            if (colon == std::string::npos)
                return false;

            changes.emplace_back(std::stoull(item.substr(0, colon)), (uint32_t)std::stoul(item.substr(colon + 1)));
        }

        return !changes.empty();
    }

    std::optional<PhysicsTestOptions> TakePhysicsOptions(std::vector<char*>& arguments) {
        PhysicsTestOptions options;
        for (size_t index = 1; index < arguments.size();) {
            const std::string_view name = arguments[index];
            if (name == "--profile" || name == "--keep-empty-colors" || name == "--tolerance-report-only" ||
                name == "--crossdevice") {
                options.profile = options.profile || name == "--profile";
                options.crossDevice = options.crossDevice || name == "--crossdevice";
                options.skipEmptyColors = options.skipEmptyColors && name != "--keep-empty-colors";
                options.toleranceReportOnly = options.toleranceReportOnly || name == "--tolerance-report-only";
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index);
                continue;
            }

            if (index + 1 >= arguments.size())
                break;

            const std::string_view value = arguments[index + 1];
            if (name == "--scene")
                options.sceneName = value;
            else if (name == "--ticks")
                options.tickLimit = std::stoull(std::string(value));
            else if (name == "--broadphase")
                options.broadphaseGraph = value == "graph";
            else if (name == "--solver")
                options.solver = ParseSolver(value);
            else if (name == "--broadphase-pairs")
                options.broadphaseGrid = value != "all";
            else if (name == "--iterations")
                options.iterations = (uint32_t)std::stoul(std::string(value));
            else if (name == "--rolling")
                options.rollingResistanceQ16 = (uint32_t)std::stoul(std::string(value));
            else if (name == "--color-rounds")
                options.colorRounds = (uint32_t)std::stoul(std::string(value));
            else if (name == "--pairs-per-body")
                options.pairsPerBody = (uint32_t)std::stoul(std::string(value));
            else if (name == "--incident-per-body")
                options.incidentPerBody = (uint32_t)std::stoul(std::string(value));
            else if (name == "--joints-per-body")
                options.jointsPerBody = std::stoi(std::string(value));
            else if (name == "--dispatch-colors")
                options.dispatchedColors = (uint32_t)std::stoul(std::string(value));
            else if (name == "--segment")
                options.segmentTicks = std::max<uint64_t>(1, std::stoull(std::string(value)));
            else if (name == "--count")
                options.convexCount = std::max(1u, (uint32_t)std::stoul(std::string(value)));
            else if (name == "--impact")
                options.impactIndex = std::clamp(std::stoi(std::string(value)), 0, lab::IMPACT_SCENE_COUNT - 1);
            else if (name == "--pile-rounding-divisor")
                options.pileRoundingDivisor = (uint32_t)std::stoul(std::string(value));
            else if (name == "--penetration-trace")
                options.penetrationTraceMillimeters = std::stod(std::string(value));
            else if (name == "--position-tolerance")
                options.positionToleranceMillimeters = std::stod(std::string(value));
            else if (name == "--gravity")
                options.world.gravityMicrometersPerSecond2 = (uint32_t)std::stoul(std::string(value));
            else if (name == "--gravity-change") {
                if (!ParseGravityChanges(value, options.gravityChanges))
                    return std::nullopt;
            } else {
                ++index;
                continue;
            }

            arguments.erase(arguments.begin() + (std::ptrdiff_t)index, arguments.begin() + (std::ptrdiff_t)index + 2);
        }

        const std::array<std::string_view, 15> scenes = {
            "impact_rounded", "impact_box",  "convex_contacts", "stack",       "mass_ratio",
            "pile",           "wall",        "pendulum",        "chain",       "bridge",
            "bridge_break",   "convex_drop", "convex_pile",     "convex_heap", "bridge_break_material"};
        if (std::ranges::find(scenes, options.sceneName) == scenes.end())
            return std::nullopt;

        if (options.world.gravityMicrometersPerSecond2 > fx::GRAVITY_MAX_MICROMETERS_PER_SECOND2)
            return std::nullopt;

        for (const auto& change : options.gravityChanges) {
            if (change.second > fx::GRAVITY_MAX_MICROMETERS_PER_SECOND2)
                return std::nullopt;
        }

        return options;
    }

    // 2 回目: GPU だけ。区間ごとのハッシュが 1 回目と同じこと(--profile ならパスの時間も取る)
    std::expected<GpuRun, std::string> RunSecond(GpuParts& parts, ID3D12Device5* device,
                                                 const PhysicsTestOptions& options, uint64_t tickCount,
                                                 const GpuRun& first) {
        if (options.profile && !parts.physics.EnableProfiling(device))
            return std::unexpected("タイムスタンプのヒープを作れない");

        auto second = RunGpu(parts, options, tickCount, nullptr);
        if (!second)
            return std::unexpected(std::format("2 回目の GPU の実行: {}", second.error()));

        if (second->hashes != first.hashes)
            return std::unexpected("2 回目の GPU の実行が 1 回目と食い違う");

        return second;
    }

    // 物理の組の見出し(physics_bindings.hlsli の ManifoldHeader の HLSL の並び = 72 バイト。asm の Resource bind info で確かめた)
    constexpr size_t GPU_MANIFOLD_HEADER_STRIDE = 72;

    // GPU の今の小刻みの枠の見出しから、組がある物の対(bodyA・bodyB・count)。slots = 池の大きさ・used = 今の小刻みの組の数
    // (池の後ろの枠は前の小刻みの残り。T-1637)
    std::set<std::pair<uint32_t, uint32_t>> GpuManifoldPairs(std::span<const std::byte> bytes, size_t slots,
                                                             size_t used, size_t half) {
        std::set<std::pair<uint32_t, uint32_t>> pairs;
        for (size_t slot = 0; slot < used; ++slot) {
            std::array<uint32_t, 3> header{};
            std::memcpy(header.data(), bytes.data() + (half * slots + slot) * GPU_MANIFOLD_HEADER_STRIDE,
                        sizeof(header));
            if (header[2] > 0)
                pairs.insert({header[0], header[1]});
        }

        return pairs;
    }

    // 当たりの有無の比べ(T-1591): 1 刻み進めた後の、組がある物の対の集まりを CPU と GPU で比べる(違う対 / 和集合 < 1 %)
    std::string RunContactPresence(const gpu::Device& device, const test::GpuTestOptions& options,
                                   const sim::PhysicsScene& scene, const PhysicsTestOptions& physicsOptions) {
        sim::PhysicsWorld world(scene, TestParameters(physicsOptions));
        world.Step();
        std::set<std::pair<uint32_t, uint32_t>> cpuPairs;
        for (const auto& [key, manifold] : world.Manifolds()) {
            if (manifold.count > 0)
                cpuPairs.insert(key);
        }

        auto parts = CreateGpuParts(device.Get(), options.queueType, scene, physicsOptions);
        if (!parts)
            return parts.error();

        ID3D12Resource* manifolds = parts->physics.StateBuffers()[1].Get();
        ID3D12Resource* pairStarts = parts->physics.StateBuffers()[2].Get();  // 持ち主の組の始まり [2][n + 1](T-1637)
        const ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(device.Get(), manifolds->GetDesc().Width,
                                                                  gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> startsReadback = gpu::CreateBuffer(device.Get(), pairStarts->GetDesc().Width,
                                                                        gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = parts->queue.Begin();
        if (!readback || !startsReadback || list == nullptr)
            return "読み戻しを用意できない";

        parts->debugRing.RecordBegin(list);
        parts->physics.RecordInitialize(list, parts->debugRing.GpuAddress());
        parts->physics.RecordStep(list, parts->debugRing.GpuAddress());
        gpu::RecordCopyToReadback(list, manifolds, readback.Get());
        gpu::RecordCopyToReadback(list, pairStarts, startsReadback.Get());
        parts->physics.RecordReadback(list);
        parts->debugRing.RecordReadbackAndReset(list);
        if (!parts->queue.ExecuteAndWait() || parts->debugRing.Drain().assertCount > 0)
            return "GPU の実行か FX_ASSERT";

        std::vector<std::byte> bytes((size_t)manifolds->GetDesc().Width);
        std::vector<uint32_t> starts((size_t)pairStarts->GetDesc().Width / sizeof(uint32_t));
        if (!gpu::ReadBuffer(readback.Get(), bytes) ||
            !gpu::ReadBuffer(startsReadback.Get(), std::as_writable_bytes(std::span(starts))) ||
            parts->physics.ReadStats().overflow != 0)
            return "読み戻せない・overflow";

        const size_t slots = parts->physics.PairCapacity();
        const size_t half = parts->physics.Cursor().currentHalf;
        const size_t used = std::min<size_t>(
            starts[half * (parts->physics.BodyCount() + 1) + parts->physics.BodyCount()], slots);
        const std::set<std::pair<uint32_t, uint32_t>> gpuPairs = GpuManifoldPairs(bytes, slots, used, half);
        std::vector<std::pair<uint32_t, uint32_t>> differing;
        std::ranges::set_symmetric_difference(cpuPairs, gpuPairs, std::back_inserter(differing));
        std::set<std::pair<uint32_t, uint32_t>> both = cpuPairs;
        both.insert(gpuPairs.begin(), gpuPairs.end());
        const double ratio = both.empty() ? 1.0 : (double)differing.size() / (double)both.size();
        Log(Channel::Physics, Level::Info, "当たりの有無(1 刻み後の組のある対): CPU {}・GPU {}・違う対 {}({:.3f} %)",
            cpuPairs.size(), gpuPairs.size(), differing.size(), ratio * 100.0);
        if (both.size() < 100)
            return std::format("組のある対が少なすぎる({})", both.size());

        if (ratio >= 0.01)
            return std::format("当たりの有無の差が 1 % 以上({:.3f} %)", ratio * 100.0);

        return {};
    }

    // ===== T-1620: 端末をまたいで法則が同じか(D-755・ADR-0638)=====
    // 同じ場面を本物の GPU と WARP で GPU だけ回し(CPU と比べない)、最後の区間の終わりの結論の量を比べる。山は軌跡が分かれていく
    // (当たりの式の float の丸めの差が育つ = D-755 で許す)ので、物ごとの位置ではなく山の形(重心の高さ・頂上・広がり)を物 1 つの
    // 大きさの許容で比べる。落とした 1 つ(convex_drop)は止まった位置を物ごとに比べる
    constexpr int64_t CROSS_BODY_TOLERANCE = METER * 5 / 1000;   // 止まった位置(物ごと)5 mm
    constexpr int64_t CROSS_CENTER_TOLERANCE = METER * 5 / 100;  // 山の重心の高さ 5 cm
    constexpr int64_t CROSS_SHAPE_TOLERANCE = METER * 35 / 100;  // 山の頂上・広がり 0.35 m(格子の間隔の半分 = 物 1 つ)

    struct HeapShape {
        int64_t centerHeight = 0;  // 動く物の重心の高さの平均(2^-20 m)
        int64_t top = 0;           // 一番高い物の中心
        int64_t spread = 0;        // 原点からの水平の一番遠い物(各軸の最大)
        uint32_t belowFloor = 0;   // 床(y = 0)より下の物の数
        int64_t maxSpeed = 0;      // 一番速い物(各軸の最大。2^-20 m/s)
    };

    HeapShape ShapeOf(const std::vector<sim::PhysicsBody>& bodies) {
        HeapShape shape{.top = INT64_MIN};
        int64_t sum = 0;
        int64_t count = 0;
        for (const sim::PhysicsBody& body : bodies) {
            if (body.massMilligrams == 0)
                continue;

            sum += body.position.y;
            ++count;
            shape.top = std::max(shape.top, body.position.y);
            shape.spread = std::max({shape.spread, AbsoluteValue(body.position.x), AbsoluteValue(body.position.z)});
            shape.belowFloor += body.position.y < 0 ? 1 : 0;
            shape.maxSpeed = std::max(shape.maxSpeed, MaxComponent(body.velocity));
        }

        shape.centerHeight = count == 0 ? 0 : sum / count;
        return shape;
    }

    std::expected<GpuRun, std::string> RunOnAdapter(gpu::AdapterKind adapter, D3D12_COMMAND_LIST_TYPE queueType,
                                                    const sim::PhysicsScene& scene, const PhysicsTestOptions& options,
                                                    uint64_t tickCount) {
        gpu::DeviceOptions deviceOptions = gpu::DefaultDeviceOptions();
        deviceOptions.gpuBasedValidation = false;
        const auto device = gpu::Device::Create(adapter, deviceOptions);
        if (!device)
            return std::unexpected("デバイスを作れない");

        auto parts = CreateGpuParts(device->Get(), queueType, scene, options);
        if (!parts)
            return std::unexpected(parts.error());

        auto run = RunGpu(*parts, options, tickCount, nullptr);
        if (run && !test::PassesValidation(*device, "gpu_physics_test"))
            return std::unexpected("debug layer のエラー");

        return run;
    }

    // 結論の量を比べて、外れた量の説明(合えば空)
    std::string CompareHeaps(const sim::PhysicsScene& scene, const GpuRun& hardware, const GpuRun& warp) {
        const HeapShape a = ShapeOf(hardware.finalBodies);
        const HeapShape b = ShapeOf(warp.finalBodies);
        int64_t bodyDifference = 0;
        const size_t count = std::min(hardware.finalBodies.size(), warp.finalBodies.size());
        for (size_t index = 0; index < count; ++index) {
            const physics::PxVec3& p = hardware.finalBodies[index].position;
            const physics::PxVec3& q = warp.finalBodies[index].position;
            bodyDifference = std::max(bodyDifference,
                                      MaxComponent(physics::PxMakeVec3(p.x - q.x, p.y - q.y, p.z - q.z)));
        }

        Log(Channel::Physics, Level::Info,
            "記録 T-1620 {}: 重心の高さ {:.3f} / {:.3f} m・頂上 {:.3f} / {:.3f} m・広がり {:.3f} / {:.3f} m・"
            "床の下 {} / {}・一番速い物 {:.4f} / {:.4f} m/s・物ごとの位置の差の最大 {:.3f} mm(ハードウェア / WARP)",
            scene.name, Millimeters(a.centerHeight) / 1000, Millimeters(b.centerHeight) / 1000,
            Millimeters(a.top) / 1000, Millimeters(b.top) / 1000, Millimeters(a.spread) / 1000,
            Millimeters(b.spread) / 1000, a.belowFloor, b.belowFloor, Millimeters(a.maxSpeed) / 1000,
            Millimeters(b.maxSpeed) / 1000, Millimeters(bodyDifference));
        if (a.belowFloor != 0 || b.belowFloor != 0)
            return "床の下へ抜けた物がある";
        if (AbsoluteValue(a.centerHeight - b.centerHeight) > CROSS_CENTER_TOLERANCE)
            return "重心の高さの差が 5 cm を超えた";
        if (AbsoluteValue(a.top - b.top) > CROSS_SHAPE_TOLERANCE ||
            AbsoluteValue(a.spread - b.spread) > CROSS_SHAPE_TOLERANCE)
            return "頂上か広がりの差が 0.35 m を超えた";
        if (scene.name == "convex_drop" && bodyDifference > CROSS_BODY_TOLERANCE)
            return "落とした物の止まった位置の差が 5 mm を超えた";

        return {};
    }

    int RunCrossDevice(const sim::PhysicsScene& scene, const PhysicsTestOptions& options,
                       D3D12_COMMAND_LIST_TYPE queueType, uint64_t tickCount) {
        auto hardware = RunOnAdapter(gpu::AdapterKind::Hardware, queueType, scene, options, tickCount);
        auto warp = RunOnAdapter(gpu::AdapterKind::Warp, queueType, scene, options, tickCount);
        if (!hardware || !warp) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test --crossdevice: FAILED({})",
                hardware ? warp.error() : hardware.error());
            return 1;
        }

        if ((hardware->settling.overflow | warp->settling.overflow) != 0) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test --crossdevice: FAILED(固定の数があふれた)");
            return 1;
        }

        const std::string error = CompareHeaps(scene, *hardware, *warp);
        Log(Channel::Physics, Level::Info, "  最後のハッシュ {:016x} / {:016x}({}。記録。合否に入れない)",
            hardware->hashes.back(), warp->hashes.back(),
            hardware->hashes == warp->hashes ? "全区間で同じ" : "違う区間がある");
        if (!error.empty()) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test --crossdevice: FAILED({}: {})", scene.name, error);
            return 1;
        }

        Log(Channel::Physics, Level::Info, "gpu_physics_test --crossdevice: OK({} を {} 刻み。結論の量が許容の中)",
            scene.name, tickCount);
        return 0;
    }

    int Run(std::vector<char*> arguments) {
        auto physicsOptions = TakePhysicsOptions(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!physicsOptions || !options) {
            Log(Channel::Physics, Level::Error,
                "使い方: gpu_physics_test [--warp] [--queue direct|compute] "
                "[--scene stack|mass_ratio|pile|wall|pendulum|chain|bridge|convex_drop|convex_pile|convex_heap] "
                "[--count n] [--position-tolerance mm] "
                "[--ticks n] [--segment n] [--gravity µm/s²] [--gravity-change 刻み:µm/s²,...] [--broadphase "
                "compute|graph] "
                "[--solver compute|graph|list] [--broadphase-pairs grid|all] "
                "[--keep-empty-colors] [--profile] [--iterations n] [--color-rounds n] [--pairs-per-body n] "
                "[--incident-per-body n] [--joints-per-body n]");
            return 2;
        }

        sim::PhysicsScene scene = MakeScene(physicsOptions->sceneName, *physicsOptions);
        if (scene.bodies.empty()) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED(場面を作れない: {})",
                physicsOptions->sceneName);
            return 1;
        }

        physicsOptions->tolerant = !scene.convexShapes.empty();
        for (sim::PhysicsSceneBody& body : scene.bodies)
            body.rollingResistanceQ16 = physicsOptions->rollingResistanceQ16;

        const uint64_t tickCount = std::min(physicsOptions->tickLimit, scene.tickCount);
        Log(Channel::Physics, Level::Info,
            "gpu_physics_test: {} を {} 刻み(区間 {}・重力 {} µm/s²)、adapter {}, queue {}, 広域の選別 {}・{}",
            scene.name, tickCount, physicsOptions->segmentTicks, physicsOptions->world.gravityMicrometersPerSecond2,
            gpu::AdapterKindName(options->adapter), test::QueueTypeName(options->queueType),
            physicsOptions->broadphaseGraph ? "Work Graph" : "Compute",
            physicsOptions->broadphaseGrid ? "格子" : "総当たり");

        if (physicsOptions->crossDevice)
            return RunCrossDevice(scene, *physicsOptions, options->queueType, tickCount);

        // GPU-based validation は切る: 物理のシェーダー(-Od の debug)の計装で、パイプラインを作るのが数分を超えて終わらなかった
        // (gpu_reaction_test の WARP と同じ症状)。debug layer は残す
        gpu::DeviceOptions deviceOptions = test::TestDeviceOptions(*options);
        deviceOptions.gpuBasedValidation = false;
        const auto device = gpu::Device::Create(options->adapter, deviceOptions);
        if (!device) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED(デバイスを作れない)");
            return 1;
        }

        if (physicsOptions->sceneName == "convex_contacts") {
            const std::string presenceError = RunContactPresence(*device, *options, scene, *physicsOptions);
            if (!presenceError.empty()) {
                Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED({})", presenceError);
                return 1;
            }

            if (!test::PassesValidation(*device, "gpu_physics_test"))
                return 1;

            Log(Channel::Physics, Level::Info,
                "gpu_physics_test: OK(convex_contacts の当たりの有無が CPU と 1 % 未満の差)");
            return 0;
        }

        // --- 1 回目: CPU と比べる ---
        sim::PhysicsWorld world(scene, TestParameters(*physicsOptions));
        const auto cpuStarted = chr::steady_clock::now();
        auto parts = CreateGpuParts(device->Get(), options->queueType, scene, *physicsOptions);
        if (!parts) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED({})", parts.error());
            return 1;
        }

        const auto first = RunGpu(*parts, *physicsOptions, tickCount, physicsOptions->profile ? nullptr : &world);
        if (!first) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED({})", first.error());
            return 1;
        }

        const double totalSeconds = chr::duration<double>(chr::steady_clock::now() - cpuStarted).count();
        const bool tolerant = physicsOptions->tolerant;
        if (tolerant && !physicsOptions->profile) {
            const std::string toleranceError = JudgeTolerance(first->tolerance, *physicsOptions);
            if (!toleranceError.empty()) {
                Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED({})", toleranceError);
                return 1;
            }
        }

        if (!tolerant && !physicsOptions->profile) {
            Log(Channel::Physics, Level::Info, "CPU の食い込みの最大(全部の刻み): {:.3f} mm・刻み {}",
                Millimeters(first->tolerance.cpuMaxPenetrationEveryTick), first->tolerance.cpuMaxPenetrationTick);
        }

        const auto second = RunSecond(*parts, device->Get(), *physicsOptions, tickCount, *first);
        if (!second) {
            Log(Channel::Physics, Level::Error, "gpu_physics_test: FAILED({})", second.error());
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_physics_test"))
            return 1;

        if (physicsOptions->profile)
            ReportProfile(parts->physics, parts->queue.Native(), tickCount);

        ReportSettling(second->settling);

        Log(Channel::Physics, Level::Info,
            "gpu_physics_test: OK({} を {} 刻みで {}・2 回の実行で一致。最後のハッシュ {:016x}。"
            "GPU 1 刻み {:.2f} ms(2 回目、読み戻しを含む)/ 1 回目の合計 {:.1f} s)",
            scene.name, tickCount,
            physicsOptions->profile ? "GPU だけ(CPU と比べない)"
                                    : (tolerant ? "GPU と CPU が許容誤差の中" : "GPU と CPU がビット一致"),
            first->hashes.back(), second->gpuMilliseconds / (double)tickCount, totalSeconds);

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
