// avbd_solver.h — 剛体の AVBD(Augmented Vertex Block Descent)の試作(double。T-0016)。
// 物 = 6 自由度の「頂点」。1 刻みの中は刻みの初めで線形化した接触(C = C0·(1−α) + J·Δx)を拡張ラグランジュ法で解き、
// 物ごとに 6×6 の連立方程式を解いて位置を直す(彩色した Gauss-Seidel)。整数版(shaders/common/physics_*.hlsli)の手本。
//
// データの流れ: sim::PhysicsScene(整数の場面)→ double に直す → Step() を繰り返す → bodies() と StepStats を読む
// T-1411(O-2・捨てる試作): 塊どうしのつなぎ目(Joint。柔らかさと傷み。design-objects §3.1)を足した。つなぎ目を足さなければ前と同じ。
// T-1412(O-2b・捨てる試作): objectDirectSolve なら、つなぎ目でつながった動く塊のまとまり(物)を、反復ごとに 1 つの連立として
// 直接解く(ブロックの疎な Cholesky。avbd_objects.cpp)。接触は今のまま局所(物の連立の対角に入れる)。
// T-1461(物のスリープ): sleep なら、静かな島(接触とジョイントでつながった塊の集まり)をスリープさせ、ウェイク中の塊が 0 の
// ティックは解きの全部を飛ばす。ウェイクはティックの頭で状態だけから決める(avbd_sleep.cpp・design-objects §1.4)。
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "box_collision.h"
#include "convex_collision.h"
#include "lab_math.h"
#include "object_fixed.h"
#include "sim/physics_scene.h"

namespace bicameral::lab {

    struct SolverParameters {
        // --- 反復 ---
        int iterations = 10;
        int substeps = 1;           // 1 刻みを何回に分けて解くか(分けるたびに接触を作り直す)
        bool postStabilize = true;  // 本反復は新しい誤差だけ防ぎ(α = 1)、最後の 1 回で残りの誤差を直す(速度に入れない)

        // --- 拡張ラグランジュ(AVBD の論文の記号)---
        double alpha = 0.99;  // postStabilize でないとき: 刻みの初めの誤差を 1 刻みで直す割合の残り
        double gamma = 0.99;  // 刻みをまたいだ λ と硬さの引き継ぎの割合
        double betaPerKilogram =
            1e5;  // 硬さの増え方 β(N/m を |C| m あたり。質量 1 kg あたり。組の両方に触れている物の中で一番重い質量を掛ける)
        double penaltyMin = 1;     // 硬さの下限(N/m)
        double penaltyMax = 1e12;  // 硬さの上限(N/m)
        double
            penaltyRatioMax = 1
                              << 20;  // 硬さの上限その 2: 組の軽い方(動く物)の M/h² × これ(整数の 6×6 の条件数を抑える)
        bool activeHessianOnly = false;  // 力が上下限に張り付いた行(離れた先読みの接触など)の k J Jᵀ を足さない
        double startPenaltyScale = 1;  // 組の硬さの下限 = これ × 組の質量 / h²(新しい接触もここから。0 なら penaltyMin)
        double jointDampingSeconds =
            0;  // つなぎ目の柔らかい行の減衰(Rayleigh の硬さに比べる形。f = k(C + μ/h (C − C0))。T-1411)
        // 柔らかい行の解き方(T-1411 の直し 3): 1 = 力 = 硬さ × C(λ なし・AVBD の論文の形)。
        // 1 未満 = 硬さ × これ を罰則に、λ を刻みをまたいで持ち、λ ← λ + ρ(C − λ/k)(釣り合いで λ = kC)。力を λ が覚える
        double jointSoftPenaltyFraction = 1;
        bool jointGeometricStiffness = true;  // つなぎ目の 2 階の項を対角で近づけて足す(AVBD の論文の安定化。T-1411)
        bool objectDirectSolve = false;       // 物の中のつなぎ目を物ごとの連立で直接解く(T-1412)
        // 物の連立は小刻みの初めの反復で 1 回だけ分解し、後の反復は右辺だけ作り直す(T-1412)。
        // 注意(T-1505・ADR-0586): 反復の間に物の左辺に入る行の硬さが増える(β)と、固めた左辺の歩みが行き過ぎる。
        // 硬さが分解した時の 2 倍を超えると反復ごとに増えて発散する(割れた欠片の場面で反復 20)。接触のある場面では
        // false にするか、objectFreezePenalty を付ける
        bool objectFactorOnce = true;
        // 物の連立を整数(int64 の固定小数点の LDLᵀ。object_fixed.h)で解く(T-1425)。Levels なら段の消す順(GPU の log の形)
        bool objectIntegerSolve = false;
        ObjectOrder objectIntegerOrder = ObjectOrder::Sequential;
        // 0 より大きければ、小刻みの初めに左辺を組み立てて前に分解した左辺と比べ、変わり(成分の差 ÷ √(対角 × 対角)の最大)が
        // これより小さければ前の分解をそのまま使う(代入だけ毎回。T-1437)
        double objectRefactorThreshold = 0;
        // 0 より大きければ、物の左辺に入る行(物の塊の接触・物のジョイントの硬い行)の硬さが、分解した時の これ 倍を超えたか、
        // 探し直しで接触の点が増えた反復で分解し直す(T-1505。固めた左辺より硬さが 2 倍を超えて増えると、固めた左辺の
        // Newton の歩みが行き過ぎて反復ごとに増え、発散する。objectFactorOnce の時だけ効く)
        double objectRefactorPenaltyRatio = 0;
        // 物の左辺に入る行(物の塊の接触・物のジョイントの硬い行)は反復の間に硬さを増やさない(λ だけ進める。T-1505 の案 B。
        // 固めた左辺がいつも今の硬さと合う。硬さは小刻みをまたいだ引き継ぎ〔下限〕のまま)
        bool objectFreezePenalty = false;
        // objectFreezePenalty の時、反復の間に止めた硬さの増え(β|C| の和)を小刻みの終わりにまとめて入れる(T-1505 の案 B2。
        // 小刻みの中では固めた左辺と合い、ティックをまたいで AVBD と同じように硬くなる)
        bool objectDeferPenalty = false;
        // 物の連立を k 反復に 1 回だけ解く(最後の反復と仕上げは必ず解く。T-1492: GPU では反復ごとの代入の待ち時間が費用を決める)
        int objectSolveEvery = 1;
        // 物の連立と、物に入っていない塊の色の解きを同じ反復の中で互いに前の反復の値で解く(Jacobi。T-1522 の案 5:
        // GPU で 2 つを重ねて走らせ、反復の待ち時間を足し算でなく大きい方にする)
        bool objectJacobi = false;
        // 反復ごとの硬さ・λ・動きを記録する(T-1505 の調べ。m_tick がこの間のティックだけ。-1 = しない)
        int traceFromTick = -1;
        int traceToTick = -1;

        // --- 接触 ---
        double collisionMargin = 0.03;  // この距離まで離れていても接触を作る(m。これに相対速度 × h を足す)
        double stickThreshold = 0.01;   // 静止摩擦で接触点を保つ、接線のずれの上限(m)
        double gapSlop = 0.001;         // 本反復で、これ(m)以下の隙間は触れているとみなす(T-0091)
        double proximityMatch = 0.02;   // 特徴の番号が合わない点は、これ(m)以内の前の点から λ を引き継ぐ(T-0091)

        // --- 反復の途中で接触を探し直す(T-0091)---
        int recollideIteration = 5;         // この反復の前に、今の推定の姿勢で接触を探し直す(-1 = しない)
        double recollideMinMotion = 0.005;  // 組の 1 刻みの動きがこれ(m)を超える時だけ
        double gravity = 9.80665;           // m/s²(−y 向き)
        double timeStep = 1.0 / 60;

        // --- スリープ(T-1461・design-objects §1.4)---
        bool sleep = false;
        double sleepSpeed = 0.02;  // 島の全部の塊の 速さ + 角速度 × 外接球の半径 がこれ(m/s)の下で
        int sleepTicks = 30;       // これだけのティック続いたら島ごとスリープする

        // --- 初めの重なり(T-1491b)---
        // ジョイントの切れていない道でつながった動く塊どうし(1 つの物の中)は接触を取らない。
        // false なら今まで通り、直接ジョイントでつながった組だけ外す
        bool skipContactsInsideObject = false;
        // AllowCurrentOverlap で許した食い込みを減らす速さ(m/s。押し出す速さは入れない)
        double overlapRecoverySpeed = 0.25;
    };

    struct LabBody {
        // --- 形と質量 ---
        Vec3 halfExtent;
        double mass = 0;    // 0 = 動かない
        Vec3 inertiaLocal;  // 主慣性モーメント(局所の軸)

        // --- 状態 ---
        Vec3 position;
        Quat rotation;
        Vec3 velocity;
        Vec3 angularVelocity;
        bool active = false;
        Vec3 externalForce;  // 重力の外の決まった力(N。場面の重り。T-1411)
        // 凸の当たり(T-1503。局所の座標。null なら halfExtent の箱。両方にある組だけ凸で当てる。箱は当たりの外接の目安に残す)
        std::shared_ptr<const ConvexCompound> convex;

        // --- スリープ(T-1461)---
        bool asleep = false;
        int quietTicks = 0;    // 速さが閾値の下で続いたティック
        int sleepIsland = -1;  // スリープした時の島の番号(島の一番小さい塊の番号)

        // --- 刻みの中 ---
        Vec3 previousVelocity;
        Vec3 startPosition;
        Quat startRotation;
        Mat3 inertiaWorld;
        Vec3 inertialLinear;   // 慣性の目標(刻みの初めからの変位)
        Vec3 inertialAngular;  // 慣性の目標(刻みの初めからの回転ベクトル)
        Vec3 deltaLinear;      // 今の変位
        Vec3 deltaAngular;     // 今の回転ベクトル
        int color = -1;

        [[nodiscard]] bool IsDynamic() const { return mass > 0; }
        [[nodiscard]] bool IsAwake() const { return IsDynamic() && active && !asleep; }  // このティックに解く塊
    };

    // 接触点 1 つの 3 行(法線・接線 2 本)
    struct ContactPoint {
        uint32_t feature = 0;
        Vec3 normal;  // A → B(点ごと。途中で探し直した点は、その姿勢の法線)
        Vec3 localA;  // A の局所座標での接触点
        Vec3 localB;
        std::array<double, 3> lambda{};
        std::array<double, 3> penalty{};
        std::array<double, 3> deferredPenalty{};  // 小刻みの終わりに足す硬さの増え(objectDeferPenalty。T-1505)
        bool stick = false;

        // --- 刻みの初めの線形化 ---
        std::array<Vec3, 3> basis{};  // 法線(A → B)・接線 2 本
        std::array<double, 3> c0{};
        std::array<Vec3, 3> angularA{};  // ∂C/∂θA
        std::array<Vec3, 3> angularB{};  // ∂C/∂θB
    };

    struct Manifold {
        int bodyA = 0;
        int bodyB = 0;
        Vec3 normal;  // A → B
        double friction = 0.5;
        double pairMass = 0;                   // 硬さの下限の尺度にする質量(組の動く物の重い方)
        double beta = 0;                       // 硬さの増え方(N/m²。組の両方に触れている物の中で一番重い質量 × βkg)
        double minPenalty = 0;                 // この組の硬さの下限(N/m)。引き継ぎで減っても、これより下げない
        double maxPenalty = 0;                 // この組の硬さの上限(N/m)
        std::array<ContactPoint, 8> points{};  // 接触の生成で 4 点まで + 途中の探し直しで 4 点まで
        int count = 0;
        double allowance = 0;  // 許した初めの食い込み(m。この深さまでは誤差 0 とみなす。T-1491b)
    };

    constexpr double HARD_STIFFNESS = std::numeric_limits<double>::infinity();

    // つなぎ目(T-1411・design-objects §3.1)。行は A の局所の軸 e0〜e2 に沿って 6 本:
    // 0〜2 = 留める点のずれ(e0 が引き・押し、e1・e2 がずれ)/ 3〜5 = 回りの差(e3 がねじれ、e4・e5 が曲げ)。
    // 硬さが有限の行は弾性(力 = 硬さ × (1 − 傷み)² × C、λ なし。AVBD の有限の硬さの行・VBD の弾性と同じ)。
    // 硬さが無限の行は接触と同じ拡張ラグランジュ(λ あり・硬さを増やす)。硬さ 0 の行は無い(ピンの回りなど)。
    struct Joint {
        int bodyA = 0;
        int bodyB = 0;
        Vec3 localA;                        // 留める点(A の局所)
        Vec3 localB;                        // 留める点(B の局所)
        Quat restRelative;                  // 休む時の conj(qA) × qB(AddJoint が入れる)
        std::array<double, 6> stiffness{};  // 健全な時の硬さ(N/m・N·m/rad)

        // --- 強さと傷み(design-objects §3.1)---
        double area = 0;               // 断面積(m²)
        double sectionModulus = 0;     // 曲げの断面係数(m³)
        double strength = 0;           // 強さ(Pa)。0 = 切れない
        double strengthScale = 1;      // 外から下げる割合(燃える代わり。場面 D)
        double damageThreshold = 0.5;  // 傷み始めの力の比 θ
        double damageRate = 1;         // 傷みの速さ(1/s。力の比が θ を 1 超えた時の 1 秒の傷み)
        double damage = 0;             // 0〜1
        double loadRatio = 0;          // 最後の力の比(力 ÷ 今の強さ)
        bool broken = false;
        // 物の境(T-1444 ①): 動く塊どうしでも物をまとめない。両側の物の直接の解きに、相手の今の推定で対角だけ入る(物どうしは AVBD の反復)
        bool objectBoundary = false;

        // --- 刻みの中 ---
        std::array<double, 6> lambda{};
        std::array<double, 6> penalty{};
        std::array<double, 6> deferredPenalty{};  // 小刻みの終わりに足す硬さの増え(objectDeferPenalty。T-1505)
        std::array<double, 6> c0{};               // 刻みの初めの値(硬い行の誤差を α で弱める元)
        std::array<double, 6> force{};            // 最後の力(N・N·m)
        double minPenalty = 0;                    // 硬い行の硬さの下限と上限(接触と同じ決め方)
        double maxPenalty = 0;
        double beta = 0;

        [[nodiscard]] double EffectiveStiffness(int row) const { return stiffness[row] * (1 - damage) * (1 - damage); }
        [[nodiscard]] static bool IsHard(double value) { return value == HARD_STIFFNESS; }
    };

    // つなぎ目の 6 行の今の値と向き(今の姿勢で毎回求める。AVBD のつなぎ目と同じく線形化しない)
    struct JointRows {
        std::array<double, 6> value{};
        std::array<Vec3, 6> direction{};  // ずれの行: 線の向き(B の線の ∂C/∂xB)/ 回りの行: 回りの軸
        std::array<Vec3, 6> angularA{};   // ∂C/∂θA
        std::array<Vec3, 6> angularB{};   // ∂C/∂θB
        double armA = 0;                  // 留める点までの腕の長さ(m。2 階の項の大きさ)
        double armB = 0;
    };

    struct StepStats {
        double maxPenetration = 0;        // 刻みの初めの接触の最大の食い込み(m)
        double maxExcessPenetration = 0;  // 許した初めの食い込みを超えた分の最大(m。T-1491b)
        double maxSpeed = 0;              // 刻みの終わりの最大の速さ(m/s、重心の速さ + 角速度 × 外接球の半径)
        double energy = 0;                // 運動 + 重力の位置エネルギー(J)
        int contactCount = 0;
        int colorCount = 0;

        // --- 一番深い接触(調べる用)---
        int deepestBodyA = -1;
        int deepestBodyB = -1;
        uint32_t deepestFeature = 0;
        bool deepestIsNew = false;   // 前の刻みにこの組の接触が無かった
        double deepestApproach = 0;  // 法線の向きの近づく速さ(m/s、正なら近づく)

        // --- 物ごとの直接の解き(T-1412)---
        int objectCount = 0;                 // 塊 2 つ以上の物の数
        int largestObject = 0;               // 一番大きな物の塊の数
        int fillBlocks = 0;                  // 分解で増えた 6×6 の塊の数(木・列なら 0)
        double objectSolveMicroseconds = 0;  // 物の連立の組み立てと解きの時間(この刻みの合計)

        // --- 一番大きな速度の飛び(重力のぶんを除く。調べる用)---
        int kickBody = -1;
        double kick = 0;  // m/s(重心の速さ + 角速度 × 外接球の半径の変化)

        // --- スリープ(T-1461)---
        int awakeBodies = 0;     // このティックに解いた塊の数(0 なら解きの全部を飛ばした)
        int sleepingBodies = 0;  // ティックの終わりにスリープしている塊の数
        int wokenBodies = 0;     // このティックの頭にウェイクした塊の数
        int fellAsleep = 0;      // このティックの終わりにスリープした塊の数
    };

    // つなぎ目の 1 行が 2 つの物に足す項(J f と k J Jᵀ と 2 階の項の対角)
    struct JointRowTerm {
        double force = 0;
        double hessianScale = 0;
        Vec6 jacobianA{};
        Vec6 jacobianB{};
        double geometricA = 0;  // 回りの対角に足す 2 階の項の近似
        double geometricB = 0;
    };

    // 物(つなぎ目でつながった動く塊のまとまり。T-1412)。bodies は消す順(最小の次数の順)に並べる
    struct ObjectSystem {
        double mass = 0;  // 塊の質量の和(つなぎ目の硬い行の硬さの尺度。物の全部が支えに掛かるので)
        std::vector<int> bodies;
        std::vector<int> joints;       // 物の中のつなぎ目(両方がこの物の塊)
        std::vector<int> outerJoints;  // 物の塊と動かない物のつなぎ目(片方の対角だけ)

        // --- 分解(objectFactorOnce の時は小刻みの間持つ)---
        std::vector<Mat6> factorDiagonal;                            // L_kk
        std::vector<std::vector<std::pair<int, Mat6>>> factorLower;  // 列 k の下の L_jk(j > k)
        std::shared_ptr<ObjectPlan> fixedPlan;                       // 整数の解き(T-1425)
        std::shared_ptr<FixedObject> fixed;
        std::vector<Mat6> matrixDiagonal;  // 前に分解した時の左辺(T-1437 の比べ)
        std::vector<std::vector<std::pair<int, Mat6>>> matrixLower;
        std::vector<double> factoredPenalty;  // 分解した時の、左辺に入る行の硬さ(T-1505。CollectObjectPenalties の順)
    };

    // 物の連立の分解と解きの回数(T-1437。分解を変わった時だけにした時の割合を見る)
    struct ObjectFactorCounter {
        long long factors = 0;
        long long solves = 0;
    };

    ObjectFactorCounter& GetObjectFactorCounter();

    // 物の連立を 1 つ写し取る(T-1425 の GPU の測りの入力)。wanted の間に分解する最初の解きで、組み立てた左辺・右辺・double の解を写す
    struct ObjectCapture {
        bool wanted = false;
        bool captured = false;
        ObjectMatrix matrix;
        std::vector<Vec6> rhs;
        std::vector<Vec6> solution;
    };

    void SetObjectCapture(ObjectCapture* capture);

    class AvbdSolver {
    public:
        AvbdSolver(const sim::PhysicsScene& scene, const SolverParameters& parameters);

        void Step();

        [[nodiscard]] const std::vector<LabBody>& Bodies() const { return m_bodies; }
        [[nodiscard]] const StepStats& Stats() const { return m_stats; }
        [[nodiscard]] uint64_t Tick() const { return m_tick; }
        [[nodiscard]] const std::map<std::pair<int, int>, Manifold>& Manifolds() const { return m_manifolds; }

        // --- つなぎ目(T-1411)---
        int AddJoint(Joint joint);  // 休む時の回りの差を今の姿勢から入れる
        [[nodiscard]] std::vector<Joint>& Joints() { return m_joints; }
        [[nodiscard]] const std::vector<Joint>& Joints() const { return m_joints; }
        void SetExternalForce(int body, Vec3 force) { m_bodies[body].externalForce = force; }
        // 場面を作る時に速さを入れる(T-1491: 割れた欠片は元の物の剛体の動きを引き継ぐ)
        void SetVelocity(int body, Vec3 velocity, Vec3 angularVelocity) {
            m_bodies[body].velocity = velocity;
            m_bodies[body].angularVelocity = angularVelocity;
        }
        // 凸の当たりを入れる(T-1503。局所の座標。両方に凸がある組だけ凸で当てる)
        void SetConvexShape(int body, std::shared_ptr<const ConvexCompound> shape) {
            m_bodies[body].convex = std::move(shape);
        }

        // --- スリープ(T-1461)---
        // 押す命令: 次の Step の頭で塊の島をウェイクさせ、速さを足す(m/s)
        void Push(int body, Vec3 deltaVelocity) { m_pushes.push_back({body, deltaVelocity}); }

        // --- 初めの重なり(T-1491b)---
        // 今の姿勢で重なっている組(ジョイントでつながっていない組)の深さを「許した食い込み」として持つ。
        // 接触はその深さまでを誤差 0 とみなし(押し出さない)、許した分は overlapRecoverySpeed で減らす。割れた欠片を置いた直後に呼ぶ。
        // 戻り値は許した組の数
        int AllowCurrentOverlap();
        // スリープした塊を含む接触(ウェイクした時の λ と硬さの引き継ぎに使う)
        [[nodiscard]] const std::map<std::pair<int, int>, Manifold>& SleepingManifolds() const {
            return m_sleepingManifolds;
        }

    private:
        void Substep();
        void UpdateActivity();
        void UpdateContacts();
        void MatchByProximity(const LabBody& bodyA, const Manifold& old, Manifold& manifold) const;
        // --- 初めの重なりと物の中の接触(T-1491b)---
        double UpdateAllowance(std::pair<int, int> pair, double h);
        void UpdateJointGroups();                             // 切れていないジョイントでつながった動く塊の組
        [[nodiscard]] bool SkipsContact(int a, int b) const;  // 直接つながった組・同じ物の中の組
        void UpdateBetas();
        void RecollideMidStep();
        void LinearizePoint(const Manifold& manifold, ContactPoint& point) const;
        void WarmStart();
        void InitializeBodies();
        void Linearize();
        void ColorBodies();
        void SolveBody(int index, double alpha);
        void AddBodyTerms(int index, double alpha, Mat6& lhs, Vec6& rhs) const;  // 慣性と接触の項
        void UpdateDuals(double alpha);
        void Finish();

        // --- 反復ごとの記録(T-1505)---
        struct IterationTrace {
            std::vector<double> contactPenalty;  // 小刻みの初め(分解した時)の接触の行の硬さ(組の順・点の順・行の順)
            std::vector<int> contactCount;       // 組ごとの点の数(探し直しで増えた点を見分ける)
            std::vector<double> jointPenalty;    // 小刻みの初めのジョイントの行の硬さ
            std::vector<Vec3> delta;             // 前の反復の終わりの Δ(位置)
        };
        [[nodiscard]] bool Tracing() const;
        void BeginTrace(IterationTrace& trace) const;
        void TraceIteration(int iteration, IterationTrace& trace) const;
        void ApplyDeferredPenalty();  // objectDeferPenalty: 小刻みの終わりに止めた硬さの増えを入れる

        // --- つなぎ目(T-1411)---
        void WarmStartJoints();
        void LinearizeJoints();
        void AddJointTerms(int index, double alpha, Mat6& lhs, Vec6& rhs) const;
        void UpdateJointDuals(double alpha);
        void MeasureJointForces();
        void UpdateJointDamage();
        [[nodiscard]] JointRows EvaluateJoint(const Joint& joint, bool atStart) const;
        [[nodiscard]] static double LoadRatio(const Joint& joint);  // 力 ÷ 今の強さ(覚えた力でも使う。T-1461)
        [[nodiscard]] JointRowTerm EvaluateJointRow(const Joint& joint, const JointRows& rows, int row,
                                                    double alpha) const;

        // --- 物ごとの直接の解き(T-1412・avbd_objects.cpp)---
        void BuildObjects();
        void SolveObject(ObjectSystem& object, double alpha, bool refactor);
        void CollectObjectPenalties(const ObjectSystem& object, std::vector<double>& penalties) const;
        [[nodiscard]] bool ObjectStiffnessGrew(const ObjectSystem& object) const;  // T-1505
        [[nodiscard]] bool InObject(int body) const {
            return (size_t)body < m_bodyObject.size() && m_bodyObject[body] >= 0;
        }
        [[nodiscard]] static double RowValue(const Joint& joint, const JointRows& rows, int row, double alpha);
        [[nodiscard]] bool IsJoined(int a, int b) const;
        [[nodiscard]] bool SoftRowsKeepForce() const { return m_parameters.jointSoftPenaltyFraction < 1; }

        // --- スリープ(T-1461・avbd_sleep.cpp)---
        void WakeAtHead();   // ティックの頭: 支えが消えた・押された・ジョイントの力・触れた でウェイク
        void UpdateSleep();  // ティックの終わり: 島を作り、静かな島をスリープさせる
        void WakeIsland(int island);
        [[nodiscard]] bool WouldTouch(int a, int b) const;  // 接触を作る時と同じ選別
        [[nodiscard]] bool JointAsleep(const Joint& joint) const;

        [[nodiscard]] double SubstepTime() const;
        [[nodiscard]] BoxShape ShapeOf(const LabBody& body) const;
        // 組の当たり: 両方に凸の形があれば凸どうし(T-1503)、無ければ箱どうし。pose は姿勢(中心と回り)だけ使う
        [[nodiscard]] bool CollidePair(const LabBody& a, const BoxShape& poseA, const LabBody& b, const BoxShape& poseB,
                                       double margin, ContactGeometry& geometry) const;
        [[nodiscard]] double ConstraintValue(const Manifold& manifold, const ContactPoint& point, int row,
                                             double alpha) const;

        sim::PhysicsScene m_scene;
        SolverParameters m_parameters;
        std::vector<LabBody> m_bodies;
        std::map<std::pair<int, int>, Manifold> m_manifolds;
        std::map<std::pair<int, int>, Manifold> m_sleepingManifolds;  // スリープした塊の接触(解かない。ウェイクで戻す)
        std::vector<int> m_jointGroup;                                // 塊ごとの物の代表(T-1491b)
        std::map<std::pair<int, int>, double> m_overlapAllowance;     // 組ごとの許した初めの食い込み(m。T-1491b)
        std::vector<std::pair<int, Vec3>> m_pushes;                   // 次のティックの頭の押す命令
        std::vector<char> m_wasActive;                                // 前のティックの active(消えた支えを見る)
        std::vector<std::vector<std::pair<Manifold*, bool>>> m_bodyManifolds;  // 物ごとの接触(true = 物が A)
        std::vector<Joint> m_joints;
        std::vector<std::vector<int>> m_bodyJoints;  // 物ごとの切れていないつなぎ目
        std::vector<ObjectSystem> m_objects;         // 塊 2 つ以上の物(T-1412)
        std::vector<int> m_bodyObject;               // 塊ごとの物の番号(-1 = 物に入っていない)
        std::vector<int> m_bodyPosition;             // 塊ごとの、物の中の消す順の位置
        // 物を作った時のつなぎ目の切れ・塊の動き(変わらなければ作り直さない)
        std::vector<char> m_objectsKey;
        int m_colorCount = 0;
        uint64_t m_tick = 0;
        StepStats m_stats;
    };

    [[nodiscard]] double MechanicalEnergy(const LabBody& body, double gravity);

}  // namespace bicameral::lab
