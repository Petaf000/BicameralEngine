// physics_step.hlsli — 整数の AVBD(08 §2。T-0090)の 1 刻みの部品のうち、物ごと・組ごと・接触点ごとの手順と、物と接触の構造体。
// CPU の世界(engine/src/sim/physics_world.cpp)と GPU の Compute(shaders/sim/physics_step.hlsl)が同じ関数を同じ順で呼ぶので、
// ビット単位で同じ結果になる(tests/gpu_physics_test.cpp が確かめる)。呼ぶ順番と組の置き場所(CPU は std::map、GPU は持ち主の物の枠)は呼ぶ側が決める。
// 順番に依存しないことの根拠: 物ごとの 6×6 への足し込み(PxAddRow)は整数の和、β の「触れている一番重い質量」は最大値、彩色は 1 回ごとに前の回の色だけを読む。
//
// 構造体は C++ と HLSL の構造化バッファで同じ並びにする: 64bit の値は 8 の倍数の位置に置き、大きさも 8 の倍数にする
// (4 バイト詰めでも 8 バイト揃えでも同じ並びになる)。bool は使わない(HLSL は 4 バイト)。大きさは physics_world.h の static_assert。
#ifndef BICAMERAL_PHYSICS_STEP_HLSLI
#define BICAMERAL_PHYSICS_STEP_HLSLI

#include "physics_collision.hlsli"
#include "physics_solver.hlsli"

PX_NAMESPACE_BEGIN

FX_CONST uint32_t PX_MANIFOLD_POINTS = 8;  // 接触の生成で 4 点まで + 途中の探し直しで 4 点まで
// 接触点 1 つの行: 法線・接線 2 本・転がり 2 本(接線の軸の回り。T-1555・D-740。転がりの抵抗が 0 の組は転がりの行を足さない)
FX_CONST uint32_t PX_POINT_ROWS = 5;
FX_CONST uint32_t PX_FIRST_ROLLING_ROW = 3;
FX_CONST int64_t PX_ALPHA_ONE_Q16 = 65536;
FX_CONST int64_t PX_NORMAL_SIMILARITY = 1020054733;  // 0.95(Q1.30)
FX_CONST int32_t PX_NO_COLOR = -1;
FX_CONST int32_t PX_GPU_MAX_COLORS = 16;  // GPU は色ごとに 1 回ずつ解くパスを固定の数だけ投げる(T-0090)
// GPU の持ち主の枠の数の上限(Work Graph の広域の選別が出すレコードの数はコンパイル時に決める。T-0092)。
// 32: 割れた直後の欠片で 16 があふれた(T-1602)。使う数は GpuPhysicsOptions::slotsPerBody(既定 16)。
// Work Graph の広域の選別は 1 グループ 256 件の出力の上限から 16 まで(physics_graph.hlsl。17 以上は Compute の広域の選別)
FX_CONST uint32_t PX_GPU_MAX_SLOTS_PER_BODY = 32;

// --- 物 ---------------------------------------------------------------------------------------
struct PxBody {
    // --- 形と質量(0 = 動かない)---
    PxVec3 halfExtent;  // 2^-20 m
    uint64_t massMilligrams;
    int64_t massOverH2;      // M/h²(2^-8 N/m)
    PxVec3 inertiaOverH2;    // 局所の主慣性モーメント / h²(2^-8 N·m/rad)
    int64_t boundingRadius;  // 外接球の半径(2^-20 m)

    // --- 現れる・消える刻み ---
    uint64_t spawnTick;
    uint64_t removeTick;

    // --- 状態 ---
    PxVec3 position;         // 2^-20 m
    PxQuat rotation;         // Q1.30
    PxVec3 velocity;         // 2^-20 m/s
    PxVec3 angularVelocity;  // 2^-20 rad/s
    PxVec3 previousVelocity;

    // --- 刻みの中(2^-32 m・2^-32 rad)---
    PxVec3 startPosition;
    PxQuat startRotation;
    PxMat3 inertiaWorld;  // 回転の I/h²(世界の向き)
    PxVec3 inertialLinear;
    PxVec3 inertialAngular;
    PxVec3 deltaLinear;
    PxVec3 deltaAngular;

    // --- 散逸の帳簿(T-0519。単位 PX_ENERGY_FRACTION_BITS)---
    int64_t mechanicalEnergy;  // 直近に数えた力学的エネルギー(運動 + 回転 + 重力の位置。小刻みの初めと終わりに数える)
    int64_t dissipatedEnergy;  // 小刻みの中で失った力学的エネルギーの累計(負 = 解き方が生んだ分。世界へ返す熱の元)

    // --- 32bit ---
    int32_t color;    // PX_NO_COLOR = 塗っていない
    uint32_t active;  // 1 = 世界にいる(spawnTick ≤ 刻み < removeTick)

    // --- 材料の値(T-1555・D-740。塊の材料の表〔ADR-0605〕が入るまでの置き場)---
    uint32_t
        rollingResistanceQ16;  // 転がりの抵抗の係数(Q16.16。抵抗の力 = これ × 法線の力。0 = 抵抗しない = 前の版と同じ)
    uint32_t
        convexHull;  // 当たりの形: 0 = 箱(halfExtent)/ 1 以上 = 凸包の池の番号 + 1(丸めた凸。T-1586・D-748。今は CPU の手本だけ)
};

// --- 接触 -------------------------------------------------------------------------------------
struct PxContactPoint {
    uint32_t feature;
    uint32_t stick;  // 1 = 静止摩擦(次の刻みも同じ接触点を使う)
    PxVec3 normal;   // A → B(Q1.30。点ごと。途中で探し直した点は、その姿勢の法線)
    PxVec3 localA;   // A の局所座標での接触点(2^-20 m)
    PxVec3 localB;
    PxRow rows[PX_POINT_ROWS];  // 法線・接線 2 本・転がり 2 本
};

struct PxManifold {
    uint32_t bodyA;  // bodyA < bodyB
    uint32_t bodyB;
    uint32_t count;       // 0 = 組が無い(GPU の空いた枠)
    uint32_t rollingQ16;  // 転がりの抵抗の係数(Q16.16。両方の物の大きい方。PxPairRolling)
    PxVec3 normal;        // A → B(Q1.30)
    int64_t frictionQ16;
    int64_t beta;        // 硬さの増え方(N/m²。組の両方に触れている物の中で一番重い質量 × β)
    int64_t minPenalty;  // 組の硬さの下限(2^-8 N/m)
    int64_t maxPenalty;  // 組の硬さの上限(2^-8 N/m)
    PxContactPoint points[PX_MANIFOLD_POINTS];
};

// --- 小さな部品 -------------------------------------------------------------------------------
FX_FN bool PxIsDynamic(PxBody body) {
    return body.massMilligrams > 0;
}

FX_FN uint32_t PxIsActiveAt(PxBody body, uint64_t tick) {
    return tick >= body.spawnTick && tick < body.removeTick ? 1u : 0u;
}

FX_FN uint64_t PxMaxU64(uint64_t a, uint64_t b) {
    return a > b ? a : b;
}

FX_FN uint64_t PxMinU64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

FX_FN PxBox PxShapeOf(PxBody body) {
    PxBox box = PX_ZERO(PxBox);
    box.center = body.position;
    box.rotation = PxRotationMatrix(body.rotation);
    box.halfExtent = body.halfExtent;

    return box;
}

// 刻みの初め + 今の推定の Δ の姿勢(反復の途中の探し直しに使う)
FX_FN PxBox PxEstimatedShape(PxBody body) {
    if (!PxIsDynamic(body))
        return PxShapeOf(body);

    const int64_t divisor = (int64_t)1 << PX_DELTA_EXTRA_BITS;
    const PxVec3 step = PxMakeVec3(body.deltaLinear.x / divisor, body.deltaLinear.y / divisor,
                                   body.deltaLinear.z / divisor);
    PxBox box = PX_ZERO(PxBox);
    box.center = PxAdd(body.startPosition, step);
    box.rotation = PxRotationMatrix(PxIntegrateRotation(body.startRotation, body.deltaAngular));
    box.halfExtent = body.halfExtent;

    return box;
}

// 1 刻みの今の動き(2^-32 m): |Δ| + |Δθ| × 外接球の半径
FX_FN int64_t PxStepMotion(PxBody body) {
    if (!PxIsDynamic(body))
        return 0;

    const int64_t turn = FxMulShiftS64((int64_t)PxLength(body.deltaAngular), body.boundingRadius, 20);
    return (int64_t)PxLength(body.deltaLinear) + turn;
}

// 法線に直交する 1 本目(法線の一番小さい成分の軸との外積から。試作と同じ選び方)。2 本目は 法線 × 1 本目
FX_FN PxVec3 PxFirstTangent(PxVec3 normal) {
    const int64_t ax = PxAbs(normal.x);
    const int64_t ay = PxAbs(normal.y);
    const int64_t az = PxAbs(normal.z);
    PxVec3 helper = PxMakeVec3(0, 0, PX_UNIT_ONE);
    if (ax <= ay && ax <= az)
        helper = PxMakeVec3(PX_UNIT_ONE, 0, 0);
    else if (ay <= az)
        helper = PxMakeVec3(0, PX_UNIT_ONE, 0);

    return PxNormalize(PxCross(normal, helper, PX_UNIT_SHIFT));
}

// 回転の I/h² を世界の向きに: (R diag(I) Rᵀ)_ij = Σ_k R_ik I_k R_jk
FX_FN int64_t PxWorldInertiaEntry(PxMat3 rotation, PxVec3 inertia, uint32_t i, uint32_t j) {
    int64_t value = 0;
    for (uint32_t k = 0; k < 3; ++k) {
        const int64_t scaled = FxMulShiftS64(PxGet(PxMatRow(rotation, i), k), PxGet(inertia, k), PX_UNIT_SHIFT);
        value += FxMulShiftS64(scaled, PxGet(PxMatRow(rotation, j), k), PX_UNIT_SHIFT);
    }

    return value;
}

FX_FN PxVec3 PxWorldInertiaRow(PxMat3 rotation, PxVec3 inertia, uint32_t i) {
    return PxMakeVec3(PxWorldInertiaEntry(rotation, inertia, i, 0), PxWorldInertiaEntry(rotation, inertia, i, 1),
                      PxWorldInertiaEntry(rotation, inertia, i, 2));
}

// --- 力学的エネルギー(散逸の帳簿。T-0519・19 §2.2 G2)------------------------------------------------
// 物理で失った運動エネルギーを、整数で決定的に数えて帳簿に載せる(D-465 の保存則。世界の熱へ返すのは T-0542)。
// 数え方: 小刻みの初め(PxInitializeBody)と終わり(PxFinishBody)に同じ式で力学的エネルギーを数え、その差を物ごとの dissipatedEnergy に足す。
// 接触・摩擦・AVBD の陰的な積分の減衰・仕上げ(α = 0)の位置の直しの全部が差に入る(どの行で失ったかは分けない)。
// 小刻みの外の出入り(押す力積・現れる・消える・重力の差し替え)は差に入らない(次の初めに数え直す)ので、帳簿の式は
//   (物が世界に入った時の力学的エネルギー)+(押した分)−(今の力学的エネルギー)= Σ dissipatedEnergy
// が押しの無い間ビット単位で成り立つ(tests/physics_test の energy)。物ごとの値は運動量のやり取り(当たった物が当てられた物を動かす)を含むので、
// 物ごとの正負に物理の意味は無い。意味があるのは合計(と、接して動く物の組の合計)。
// 単位: 2^-10 µJ(約 1 nJ)。質量 mg × 速さ² (2^-20 m/s)² = 2^-40 µJ なので 10 進の係数が出ない。int64 で約 9 × 10^9 J まで。
// 世界のセルのエネルギー(1 mJ。units.hlsli)へ渡す時は 1000 × 2^10 で割り、端数を帳簿に残す。
FX_CONST uint32_t PX_ENERGY_FRACTION_BITS = 10;

// 値の 2 乗(2^-20 → 2^-24。速さ・角速度・長さ)
FX_FN uint64_t PxSquareQ24(int64_t value) {
    const uint64_t magnitude = FxAbsU64(value);
    return FxShiftRightU128(FxMulU64Full(magnitude, magnitude), 16);
}

// 運動 + 重力の位置(½ m v² + m g y)。gravity は 2^-20 m/s²(y の負の向き)
// s = v² + 2 g y(2^-24 m²/s²)、½ × mg × 10^-6 × s × 2^-24 J = m s × 2^-25 µJ = m s / 2^15(2^-10 µJ)
FX_FN int64_t PxTranslationalEnergy(PxBody body, int64_t gravity) {
    const int64_t speedSquared = (int64_t)(PxSquareQ24(body.velocity.x) + PxSquareQ24(body.velocity.y) +
                                           PxSquareQ24(body.velocity.z));
    const int64_t height = FxMulShiftS64(gravity, body.position.y, 15);  // 2 g y(2^-40 → 2^-24)
    return FxMulShiftS64((int64_t)body.massMilligrams, speedSquared + height, 15);
}

// 回転(½ Σ I_k ω_k²。直方体 I_x = m (h_y² + h_z²) / 3。ω は局所の向き)
// r_k ω_k²(2^-24 m²/s²)の和を Σ として、½ × mg × 10^-6 × Σ / 3 × 2^-24 J = m Σ / 2^15 / 3(2^-10 µJ)
FX_FN int64_t PxRotationalEnergy(PxBody body) {
    const PxMat3 rotation = PxRotationMatrix(body.rotation);
    const PxVec3 local = PxMulMatTransposed(rotation, body.angularVelocity, PX_UNIT_SHIFT);
    const uint64_t squareX = PxSquareQ24(body.halfExtent.x);
    const uint64_t squareY = PxSquareQ24(body.halfExtent.y);
    const uint64_t squareZ = PxSquareQ24(body.halfExtent.z);
    const uint64_t sum = FxShiftRightU128(FxMulU64Full(squareY + squareZ, PxSquareQ24(local.x)), 24) +
                         FxShiftRightU128(FxMulU64Full(squareX + squareZ, PxSquareQ24(local.y)), 24) +
                         FxShiftRightU128(FxMulU64Full(squareX + squareY, PxSquareQ24(local.z)), 24);

    return (int64_t)(FxShiftRightU128(FxMulU64Full(body.massMilligrams, sum), 15) / 3);
}

// 力学的エネルギー(2^-10 µJ)。動かない物・世界にいない物は 0
FX_FN int64_t PxMechanicalEnergy(PxBody body, int64_t gravity) {
    if (!PxIsDynamic(body) || body.active == 0)
        return 0;

    return PxTranslationalEnergy(body, gravity) + PxRotationalEnergy(body);
}

// --- 刻みの初め: 物の初期化 -----------------------------------------------------------------------
// 慣性の目標と初めの推定。刻みの初めの姿勢を取り、Δ を 0 に、色を消す
// gravity は PxParameters::gravity(2^-20 m/s²。0 以上)
FX_FN PxBody PxInitializeBody(PxBody body, int64_t rate, int64_t gravity) {
    // 重力の 1 小刻みの変位 g h²(2^-32 m)= g(2^-20 m/s²)× 2^12 / rate²
    const int64_t gravityStep = (gravity << PX_DELTA_EXTRA_BITS) / (rate * rate);

    body.startPosition = body.position;
    body.startRotation = body.rotation;
    body.deltaLinear = PxMakeVec3(0, 0, 0);
    body.deltaAngular = PxMakeVec3(0, 0, 0);
    body.color = PX_NO_COLOR;
    if (!PxIsDynamic(body) || body.active == 0)
        return body;

    // 小刻みの初めの力学的エネルギー(押した分・重力の差し替えはここで数え直す。T-0519)
    body.mechanicalEnergy = PxMechanicalEnergy(body, gravity);

    const PxMat3 rotation = PxRotationMatrix(body.rotation);
    body.inertiaWorld.row0 = PxWorldInertiaRow(rotation, body.inertiaOverH2, 0);
    body.inertiaWorld.row1 = PxWorldInertiaRow(rotation, body.inertiaOverH2, 1);
    body.inertiaWorld.row2 = PxWorldInertiaRow(rotation, body.inertiaOverH2, 2);

    // v h(2^-32 m)= v(2^-20 m/s)× 2^12 / rate
    const PxVec3 velocityStep = PxMakeVec3((body.velocity.x << PX_DELTA_EXTRA_BITS) / rate,
                                           (body.velocity.y << PX_DELTA_EXTRA_BITS) / rate,
                                           (body.velocity.z << PX_DELTA_EXTRA_BITS) / rate);
    body.inertialLinear = PxMakeVec3(velocityStep.x, velocityStep.y - gravityStep, velocityStep.z);
    body.inertialAngular = PxMakeVec3((body.angularVelocity.x << PX_DELTA_EXTRA_BITS) / rate,
                                      (body.angularVelocity.y << PX_DELTA_EXTRA_BITS) / rate,
                                      (body.angularVelocity.z << PX_DELTA_EXTRA_BITS) / rate);

    // 初めの推定: 前の刻みで重力の向きに加速していた割合(Q16)だけ重力を入れる(適応的なウォームスタート)。
    // 無重力では入れるものが無い(0 で割らない)
    const int64_t accelerationY = (body.velocity.y - body.previousVelocity.y) * rate;  // 2^-20 m/s²
    const int64_t weightQ16 = gravity > 0 ? PxClamp(FxDivShiftS64(-accelerationY, gravity, 16), 0, 65536) : 0;
    body.deltaLinear = PxMakeVec3(velocityStep.x, velocityStep.y - FxMulShiftS64(gravityStep, weightQ16, 16),
                                  velocityStep.z);
    body.deltaAngular = body.inertialAngular;

    return body;
}

// --- 広域の選別と接触の生成 -------------------------------------------------------------------------
// 組の余裕(先読みの接触: 速さぶん広げる。2^-20 m)。組にしないなら -1。
// 角速度(2^-20 rad/s)× 半径(2^-20 m)/ 2^20 = 2^-20 m/s
FX_FN int64_t PxPairMargin(PxBody a, PxBody b, PxParameters p, int64_t rate) {
    if (a.active == 0 || b.active == 0 || (!PxIsDynamic(a) && !PxIsDynamic(b)))
        return -1;

    const int64_t spinA = FxMulShiftS64((int64_t)PxLength(a.angularVelocity), a.boundingRadius, 20);
    const int64_t spinB = FxMulShiftS64((int64_t)PxLength(b.angularVelocity), b.boundingRadius, 20);
    const int64_t relativeSpeed = (int64_t)PxLength(PxSub(a.velocity, b.velocity)) + spinA + spinB;
    const int64_t margin = p.collisionMargin + relativeSpeed / rate;
    if ((int64_t)PxLength(PxSub(a.position, b.position)) > a.boundingRadius + b.boundingRadius + margin)
        return -1;

    return margin;
}

// 組の見出し(点は無し): 硬さの下限 = 組の重い方の M/h² × startPenalty、
// 上限 = 組の軽い方(動く物)の M/h² × 2^penaltyRatioShift(その物の 6×6 の条件数がこれで抑えられる)
struct PxPenaltyRange {
    int64_t low;
    int64_t high;
};

FX_FN PxPenaltyRange PxPairPenaltyRange(PxBody bodyA, PxBody bodyB, PxParameters p, int64_t rate) {
    const int64_t pairMassOverH2 = PxMassOverStepSquared(PxMaxU64(bodyA.massMilligrams, bodyB.massMilligrams), rate);
    PxPenaltyRange range;
    range.low = PxMax(p.penaltyMin, FxMulShiftS64(pairMassOverH2, p.startPenaltyQ16, 16));

    uint64_t lighterMass = PxMinU64(bodyA.massMilligrams, bodyB.massMilligrams);
    if (!PxIsDynamic(bodyA))
        lighterMass = bodyB.massMilligrams;
    else if (!PxIsDynamic(bodyB))
        lighterMass = bodyA.massMilligrams;

    const int64_t ratioCap = PxMassOverStepSquared(lighterMass, rate) << p.penaltyRatioShift;
    range.high = PxMax(range.low, PxMin(p.penaltyMax, ratioCap));

    return range;
}

// 組の転がりの抵抗の係数: 両方の物の大きい方(柔らかい方の材料が転がりを止める。T-1555)
FX_FN uint32_t PxPairRolling(PxBody bodyA, PxBody bodyB) {
    return bodyA.rollingResistanceQ16 > bodyB.rollingResistanceQ16 ? bodyA.rollingResistanceQ16
                                                                   : bodyB.rollingResistanceQ16;
}

FX_FN PxManifold PxBeginManifold(uint32_t a, uint32_t b, PxBody bodyA, PxBody bodyB, PxVec3 normal, int64_t frictionQ16,
                                 PxParameters p, int64_t rate) {
    PxManifold manifold = PX_ZERO(PxManifold);
    manifold.bodyA = a;
    manifold.bodyB = b;
    manifold.normal = normal;
    manifold.frictionQ16 = frictionQ16;
    manifold.rollingQ16 = PxPairRolling(bodyA, bodyB);

    const PxPenaltyRange range = PxPairPenaltyRange(bodyA, bodyB, p, rate);
    manifold.minPenalty = range.low;
    manifold.maxPenalty = range.high;

    return manifold;
}

// 接触の生成の 1 点を、両方の物の局所座標の点にする(λ は 0、硬さは組の下限)
FX_FN PxContactPoint PxMakeContactPoint(PxContactPointGeometry source, PxVec3 normal, PxBox shapeA, PxBox shapeB,
                                        int64_t minPenalty) {
    PxContactPoint contactPoint = PX_ZERO(PxContactPoint);
    contactPoint.feature = source.feature;
    contactPoint.normal = normal;
    contactPoint.localA = PxMulMatTransposed(shapeA.rotation, PxSub(source.pointA, shapeA.center), PX_UNIT_SHIFT);
    contactPoint.localB = PxMulMatTransposed(shapeB.rotation, PxSub(source.pointB, shapeB.center), PX_UNIT_SHIFT);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_POINT_ROWS; ++r)
        contactPoint.rows[r].penalty = minPenalty;

    return contactPoint;
}

// --- 前の刻みの組の読み方 --------------------------------------------------------------------------
// 引き継ぎ(PxBuildManifold・PxInheritFromPrevious・PxMatchByProximity)は前の組を Previous 型で読む: Count() と Point(j)。
// CPU は局所に持つ組(PxPreviousManifold)、GPU はバッファから点を 1 つずつ読む(physics_bindings.hlsli の GpuPreviousManifold)。
// GPU で組(3 KB)を 2 つ局所に持つと、Work Graph のノードの中で GPU が固まった(局所の変数が約 5〜6 KB を超えると。T-0092)
struct PxPreviousManifold {
    PxManifold manifold;  // count = 0 なら前の組は無い

    uint32_t Count() { return manifold.count; }

    PxContactPoint Point(uint32_t j) { return manifold.points[j]; }
};

// 丸めた凸の当たりの点の印(physics_convex_contact.hlsli の PX_FEATURE_ROUNDED と同じ値。箱どうしの特徴は使わないビット)
FX_CONST uint32_t PX_ROUNDED_FEATURE_BIT = 1u << 29;

// 丸めた凸の点の静止摩擦の留め点を捨てる、今の当たりの点とのずれ(2^-20 m。約 1 mm。T-1592)
FX_CONST int64_t PX_ROUNDED_ANCHOR_DRIFT = 1 << 10;

// 丸めた凸の当たりの点は、丸めた面の上を転がると同じ特徴のまま当たる所が動く(箱の特徴は角 = 物の決まった点)。
// 前の留め点を保つと、留め点どうしは離れていないのに本当の当たる所が食い込んでいき、解きはそれを見ない(T-1592 の convex_pile の
// 食い込み 15〜27 mm)。どちらかの物の局所で、今の当たりの点が留め点から PX_ROUNDED_ANCHOR_DRIFT を超えて動いたら留め点を捨てる
FX_FN bool PxRoundedAnchorMoved(PxContactPoint oldPoint, PxContactPoint contactPoint) {
    if ((contactPoint.feature & PX_ROUNDED_FEATURE_BIT) == 0)
        return false;

    const int64_t movedA = (int64_t)PxLength(PxSub(contactPoint.localA, oldPoint.localA));
    const int64_t movedB = (int64_t)PxLength(PxSub(contactPoint.localB, oldPoint.localB));
    return movedA >= PX_ROUNDED_ANCHOR_DRIFT || movedB >= PX_ROUNDED_ANCHOR_DRIFT;
}

// 前の刻みの同じ特徴の点から λ・硬さ・静止摩擦の接触点を引き継ぐ(丸めた凸の点で当たる所が動いたら接触点は今のもの。T-1592)
template <typename Previous>
FX_FN PxContactPoint PxInheritFromPrevious(PxContactPoint contactPoint, Previous old) {
    for (uint32_t j = 0; j < old.Count(); ++j) {
        const PxContactPoint oldPoint = old.Point(j);
        if (oldPoint.feature != contactPoint.feature)
            continue;

        FX_UNROLL
        for (uint32_t r = 0; r < PX_POINT_ROWS; ++r)
            contactPoint.rows[r] = oldPoint.rows[r];

        contactPoint.stick = oldPoint.stick;
        if (contactPoint.stick == 0)
            continue;

        if (PxRoundedAnchorMoved(oldPoint, contactPoint)) {
            contactPoint.stick = 0;
            continue;
        }

        contactPoint.localA = oldPoint.localA;
        contactPoint.localB = oldPoint.localB;
    }

    return contactPoint;
}

// 特徴の番号が合わなかった点(切り抜きの境界にかかった頂点・4 点の選び方が変わった)は、
// 特徴で使われなかった前の点のうち一番近いもの(proximity 以内・法線が近い)から λ と硬さを引き継ぐ(1 対 1)。
// 静止している山で、荷重のかかった点の λ が刻みごとに 0 に戻って揺れ続けるのを防ぐ(T-0091)
template <typename Previous>
FX_FN PxManifold PxMatchByProximity(PxQuat rotationA, Previous old, PxManifold manifold, int64_t proximity) {
    // 使った前の点・合った新しい点の印(ビット j / k。点は PX_MANIFOLD_POINTS まで)
    uint32_t usedOld = 0;
    uint32_t matchedNew = 0;
    for (uint32_t k = 0; k < manifold.count; ++k) {
        for (uint32_t j = 0; j < old.Count(); ++j) {
            if (old.Point(j).feature != manifold.points[k].feature)
                continue;

            usedOld |= 1u << j;
            matchedNew |= 1u << k;
        }
    }

    const PxMat3 rotation = PxRotationMatrix(rotationA);
    for (uint32_t k = 0; k < manifold.count; ++k) {
        if ((matchedNew & (1u << k)) != 0)
            continue;

        const PxVec3 here = PxMulMat(rotation, manifold.points[k].localA, PX_UNIT_SHIFT);
        int32_t nearestIndex = -1;
        int64_t nearest = proximity;
        for (uint32_t j = 0; j < old.Count(); ++j) {
            const PxContactPoint oldPoint = old.Point(j);
            const PxVec3 there = PxMulMat(rotation, oldPoint.localA, PX_UNIT_SHIFT);
            const int64_t distance = (int64_t)PxLength(PxSub(here, there));
            const bool similar = PxDot(oldPoint.normal, manifold.points[k].normal, PX_UNIT_SHIFT) >=
                                 PX_NORMAL_SIMILARITY;
            if ((usedOld & (1u << j)) != 0 || distance >= nearest || !similar)
                continue;

            nearest = distance;
            nearestIndex = (int32_t)j;
        }

        if (nearestIndex < 0)
            continue;

        usedOld |= 1u << (uint32_t)nearestIndex;
        const PxContactPoint nearestPoint = old.Point((uint32_t)nearestIndex);
        FX_UNROLL
        for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
            manifold.points[k].rows[r].lambda = nearestPoint.rows[r].lambda;
            manifold.points[k].rows[r].penalty = nearestPoint.rows[r].penalty;
        }
    }

    return manifold;
}

// 接触の生成の結果から組を作り、前の刻みの同じ組(無ければ Count() = 0 のもの)から引き継ぐ。点が無ければ count = 0
template <typename Previous>
FX_FN PxManifold PxBuildManifold(uint32_t a, uint32_t b, PxBody bodyA, PxBody bodyB, PxContactGeometry geometry,
                                 int64_t frictionQ16, Previous previous, PxParameters p, int64_t rate) {
    PxManifold manifold = PxBeginManifold(a, b, bodyA, bodyB, geometry.normal, frictionQ16, p, rate);
    const PxBox shapeA = PxShapeOf(bodyA);
    const PxBox shapeB = PxShapeOf(bodyB);
    for (uint32_t k = 0; k < geometry.count; ++k) {
        const PxContactPoint contactPoint = PxMakeContactPoint(geometry.points[k], geometry.normal, shapeA, shapeB,
                                                               manifold.minPenalty);
        manifold.points[manifold.count] = PxInheritFromPrevious(contactPoint, previous);
        manifold.count += 1;
    }

    return PxMatchByProximity(bodyA.rotation, previous, manifold, p.proximityMatch);
}

// 接触の生成の最大の食い込み(2^-20 m。食い込んでいなければ 0)
FX_FN int64_t PxMaxPenetration(PxContactGeometry geometry) {
    int64_t deepest = 0;
    for (uint32_t k = 0; k < geometry.count; ++k)
        deepest = PxMax(deepest, -geometry.points[k].separation);

    return deepest;
}

// --- 硬さの増え方と、刻みをまたいだ引き継ぎ --------------------------------------------------------
// β の「触れている質量」: 動く物は自分の質量から始め、組の相手(動く物)の質量の最大を取る
FX_FN uint64_t PxTouchMass(PxBody body) {
    return PxIsDynamic(body) ? body.massMilligrams : 0;
}

// β = βkg × 組の両方に触れている物の中で一番重い質量(mg)。
// 軽い物どうし・軽い物と地面の組も、上に重い物が載れば速く硬くなる(重い物に押されて潰れるのを少ない反復で止める。T-0091)
FX_FN int64_t PxBetaOf(uint64_t massMilligrams, PxParameters p) {
    return (int64_t)(massMilligrams / 1000000) * p.betaPerKilogram +
           (int64_t)(massMilligrams % 1000000) * p.betaPerKilogram / 1000000;
}

// 1 行の硬さを γ 倍して low〜high に収める
FX_FN PxRow PxDecayPenalty(PxRow row, int64_t gammaQ16, int64_t low, int64_t high) {
    row.penalty = PxClamp(FxMulShiftS64(row.penalty, gammaQ16, 16), low, high);

    return row;
}

// λ はそのまま、硬さは γ 倍(組の下限〜上限に収める)
FX_FN PxManifold PxWarmStartManifold(PxManifold manifold, int64_t gammaQ16) {
    const int64_t low = manifold.minPenalty;
    const int64_t high = manifold.maxPenalty;
    for (uint32_t k = 0; k < manifold.count; ++k) {
        FX_UNROLL
        for (uint32_t r = 0; r < PX_POINT_ROWS; ++r)
            manifold.points[k].rows[r] = PxDecayPenalty(manifold.points[k].rows[r], gammaQ16, low, high);
    }

    return manifold;
}

// --- 線形化と、反復の途中の探し直し ---------------------------------------------------------------
// 転がりの腕(2^-20 m): 動く物の、重心から接触点までの法線の向きの長さ(球なら半径)。両方動くなら短い方。
// 抵抗の回る力 = 係数 × 法線の力 × 腕(転がりの抵抗の一般の形 τ = c N r。T-1555)
FX_FN int64_t PxRollingArm(PxVec3 normal, PxVec3 armA, PxVec3 armB, PxBody a, PxBody b) {
    const int64_t armLengthA = PxAbs(PxDot(armA, normal, PX_UNIT_SHIFT));
    const int64_t armLengthB = PxAbs(PxDot(armB, normal, PX_UNIT_SHIFT));
    if (!PxIsDynamic(a))
        return PxIsDynamic(b) ? armLengthB : 0;

    if (!PxIsDynamic(b))
        return armLengthA;

    return PxMin(armLengthA, armLengthB);
}

// 転がりの行: 軸 axis(Q1.30)の回りの相対の回り(B − A)× 腕。C(2^-32 m)= 腕 × 回りの角。刻みの初めの値は 0
// (刻みの中で回る分だけに逆らう。∂C/∂θ = ±腕 × 軸〔2^-30 m〕・向きの行は 0)
FX_FN PxRow PxLinearizeRollingRow(PxRow row, PxVec3 axis, int64_t arm) {
    const PxVec3 jacobian = PxMakeVec3(FxMulShiftS64(axis.x, arm, PX_ARM_TO_JACOBIAN_SHIFT),
                                       FxMulShiftS64(axis.y, arm, PX_ARM_TO_JACOBIAN_SHIFT),
                                       FxMulShiftS64(axis.z, arm, PX_ARM_TO_JACOBIAN_SHIFT));
    row.direction = PxMakeVec3(0, 0, 0);
    row.angularA = PxNegate(jacobian);
    row.angularB = jacobian;
    row.c0 = 0;

    return row;
}

// 刻みの初めの姿勢で 1 点を線形化する(法線は点ごと)
FX_FN PxContactPoint PxLinearizePoint(PxContactPoint contactPoint, PxBody a, PxBody b) {
    const PxVec3 first = PxFirstTangent(contactPoint.normal);
    const PxVec3 second = PxCross(contactPoint.normal, first, PX_UNIT_SHIFT);
    const PxVec3 armA = PxMulMat(PxRotationMatrix(a.startRotation), contactPoint.localA, PX_UNIT_SHIFT);
    const PxVec3 armB = PxMulMat(PxRotationMatrix(b.startRotation), contactPoint.localB, PX_UNIT_SHIFT);
    const PxVec3 gap = PxSub(PxAdd(b.startPosition, armB), PxAdd(a.startPosition, armA));
    contactPoint.rows[0] = PxLinearizeRow(contactPoint.rows[0], contactPoint.normal, armA, armB, gap);
    contactPoint.rows[1] = PxLinearizeRow(contactPoint.rows[1], first, armA, armB, gap);
    contactPoint.rows[2] = PxLinearizeRow(contactPoint.rows[2], second, armA, armB, gap);

    const int64_t rollingArm = PxRollingArm(contactPoint.normal, armA, armB, a, b);
    contactPoint.rows[3] = PxLinearizeRollingRow(contactPoint.rows[3], first, rollingArm);
    contactPoint.rows[4] = PxLinearizeRollingRow(contactPoint.rows[4], second, rollingArm);

    return contactPoint;
}

FX_FN PxManifold PxLinearizeManifold(PxManifold manifold, PxBody a, PxBody b) {
    for (uint32_t k = 0; k < manifold.count; ++k)
        manifold.points[k] = PxLinearizePoint(manifold.points[k], a, b);

    return manifold;
}

// 反復の途中で、今の推定の姿勢(刻みの初め + Δ)で接触を探し直し、まだ無い特徴の点を足す(回って当たる角・跳ね返りで当たる面)。
// 刻みの初めの姿勢で線形化する(ほかの点と同じ式)。組は増やさない(彩色が変わるため)。
// 止まっている組(1 刻みの動きが recollideMinMotion 以下)は探さない(静止の釣り合いを崩さない)
FX_FN bool PxShouldRecollide(PxBody a, PxBody b, PxParameters p) {
    return PxStepMotion(a) + PxStepMotion(b) > p.recollideMinMotion;
}

// 探し直した当たり(今の推定の姿勢 shapeA・shapeB で作った geometry)のうち、まだ無い特徴の点を足す
FX_FN PxManifold PxMergeRecollided(PxManifold manifold, PxBody a, PxBody b, PxBox shapeA, PxBox shapeB,
                                   PxContactGeometry geometry) {
    for (uint32_t k = 0; k < geometry.count && manifold.count < PX_MANIFOLD_POINTS; ++k) {
        bool known = false;
        for (uint32_t j = 0; j < manifold.count; ++j)
            known = known || manifold.points[j].feature == geometry.points[k].feature;

        if (known)
            continue;

        const PxContactPoint contactPoint = PxMakeContactPoint(geometry.points[k], geometry.normal, shapeA, shapeB,
                                                               manifold.minPenalty);
        manifold.points[manifold.count] = PxLinearizePoint(contactPoint, a, b);
        manifold.count += 1;
    }

    return manifold;
}

// 箱どうしの探し直し(丸めた凸の組は CPU の手本が PxCollideConvex で同じ形に作る。T-1586)
FX_FN PxManifold PxRecollideManifold(PxManifold manifold, PxBody a, PxBody b, PxParameters p) {
    if (!PxShouldRecollide(a, b, p))
        return manifold;

    const PxBox shapeA = PxEstimatedShape(a);
    const PxBox shapeB = PxEstimatedShape(b);
    return PxMergeRecollided(manifold, a, b, shapeA, shapeB, PxCollideBoxes(shapeA, shapeB, p.collisionMargin));
}

// --- 反復: 物ごとの 6×6 と、λ と硬さの更新 ----------------------------------------------------------
// 摩擦の上限 μ|λn|(2^-16 N)
FX_FN int64_t PxFrictionBound(PxContactPoint contactPoint, int64_t frictionQ16) {
    return FxMulShiftS64(frictionQ16, PxAbs(contactPoint.rows[0].lambda), 16);
}

// 行 r の力の上下限(2^-16 N): 法線は押すだけ・接線は μ|λn|・転がりは 係数 × |λn|(T-1555)
struct PxRowBounds {
    int64_t lower;
    int64_t upper;
};

FX_FN PxRowBounds PxRowBoundsOf(uint32_t r, int64_t frictionBound, int64_t rollingBound) {
    const int64_t bound = r < PX_FIRST_ROLLING_ROW ? frictionBound : rollingBound;
    PxRowBounds bounds;
    bounds.lower = r == 0 ? PX_MOST_NEGATIVE : -bound;
    bounds.upper = r == 0 ? 0 : bound;

    return bounds;
}

// 行 r を解きに入れるか。転がりの行は、転がりの抵抗のある組の、丸めた凸の当たりの点だけ(D-748。T-1586)。
// 箱どうし・抵抗 0 の組は転がりの行を足さない(= 前の版の抵抗 0 と同じ 6×6)
FX_FN bool PxUsesRow(uint32_t r, int64_t rollingQ16, uint32_t feature) {
    return r < PX_FIRST_ROLLING_ROW || (rollingQ16 != 0 && (feature & PX_ROUNDED_FEATURE_BIT) != 0);
}

// 1 つの接触点の行を、物の 6×6 に足す(物が A なら法線の向きを逆に)
FX_FN PxBodySystem PxAddPointRows(PxBodySystem system, PxContactPoint contactPoint, int64_t frictionQ16,
                                  int64_t rollingQ16, bool isA, int64_t alphaQ16, int64_t gapSlop, PxVec3 deltaLinearA,
                                  PxVec3 deltaAngularA, PxVec3 deltaLinearB, PxVec3 deltaAngularB) {
    const int64_t frictionBound = PxFrictionBound(contactPoint, frictionQ16);
    const int64_t rollingBound = PxFrictionBound(contactPoint, rollingQ16);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
        if (!PxUsesRow(r, rollingQ16, contactPoint.feature))
            continue;

        const PxRow row = contactPoint.rows[r];
        const PxRowBounds bounds = PxRowBoundsOf(r, frictionBound, rollingBound);
        const int64_t lower = bounds.lower;
        const int64_t upper = bounds.upper;
        const int64_t constraint = PxConstraintValue(row, r == 0, alphaQ16, gapSlop, deltaLinearA, deltaAngularA,
                                                     deltaLinearB, deltaAngularB);
        const int64_t force = PxRowForce(row, constraint, lower, upper);
        const PxVec3 direction = PxSelect(isA, PxNegate(row.direction), row.direction);
        system = PxAddRow(system, direction, PxSelect(isA, row.angularA, row.angularB), row.penalty, force);
    }

    return system;
}

// 慣性の項から始める(行は PxAddPointRows で足す)
FX_FN PxBodySystem PxBeginSystemOf(PxBody body) {
    return PxBeginBodySystem(body.massOverH2, body.inertiaWorld, PxSub(body.deltaLinear, body.inertialLinear),
                             PxSub(body.deltaAngular, body.inertialAngular));
}

// 解いた 6×6 の解を Δ から引く
FX_FN PxBody PxApplySolution(PxBody body, PxVec6 solution) {
    body.deltaLinear = PxSub(body.deltaLinear, PxMakeVec3(solution.v[0], solution.v[1], solution.v[2]));
    body.deltaAngular = PxSub(body.deltaAngular, PxMakeVec3(solution.v[3], solution.v[4], solution.v[5]));

    return body;
}

// λ = clamp(k C + λ)。上下限に張り付いていなければ硬さを β|C| だけ上げる。静止摩擦の判定も
FX_FN PxContactPoint PxUpdatePointDuals(PxContactPoint contactPoint, int64_t frictionQ16, int64_t rollingQ16,
                                        int64_t beta, int64_t maxPenalty, int64_t alphaQ16, PxParameters p,
                                        PxVec3 deltaLinearA, PxVec3 deltaAngularA, PxVec3 deltaLinearB,
                                        PxVec3 deltaAngularB) {
    // 上下限は反復の初めの法線の λ から(法線の行を先に更新しても、この点の接線・転がりの上限は変えない。前の版と同じ)
    const int64_t frictionBound = PxFrictionBound(contactPoint, frictionQ16);
    const int64_t rollingBound = PxFrictionBound(contactPoint, rollingQ16);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_POINT_ROWS; ++r) {
        if (!PxUsesRow(r, rollingQ16, contactPoint.feature))
            continue;

        PxRow row = contactPoint.rows[r];
        const PxRowBounds bounds = PxRowBoundsOf(r, frictionBound, rollingBound);
        const int64_t lower = bounds.lower;
        const int64_t upper = bounds.upper;
        const int64_t constraint = PxConstraintValue(row, r == 0, alphaQ16, p.gapSlop, deltaLinearA, deltaAngularA,
                                                     deltaLinearB, deltaAngularB);
        row.lambda = PxRowForce(row, constraint, lower, upper);
        if (row.lambda > lower && row.lambda < upper) {
            const int64_t grown = row.penalty + FxMulShiftS64(beta, PxAbs(constraint), PX_FORCE_FROM_PENALTY_SHIFT);
            row.penalty = PxMin(grown, maxPenalty);
        }

        contactPoint.rows[r] = row;
    }

    const int64_t drift = (int64_t)PxLength(PxMakeVec3(contactPoint.rows[1].c0, contactPoint.rows[2].c0, 0));
    const bool held = PxAbs(contactPoint.rows[1].lambda) < frictionBound &&
                      PxAbs(contactPoint.rows[2].lambda) < frictionBound;
    contactPoint.stick = held && drift < p.stickThreshold ? 1u : 0u;

    return contactPoint;
}

// --- ジョイント(T-1556・ADR-0605 決定 3・ADR-0609)----------------------------------------------------------------
// ジョイント 1 つ = 6 行(留める点のずれ 3 本 + 回りの差 3 本。軸は A の小刻みの初めの向きの x・y・z。試作 tools/physics_lab/avbd_joints.cpp と同じ形)。
// 接触の行と同じく小刻みの初めの姿勢で線形化する(C = C0 + J·Δ。試作は今の推定で毎回求め直す。違いは ADR-0609)。
// 回りの行は腕 lever(2^-20 m)を掛けて長さの行にする(C = 回りの角 × lever・J = ±軸 × lever。硬さと 6×6 の桁を位置の行と揃える)。
// 行の硬さ(stiffness): 0 = 行を使わない(自由な向き)/ PX_JOINT_HARD = 硬い行(拡張ラグランジュ: λ あり・硬さを β で増やす。接触の行と同じ)/
// 正 = 有限の硬さ(弾性: 力 = 硬さ × C、λ なし。位置の行は 2^-8 N/m、回りの行は 2^-8 N·m/rad。組の硬さの上限で止める)。
// D-739: 直接ジョイントでつながった組は接触を作らない(PhysicsWorld::UpdateContacts・physics_bindings.hlsli の CollectCandidates)。
FX_CONST uint32_t PX_JOINT_ROWS = 6;
FX_CONST uint32_t PX_JOINT_FIRST_TURN_ROW = 3;
FX_CONST int64_t PX_JOINT_HARD = -1;
FX_CONST uint32_t PX_JOINT_BROKEN = 1;               // flags: 切れた(T-1570。刻みの終わりの PxJointDamageStep が立てる)
FX_CONST uint32_t PX_JOINT_DAMAGE_FULL = 1u << 16;   // 傷み 1(切れる)。傷みと力の比は Q16
FX_CONST uint32_t PX_TURN_TO_CONSTRAINT_SHIFT = 18;  // 回りの角(Q30)× lever(2^-20 m)/ 2^18 = C(2^-32 m)

struct PxJoint {
    // --- つなぐ物 ---
    uint32_t bodyA;
    uint32_t bodyB;
    uint32_t flags;   // PX_JOINT_BROKEN
    uint32_t damage;  // 傷み(Q16。0〜PX_JOINT_DAMAGE_FULL。T-1570)

    // --- 留める点と休む時の向き ---
    PxVec3 localA;        // A の局所座標の留める点(2^-20 m)
    PxVec3 localB;        // B の局所座標の留める点
    PxQuat restRelative;  // 休む時の conj(qA) × qB(Q1.30。PxJointRestRelative)

    // --- 行の硬さ(上の約束)---
    int64_t stiffness[PX_JOINT_ROWS];

    // --- 強さと傷み(T-1570・design-objects §3.1。0 の強さはその向きでは切れない)---
    int64_t breakForce;           // 引き・押しの強さ(A の x の行の力。2^-16 N)
    int64_t breakShear;           // ずれの強さ(A の y・z の行の力の大きさ。2^-16 N)
    int64_t breakTorque;          // 曲げの強さ(A の y・z の回りの回る力の大きさ。2^-16 N·m)
    uint32_t damageThresholdQ16;  // 傷み始めの力の比 θ
    uint32_t damageRateQ16;       // 傷みの速さ(1/s。力の比が θ を 1 超えた時の 1 秒の傷み)
    uint32_t loadRatioQ16;        // 最後の力の比(力 ÷ 今の強さ。見る用。切れたら PX_JOINT_DAMAGE_FULL 以上)
    uint32_t reserved;            // 8 B に揃える
    int64_t force
        [PX_JOINT_ROWS];  // 最後の力(最後の本反復の λ か 硬さ × C。2^-16 N。回りの行は腕の位置の力 = 回る力 ÷ lever)

    // --- 小刻みの初めに決める(PxPrepareJoint)---
    int64_t lever;       // 回りの行の腕(2^-20 m。動く物の外接球の半径の小さい方)
    int64_t beta;        // 硬さの増え方(組の重い方の質量 × β)
    int64_t minPenalty;  // 硬い行の硬さの下限・上限(接触の組と同じ決め方 PxPairPenaltyRange)
    int64_t maxPenalty;
    int64_t
        startError[PX_JOINT_ROWS];  // 小刻みの初めの C(2^-32 m。硬い行が α で弱める元。PxRelinearizeJoint は変えない)
    PxRow rows[PX_JOINT_ROWS];      // C = rows.c0 + J·Δ(小刻みの初めか、途中で線形化し直した姿勢で)
};

FX_FN bool PxJointRowUsed(int64_t stiffness) {
    return stiffness != 0;
}

FX_FN bool PxJointRowHard(int64_t stiffness) {
    return stiffness < 0;
}

// 解きに入るか: 切れていない・両方の物が世界にいる・どちらかが動く
FX_FN bool PxJointIsLive(uint32_t flags, PxBody a, PxBody b) {
    return (flags & PX_JOINT_BROKEN) == 0 && a.active != 0 && b.active != 0 && (PxIsDynamic(a) || PxIsDynamic(b));
}

FX_FN PxQuat PxQuatConjugate(PxQuat q) {
    return PxMakeQuat(-q.x, -q.y, -q.z, q.w);
}

// 休む時の向きの差 conj(qA) × qB(ジョイントを作る時の向きから)
FX_FN PxQuat PxJointRestRelative(PxQuat rotationA, PxQuat rotationB) {
    return PxQuatMultiply(PxQuatConjugate(rotationA), rotationB);
}

// 回りの差(世界の向き。Q30 rad): qB × conj(qA × 休む時の差) の回転ベクトルを、短い方の回りの 2 × 虚部で近づける
// (小さい角で角そのもの。180° まで単調。硬い行は小刻みごとに 0 へ戻すので、使う所は小さい角)
FX_FN PxVec3 PxJointTwist(PxQuat rotationA, PxQuat rotationB, PxQuat rest) {
    const PxQuat difference = PxQuatMultiply(rotationB, PxQuatConjugate(PxQuatMultiply(rotationA, rest)));
    const int64_t factor = difference.w < 0 ? -2 : 2;

    return PxMakeVec3(factor * difference.x, factor * difference.y, factor * difference.z);
}

// 回りの行の腕(2^-20 m): 動く物の外接球の半径(両方動くなら小さい方)。0 にはしない
FX_FN int64_t PxJointLever(PxBody a, PxBody b) {
    int64_t lever = PxMin(a.boundingRadius, b.boundingRadius);
    if (!PxIsDynamic(a))
        lever = b.boundingRadius;
    else if (!PxIsDynamic(b))
        lever = a.boundingRadius;

    return PxMax(lever, 1);
}

// 傷みで柔らかく: 有限の硬さ × (1 − d)²(design-objects §3.1。d = 0 なら値はそのまま。T-1570)
FX_FN int64_t PxJointDamagedStiffness(int64_t stiffness, uint32_t damage) {
    const int64_t remainQ16 = (int64_t)(PX_JOINT_DAMAGE_FULL - damage);  // 32bit で引く(傷みは書く時に 1 で止めてある)

    return FxMulShiftS64(FxMulShiftS64(stiffness, remainQ16, 16), remainQ16, 16);
}

// 行の小刻みの硬さ: 硬い行は前の硬さを γ 倍して下限〜上限に(接触と同じ)、有限の行は材料の硬さ × (1 − d)²
// (回りの行は lever² で割る)を上限まで
FX_FN int64_t PxJointRowPenalty(int64_t penalty, int64_t stiffness, uint32_t damage, uint32_t r, int64_t lever,
                                int64_t gammaQ16, int64_t low, int64_t high) {
    if (!PxJointRowUsed(stiffness))
        return 0;

    if (PxJointRowHard(stiffness))
        return PxClamp(FxMulShiftS64(penalty, gammaQ16, 16), low, high);

    const int64_t softened = PxJointDamagedStiffness(stiffness, damage);
    if (r < PX_JOINT_FIRST_TURN_ROW)
        return PxMin(softened, high);

    // 2^-8 N·m/rad → 2^-8 N/m: k / lever²(lever は 2^-20 m)
    return PxMin(FxDivShiftS64(FxDivShiftS64(softened, lever, 20), lever, 20), high);
}

// 6 行を姿勢(位置 2^-20 m・向き Q1.30)で線形化する: 軸は A の向きの x・y・z、C0 はその姿勢の値(PxPrepareJoint・PxRelinearizeJoint)
FX_FN PxJoint PxLinearizeJointAt(PxJoint joint, PxVec3 positionA, PxQuat rotationA, PxVec3 positionB,
                                 PxQuat rotationB) {
    const PxMat3 frameA = PxRotationMatrix(rotationA);
    const PxVec3 armA = PxMulMat(frameA, joint.localA, PX_UNIT_SHIFT);
    const PxVec3 armB = PxMulMat(PxRotationMatrix(rotationB), joint.localB, PX_UNIT_SHIFT);
    const PxVec3 gap = PxSub(PxAdd(positionB, armB), PxAdd(positionA, armA));
    const PxVec3 twist = PxJointTwist(rotationA, rotationB, joint.restRelative);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        const PxVec3 axis = PxColumn(frameA, r % 3);
        PxRow row = joint.rows[r];
        if (r < PX_JOINT_FIRST_TURN_ROW) {
            row = PxLinearizeRow(row, axis, armA, armB, gap);
        } else {
            row = PxLinearizeRollingRow(row, axis, joint.lever);
            row.c0 = FxMulShiftS64(PxDot(axis, twist, PX_UNIT_SHIFT), joint.lever, PX_TURN_TO_CONSTRAINT_SHIFT);
        }

        joint.rows[r] = row;
    }

    return joint;
}

// 小刻みの初め: 硬さの範囲・β・腕を決め、6 行を刻みの初めの姿勢で線形化する(PxWarmStartManifold + PxLinearizeManifold の役)。
// 初めの誤差を startError に残す(硬い行が α で弱める元。途中で線形化し直しても変えない)
FX_FN PxJoint PxPrepareJoint(PxJoint joint, PxBody a, PxBody b, PxParameters p, int64_t rate) {
    const PxPenaltyRange range = PxPairPenaltyRange(a, b, p, rate);
    joint.minPenalty = range.low;
    joint.maxPenalty = range.high;
    joint.beta = PxBetaOf(PxMaxU64(PxTouchMass(a), PxTouchMass(b)), p);
    joint.lever = PxJointLever(a, b);
    joint = PxLinearizeJointAt(joint, a.startPosition, a.startRotation, b.startPosition, b.startRotation);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        joint.rows[r].penalty = PxJointRowPenalty(joint.rows[r].penalty, joint.stiffness[r], joint.damage, r,
                                                  joint.lever, p.gammaQ16, range.low, range.high);
        joint.startError[r] = joint.rows[r].c0;
    }

    return joint;
}

// 反復の途中(接触の探し直しと同じ反復)で、今の推定の姿勢(初め + Δ)で線形化し直す(ADR-0609)。
// C(Δ) = C0′ + J′·Δ が今の推定で本当の値になるように C0′ = C(推定) − J′·Δ。1 小刻みで大きく回る物で、留める点が回りの 2 次の分だけ離れるのを防ぐ
FX_FN PxJoint PxRelinearizeJoint(PxJoint joint, PxBody a, PxBody b) {
    const int64_t divisor = (int64_t)1 << PX_DELTA_EXTRA_BITS;
    const PxVec3 positionA = PxAdd(
        a.startPosition, PxMakeVec3(a.deltaLinear.x / divisor, a.deltaLinear.y / divisor, a.deltaLinear.z / divisor));
    const PxVec3 positionB = PxAdd(
        b.startPosition, PxMakeVec3(b.deltaLinear.x / divisor, b.deltaLinear.y / divisor, b.deltaLinear.z / divisor));
    const PxQuat rotationA = PxIntegrateRotation(a.startRotation, a.deltaAngular);
    const PxQuat rotationB = PxIntegrateRotation(b.startRotation, b.deltaAngular);
    joint = PxLinearizeJointAt(joint, positionA, rotationA, positionB, rotationB);
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        PxRow slope = joint.rows[r];
        slope.c0 = 0;
        const int64_t moved = PxConstraintValue(slope, false, 0, 0, a.deltaLinear, a.deltaAngular, b.deltaLinear,
                                                b.deltaAngular);
        joint.rows[r].c0 -= moved;
    }

    return joint;
}

// 行の C(2^-32 m)= C0 + J·Δ − α × 初めの誤差(硬い行。接触と同じく初めの誤差を α で弱める)。有限の行は弾性なので弱めない
FX_FN int64_t PxJointConstraint(PxRow row, int64_t stiffness, int64_t startError, int64_t alphaQ16, PxVec3 deltaLinearA,
                                PxVec3 deltaAngularA, PxVec3 deltaLinearB, PxVec3 deltaAngularB) {
    const int64_t value = PxConstraintValue(row, false, 0, 0, deltaLinearA, deltaAngularA, deltaLinearB, deltaAngularB);
    if (!PxJointRowHard(stiffness))
        return value;

    return value - FxMulShiftS64(startError, alphaQ16, 16);
}

// ジョイントの 1 行を物の 6×6 に足す(物が A なら向きを逆に)。力に上下限は無い(有限の行の λ は 0 のまま)
FX_FN PxBodySystem PxAddJointRow(PxBodySystem system, PxRow row, int64_t stiffness, int64_t startError, bool isA,
                                 int64_t alphaQ16, PxVec3 deltaLinearA, PxVec3 deltaAngularA, PxVec3 deltaLinearB,
                                 PxVec3 deltaAngularB) {
    if (!PxJointRowUsed(stiffness))
        return system;

    const int64_t constraint = PxJointConstraint(row, stiffness, startError, alphaQ16, deltaLinearA, deltaAngularA,
                                                 deltaLinearB, deltaAngularB);
    const int64_t force = PxRowForce(row, constraint, PX_MOST_NEGATIVE, -PX_MOST_NEGATIVE);
    const PxVec3 direction = PxSelect(isA, PxNegate(row.direction), row.direction);

    return PxAddRow(system, direction, PxSelect(isA, row.angularA, row.angularB), row.penalty, force);
}

FX_FN PxBodySystem PxAddJointRows(PxBodySystem system, PxJoint joint, bool isA, int64_t alphaQ16, PxVec3 deltaLinearA,
                                  PxVec3 deltaAngularA, PxVec3 deltaLinearB, PxVec3 deltaAngularB) {
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        system = PxAddJointRow(system, joint.rows[r], joint.stiffness[r], joint.startError[r], isA, alphaQ16,
                               deltaLinearA, deltaAngularA, deltaLinearB, deltaAngularB);
    }

    return system;
}

// 硬い行の λ = kC + λ と、硬さを β|C| だけ上げる(上限まで)。有限の行は何もしない
FX_FN PxRow PxUpdateJointRowDual(PxRow row, int64_t stiffness, int64_t startError, int64_t beta, int64_t maxPenalty,
                                 int64_t alphaQ16, PxVec3 deltaLinearA, PxVec3 deltaAngularA, PxVec3 deltaLinearB,
                                 PxVec3 deltaAngularB) {
    if (!PxJointRowHard(stiffness))
        return row;

    const int64_t constraint = PxJointConstraint(row, stiffness, startError, alphaQ16, deltaLinearA, deltaAngularA,
                                                 deltaLinearB, deltaAngularB);
    row.lambda = PxRowForce(row, constraint, PX_MOST_NEGATIVE, -PX_MOST_NEGATIVE);
    const int64_t grown = row.penalty + FxMulShiftS64(beta, PxAbs(constraint), PX_FORCE_FROM_PENALTY_SHIFT);
    row.penalty = PxMin(grown, maxPenalty);

    return row;
}

// 行の最後の力(2^-16 N。λ を更新した後に): 硬い行は λ、有限の行は 硬さ × C(弾性。λ なし)、使わない行は 0。
// 反復ごとに書き直すので、刻みの終わりには最後の小刻みの最後の本反復の値が残る(試作 avbd_joints.cpp の RecordJointForces と同じ所)
FX_FN int64_t PxJointRowLastForce(PxRow row, int64_t stiffness, int64_t startError, int64_t alphaQ16,
                                  PxVec3 deltaLinearA, PxVec3 deltaAngularA, PxVec3 deltaLinearB,
                                  PxVec3 deltaAngularB) {
    if (!PxJointRowUsed(stiffness))
        return 0;

    if (PxJointRowHard(stiffness))
        return row.lambda;

    const int64_t constraint = PxJointConstraint(row, stiffness, startError, alphaQ16, deltaLinearA, deltaAngularA,
                                                 deltaLinearB, deltaAngularB);

    return FxMulShiftS64(row.penalty, constraint, PX_FORCE_FROM_PENALTY_SHIFT);
}

FX_FN PxJoint PxUpdateJointDuals(PxJoint joint, int64_t alphaQ16, PxVec3 deltaLinearA, PxVec3 deltaAngularA,
                                 PxVec3 deltaLinearB, PxVec3 deltaAngularB) {
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        joint.rows[r] = PxUpdateJointRowDual(joint.rows[r], joint.stiffness[r], joint.startError[r], joint.beta,
                                             joint.maxPenalty, alphaQ16, deltaLinearA, deltaAngularA, deltaLinearB,
                                             deltaAngularB);
        joint.force[r] = PxJointRowLastForce(joint.rows[r], joint.stiffness[r], joint.startError[r], alphaQ16,
                                             deltaLinearA, deltaAngularA, deltaLinearB, deltaAngularB);
    }

    return joint;
}

// --- ジョイントの傷みと切れ(刻みの終わり。T-1570・design-objects §3.1・試作 avbd_joints.cpp の LoadRatio・UpdateJointDamage)---
// 1 つの向きの力の比(Q16)= 力 ÷ (強さ × (1 − d))。強さ 0 はこの向きでは切れない(0)。力が今の強さ以上なら PX_JOINT_DAMAGE_FULL
FX_FN uint32_t PxJointLoadRatio(uint64_t load, int64_t strength, uint32_t damage) {
    if (strength <= 0)
        return 0;

    const int64_t remainQ16 = (int64_t)(PX_JOINT_DAMAGE_FULL - damage);  // 32bit で引く
    const int64_t current = FxMulShiftS64(strength, remainQ16, 16);
    if (current <= 0 || load >= (uint64_t)current)
        return PX_JOINT_DAMAGE_FULL;

    return (uint32_t)FxDivShiftS64((int64_t)load, current, 16);
}

// 力の比 = max(引き・押し ÷ 引きの強さ、ずれ ÷ ずれの強さ、曲げ ÷ 曲げの強さ)。ねじれ(A の x の回り)は数えない(試作と同じ)。
// 曲げ = 回りの行の力(腕の位置。2^-16 N)× lever(2^-20 m)/ 2^20 = 2^-16 N·m
FX_FN uint32_t PxJointLoadRatioOf(PxJoint joint) {
    const uint64_t axial = FxAbsU64(joint.force[0]);
    const uint64_t shear = PxLength(PxMakeVec3(0, joint.force[1], joint.force[2]));
    const uint64_t bendingForce = PxLength(PxMakeVec3(0, joint.force[4], joint.force[5]));
    const uint64_t bending = (uint64_t)FxMulShiftS64((int64_t)bendingForce, joint.lever, 20);
    const uint32_t axialRatio = PxJointLoadRatio(axial, joint.breakForce, joint.damage);
    const uint32_t shearRatio = PxJointLoadRatio(shear, joint.breakShear, joint.damage);
    const uint32_t bendingRatio = PxJointLoadRatio(bending, joint.breakTorque, joint.damage);

    return (uint32_t)PxMaxU64(axialRatio, PxMaxU64(shearRatio, bendingRatio));
}

FX_FN bool PxJointBreakable(PxJoint joint) {
    return joint.breakForce > 0 || joint.breakShear > 0 || joint.breakTorque > 0;
}

// dd/dt = 速さ × max(0, 力の比 − θ)(1 刻み = 1/TICKS_PER_SECOND s)。d ≥ 1 か力の比 ≥ 1 で切れる。
// 切れたら λ と最後の力を 0 にする(次の刻みから解かず、組は当たりを取る = D-739。PxJointIsLive・IsJoined が印を見る)。
// 解きに入っていないジョイント(PxJointIsLive でない)は呼ばない(最後の力が古い)
FX_FN PxJoint PxJointDamageStep(PxJoint joint) {
    if ((joint.flags & PX_JOINT_BROKEN) != 0 || !PxJointBreakable(joint))
        return joint;

    const uint32_t ratio = PxJointLoadRatioOf(joint);
    const uint32_t threshold = joint.damageThresholdQ16;
    const uint32_t excess = ratio > threshold ? ratio - threshold : 0u;  // 32bit で引く
    const uint64_t grown = ((uint64_t)joint.damageRateQ16 * (uint64_t)excess >> 16) / (uint64_t)TICKS_PER_SECOND;
    const uint64_t damage = (uint64_t)joint.damage + grown;
    joint.damage = damage >= (uint64_t)PX_JOINT_DAMAGE_FULL ? PX_JOINT_DAMAGE_FULL : (uint32_t)damage;
    joint.loadRatioQ16 = ratio;
    if (joint.damage < PX_JOINT_DAMAGE_FULL && ratio < PX_JOINT_DAMAGE_FULL)
        return joint;

    joint.flags |= PX_JOINT_BROKEN;
    FX_UNROLL
    for (uint32_t r = 0; r < PX_JOINT_ROWS; ++r) {
        joint.rows[r].lambda = 0;
        joint.force[r] = 0;
    }

    return joint;
}

// --- 刻みの終わり -----------------------------------------------------------------------------
// 速度 = Δ / h(2^-20 m/s = 2^-32 m × rate / 2^12)
FX_FN PxBody PxUpdateVelocity(PxBody body, int64_t rate) {
    if (!PxIsDynamic(body) || body.active == 0)
        return body;

    const int64_t divisor = (int64_t)1 << PX_DELTA_EXTRA_BITS;
    body.previousVelocity = body.velocity;
    body.velocity = PxMakeVec3(body.deltaLinear.x * rate / divisor, body.deltaLinear.y * rate / divisor,
                               body.deltaLinear.z * rate / divisor);
    body.angularVelocity = PxMakeVec3(body.deltaAngular.x * rate / divisor, body.deltaAngular.y * rate / divisor,
                                      body.deltaAngular.z * rate / divisor);

    return body;
}

// 位置と向きを刻みの初め + Δ に。小刻みで失った力学的エネルギーを散逸の帳簿に足す(T-0519)。
// gravity は小刻みの初め(PxInitializeBody)と同じ値
FX_FN PxBody PxFinishBody(PxBody body, int64_t gravity) {
    if (!PxIsDynamic(body) || body.active == 0)
        return body;

    const int64_t divisor = (int64_t)1 << PX_DELTA_EXTRA_BITS;
    const PxVec3 step = PxMakeVec3(body.deltaLinear.x / divisor, body.deltaLinear.y / divisor,
                                   body.deltaLinear.z / divisor);
    body.position = PxAdd(body.startPosition, step);
    body.rotation = PxIntegrateRotation(body.startRotation, body.deltaAngular);

    const int64_t energy = PxMechanicalEnergy(body, gravity);
    body.dissipatedEnergy += body.mechanicalEnergy - energy;
    body.mechanicalEnergy = energy;

    return body;
}

// --- 彩色(Jones-Plassmann。優先度 = 剥がした回〔smallest-last の順〕、同じ回なら番号のハッシュ。T-1524)------------
// 剥がす(peel): 動く物の接触のグラフから、残りの中で隣の数が一番少ない物を回ごとにまとめて外す。最後まで残った物ほど先に塗る。
// smallest-last の順で塗ると色の数は「退化次数 + 1」以下になる(積み木の塔 = 道 → 2 色。ハッシュだけでは 3 色になりやすい)。
// 回の上限 PX_COLOR_PEEL_ROUNDS で止め、残った物は回 = 上限(一番先)として扱う。CPU(PhysicsWorld)と GPU(PeelRound)で同じ。
FX_CONST int32_t PX_COLOR_PEEL_ROUNDS = 16;

// 剥がした回(PX_NO_COLOR = 残った物 → 上限)
FX_FN int32_t PxPeelRank(int32_t peelRound) {
    return peelRound < 0 ? PX_COLOR_PEEL_ROUNDS : peelRound;
}

// j の優先度が i より低いか(剥がした回、同じならハッシュ、同じなら番号)
FX_FN bool PxColorPriorityBelow(uint32_t j, int32_t peelJ, uint32_t i, int32_t peelI) {
    const int32_t rankJ = PxPeelRank(peelJ);
    const int32_t rankI = PxPeelRank(peelI);
    if (rankJ != rankI)
        return rankJ < rankI;

    const uint64_t priorityJ = FxMix64((uint64_t)j + 1);
    const uint64_t priorityI = FxMix64((uint64_t)i + 1);
    return priorityJ < priorityI || (priorityJ == priorityI && j < i);
}

// 状態のハッシュに 1 つの物を足す(位置・向き・速度)
FX_FN uint64_t PxHashBody(uint64_t hash, PxBody body) {
    hash = FxHashCombine(hash, (uint64_t)body.position.x);
    hash = FxHashCombine(hash, (uint64_t)body.position.y);
    hash = FxHashCombine(hash, (uint64_t)body.position.z);
    hash = FxHashCombine(hash, (uint64_t)body.rotation.x);
    hash = FxHashCombine(hash, (uint64_t)body.rotation.y);
    hash = FxHashCombine(hash, (uint64_t)body.rotation.z);
    hash = FxHashCombine(hash, (uint64_t)body.rotation.w);
    hash = FxHashCombine(hash, (uint64_t)body.velocity.x);
    hash = FxHashCombine(hash, (uint64_t)body.velocity.y);
    hash = FxHashCombine(hash, (uint64_t)body.velocity.z);
    hash = FxHashCombine(hash, (uint64_t)body.angularVelocity.x);
    hash = FxHashCombine(hash, (uint64_t)body.angularVelocity.y);
    hash = FxHashCombine(hash, (uint64_t)body.angularVelocity.z);

    return hash;
}

PX_NAMESPACE_END

#endif  // BICAMERAL_PHYSICS_STEP_HLSLI
