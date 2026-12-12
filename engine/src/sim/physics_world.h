// physics_world.h — 整数の AVBD(08 §2。T-0016 研究 R-PHYS-1)の CPU の世界。GPU(T-0090、shaders/sim/physics_step.hlsl)のリファレンス。
// 物ごと・組ごと・接触点ごとの手順と構造体は shaders/common/physics_step.hlsli(GPU と共通)にあり、ここは呼ぶ順番
// (活性 → 接触の生成と引き継ぎ → β → 硬さの引き継ぎ → 物の初期化 → 線形化 → 彩色 → 反復(途中で接触の探し直し)→ 速度 → 位置の仕上げ)と、
// 刻みをまたいで残す接触(組ごと)を持つ。組は std::map で (小さい番号, 大きい番号) の順に持つ(GPU は持ち主の物の枠。順番に依存しない理由は physics_step.hlsli)。
//
// データの流れ: PhysicsScene(整数の場面)→ PhysicsWorld → Step() を繰り返す → Bodies()・Stats()・StateHash()
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/physics_heat.hlsli"
#include "common/physics_push.hlsli"
#include "common/physics_step.hlsli"
#include "sim/physics_convex.h"
#include "sim/physics_object.h"
#include "sim/physics_scene.h"

namespace bicameral::sim {

    using PhysicsBody = physics::PxBody;
    using PhysicsContactPoint = physics::PxContactPoint;
    using PhysicsManifold = physics::PxManifold;
    using PhysicsJoint = physics::PxJoint;

    // HLSL の構造化バッファと同じ並び(physics_step.hlsli の約束。変えたら GPU のテストも確かめる)
    static_assert(sizeof(PhysicsBody) == 472);
    static_assert(sizeof(PhysicsContactPoint) == 560);  // 行 5 本(転がり 2 本。T-1555)
    static_assert(sizeof(PhysicsManifold) == 4552);
    static_assert(sizeof(physics::PxParameters) == 104);
    static_assert(sizeof(PhysicsJoint) == 888);  // 行 6 本 + 初めの誤差 6 つ(T-1556)+ 強さ・傷み・最後の力(T-1570)
    static_assert(SCENE_JOINT_HARD == physics::PX_JOINT_HARD);
    static_assert(sizeof(physics::PxHeatEntry) == 40);
    static_assert(sizeof(physics::PxHeatLedger) == 32);
    // 標準の重力の換算は前の定数 PX_GRAVITY と同じ値(ADR-0171。世界のハッシュを変えない。9806650 µm/s² は換算を確かめる値で、
    // 世界の値は標準パッケージ earth_environment が渡す。T-0373)
    static_assert(fx::PxGravityFromMicrometers(9806650) == 10283018);

    // 場面の 1 つの物から、刻みを始める前の物を作る
    [[nodiscard]] PhysicsBody MakePhysicsBody(const PhysicsSceneBody& source, int64_t rate);

    // ジョイントの 3 つの強さ(PxJoint の breakForce・breakShear・breakTorque と同じ単位: 2^-16 N・2^-16 N・2^-16 N·m)
    struct PhysicsJointStrength {
        int64_t force = 0;
        int64_t shear = 0;
        int64_t torque = 0;
    };

    // 場面のジョイントの強さを決める(T-1621・D-761・ADR-0636)。直接の値(break*)をそのまま使うか、材料の強さ × 断面を計算する。
    // 材料から出した値が 0 に切れた向きは 1(いちばん弱い)にする(0 は「切れない」の意味なので)。
    // 書き間違い(負・欠け・両方の書き方・int64 に収まらない)は、どの欄が悪いかの文を返す
    [[nodiscard]] std::expected<PhysicsJointStrength, std::string> ResolveJointStrength(
        const PhysicsSceneJoint& source);

    // 場面の 1 つのジョイントから、刻みを始める前のジョイントを作る(bodies は MakePhysicsBody で作った物。休む時の向きの差を入れる)。
    // 強さの書き間違いは std::invalid_argument(ResolveJointStrength の文)で止める(CPU の世界も GPU の Create も同じ所を通る)
    [[nodiscard]] PhysicsJoint MakePhysicsJoint(const PhysicsSceneJoint& source, std::span<const PhysicsBody> bodies);

    // 丸めた凸の当たり(T-1586・T-1591): 凸の物があれば、全部の物の凸包を pool に足し(箱は丸めの無い凸包)、物 → 凸包の番号を返す。
    // 凸の物には convexHull(番号 + 1)と凸包の外接球を書く。凸の物が無ければ何もせず空(箱だけの場面は前の版とビット一致)。
    // CPU の PhysicsWorld と GPU の GpuPhysics が同じ番号を使うように 1 か所で
    [[nodiscard]] std::vector<uint32_t> AttachConvexHulls(const PhysicsScene& scene, std::span<PhysicsBody> bodies,
                                                          PhysicsConvexPool& pool);

    // 刻みごとの量と、値の幅の記録(研究 R-PHYS-1: 各量の最大のビット数)
    struct PhysicsStepStats {
        int64_t maxPenetration = 0;  // 刻みの初めの接触の最大の食い込み(2^-20 m)
        uint32_t contactCount = 0;
        uint32_t colorCount = 0;
        uint32_t colorRounds = 0;    // 彩色の回数(GPU の回数の上限を決める材料)
        uint32_t solveFailures = 0;  // 6×6 の分解で対角が 0 以下になった回数

        // --- 物の連立(T-1555 本 4)---
        uint32_t objectCount = 0;    // 物(2 塊以上)の数
        uint32_t largestObject = 0;  // 一番大きい物の塊の数
        uint32_t objectLevels = 0;   // 段の数の最大(GPU の代入の段の鎖)
        uint32_t objectFactors = 0;  // 分解の回数((B2) は物ごとに小刻みに 1 回)
        uint32_t objectSolves = 0;   // 代入の回数

        // --- 最大のビット数(符号を除く)---
        uint32_t solveBits = 0;    // 6×6 の途中の解(Q62)
        uint32_t lhsBits = 0;      // H の要素
        uint32_t rhsBits = 0;      // 勾配
        uint32_t penaltyBits = 0;  // 硬さ
        uint32_t lambdaBits = 0;   // λ
        uint32_t deltaBits = 0;    // 変位・回転(2^-32)
    };

    // 物理の散逸の帳簿(T-0519。単位 2^-10 µJ = physics::PX_ENERGY_FRACTION_BITS)。物の一覧から数えるので、
    // CPU の世界(Bodies())にも GPU の読み戻し(GpuPhysics::ReadBodies())にも使える(整数の和なので順番に依存しない)
    struct PhysicsEnergyLedger {
        int64_t mechanicalEnergy = 0;  // 世界にいる動く物の力学的エネルギーの和(各物が直近の小刻みの終わりに数えた値)
        int64_t dissipatedEnergy =
            0;  // 失った力学的エネルギーの累計の和(消えた物の分も含む)。世界へ返すのは PhysicsWorld::HeatEntries(T-0542)
    };

    [[nodiscard]] PhysicsEnergyLedger SumPhysicsEnergy(std::span<const PhysicsBody> bodies);

    class PhysicsWorld {
    public:
        PhysicsWorld(const PhysicsScene& scene, const physics::PxParameters& parameters);

        void Step();

        // 光線(原点 2^-20 m・向き Q1.30 の長さ 1)で押す(T-0098。common/physics_push.hlsli)。刻みと刻みの間に呼ぶ。
        // 押した物の番号(動く物に当たらなければ UINT32_MAX)
        uint32_t Push(const physics::PxVec3& origin, const physics::PxVec3& direction,
                      uint32_t impulseMillinewtonSeconds);

        // 次の Step から重力を替える(2^-20 m/s²。環境の値のホットリロード。GpuPhysics::SetGravity と同じ。T-0444)。刻みと刻みの間に呼ぶ
        void SetGravity(int64_t gravity) { m_parameters.gravity = gravity; }

        [[nodiscard]] const std::vector<PhysicsBody>& Bodies() const { return m_bodies; }
        [[nodiscard]] const PhysicsStepStats& Stats() const { return m_stats; }
        [[nodiscard]] const std::map<std::pair<uint32_t, uint32_t>, PhysicsManifold>& Manifolds() const {
            return m_manifolds;
        }
        [[nodiscard]] const std::vector<PhysicsJoint>& Joints() const { return m_joints; }
        [[nodiscard]] const std::vector<PhysicsObjectHeader>& Objects() const { return m_objectHeaders; }
        [[nodiscard]] uint64_t Tick() const { return m_tick; }

        // 直近の Step の熱の入口(接触点ごと・小刻みごと。milliJoules が世界へ返す熱。T-0542・common/physics_heat.hlsli)。
        // 世界(仮の世界 ProbeSim)は次の刻みの初めに、入口の位置のセルへ足す(ProbeReference::Advance の heat)
        [[nodiscard]] const std::vector<physics::PxHeatEntry>& HeatEntries() const { return m_heatEntries; }

        // 熱の帳簿(Σ dissipatedEnergy = PX_HEAT_UNITS_PER_MILLIJOULE × returnedMilliJoules + remainder がいつも成り立つ)
        [[nodiscard]] const physics::PxHeatLedger& HeatLedger() const { return m_heatLedger; }

        // 全部の物の位置・向き・速度のハッシュ(2 回の実行の一致・GPU との一致に使う)
        [[nodiscard]] uint64_t StateHash() const;

    private:
        void Substep();
        void UpdateActivity();
        void UpdateContacts();
        void UpdateBetas();
        void WarmStart();
        void InitializeBodies();
        void Linearize();
        void PrepareJoints();
        [[nodiscard]] bool IsJoined(uint32_t a, uint32_t b) const;
        [[nodiscard]] bool IsJointLive(const PhysicsJoint& joint) const;
        void ColorBodies();
        [[nodiscard]] std::vector<std::vector<uint32_t>> DynamicNeighbors() const;
        [[nodiscard]] std::vector<int32_t> PeelBodies(const std::vector<std::vector<uint32_t>>& neighbors) const;
        [[nodiscard]] std::vector<uint32_t> ChooseLocalMaxima(const std::vector<std::vector<uint32_t>>& neighbors,
                                                              const std::vector<int32_t>& peelRounds) const;
        void AssignSmallestColor(uint32_t index, const std::vector<uint32_t>& neighbors);
        void RecollideMidStep();
        [[nodiscard]] bool UsesConvex(uint32_t a, uint32_t b) const;
        void SolveColor(int32_t color, int64_t alphaQ16);
        void SolveBody(uint32_t index, int64_t alphaQ16);
        [[nodiscard]] physics::PxBodySystem BuildBodySystem(uint32_t index, int64_t alphaQ16) const;
        void RecordDeltaBits(const PhysicsBody& body);

        // --- 物の連立(T-1555 本 4・ADR-0591 の (B2)・ADR-0605 決定 4)---
        [[nodiscard]] bool IsMoving(uint32_t index) const;
        [[nodiscard]] bool InObject(uint32_t index) const;
        void BuildObjects();
        void AddObject(const std::vector<uint32_t>& members);
        void SolveObjects(int64_t alphaQ16, bool refactor);
        void SolveObject(uint32_t objectIndex, int64_t alphaQ16, bool refactor);
        [[nodiscard]] PhysicsObjectMatrix::OffDiagonal JointBlock(const PhysicsJoint& joint, int32_t localA,
                                                                  int32_t localB) const;
        void FreezeObjectPenalties();
        void DeferObjectPenalties();
        void ApplyDeferredPenalty();
        void RecordSystemBits(const physics::PxBodySystem& system);
        void UpdateDuals(int64_t alphaQ16);
        void RecordPointBits(const PhysicsContactPoint& point);
        void RecordRowBits(const physics::PxRow& row);
        void UpdateJointDamage();
        void UpdateVelocities();
        void Finish();
        void CollectHeatEntries();
        void ReturnHeat();

        PhysicsScene m_scene;
        // --- 丸めた凸の当たり(T-1586)。凸の物があれば、全部の物に凸包を持つ(箱は丸めの無い凸包。凸と箱の組を凸の式で当てる)---
        PhysicsConvexPool m_convexPool;
        std::vector<uint32_t> m_bodyHull;  // 物 → 凸包の池の番号(凸の物が無ければ空)
        physics::PxParameters m_parameters;
        int64_t m_rate = 0;  // 1 秒あたりの小刻みの数
        std::vector<PhysicsBody> m_bodies;
        std::map<std::pair<uint32_t, uint32_t>, PhysicsManifold> m_manifolds;
        std::vector<std::vector<std::pair<const PhysicsManifold*, bool>>>
            m_bodyManifolds;                 // 物ごとの接触(true = 物が A)
        std::vector<PhysicsJoint> m_joints;  // T-1556
        std::vector<std::vector<std::pair<uint32_t, bool>>>
            m_bodyJoints;  // 物ごとのジョイント(番号, true = 物が A)。切れたジョイントも残し、読む側が飛ばす

        // --- 物の表(gaps D-3)と作業の語の一時の池。物は塊・ジョイントの印が変わった時だけ作り直す ---
        std::vector<PhysicsObjectHeader> m_objectHeaders;
        std::vector<PhysicsObjectPlan> m_objectPlans;
        std::vector<uint32_t> m_objectBodies;       // 物ごとの塊(番号の順。header.firstBody から)
        std::vector<uint32_t> m_objectJoints;       // 物の中のジョイント
        std::vector<uint32_t> m_objectOuterJoints;  // 外のジョイント(片側だけ物)
        std::vector<uint32_t> m_objectSchedule;     // 段取りの池(GPU の本 5 が読む並び)
        std::vector<int64_t> m_objectWords;         // 作業の語の池(ウェイク中の物だけ)
        std::vector<int32_t> m_bodyObject;          // 塊 → 物(-1 = 物に入っていない)
        std::vector<int32_t> m_bodyLocal;           // 塊 → 物の中の番号
        std::vector<uint8_t> m_objectsKey;          // 物を作った時の印(切れ・動く塊)
        // (B2): 物の左辺に入る行の硬さは反復の間に増やさず、増えを小刻みの終わりにまとめて入れる
        std::map<std::pair<uint32_t, uint32_t>,
                 std::array<int64_t, physics::PX_MANIFOLD_POINTS * physics::PX_POINT_ROWS>>
            m_deferredContactPenalty;
        std::vector<std::array<int64_t, physics::PX_JOINT_ROWS>> m_deferredJointPenalty;
        std::map<std::pair<uint32_t, uint32_t>,
                 std::array<int64_t, physics::PX_MANIFOLD_POINTS * physics::PX_POINT_ROWS>>
            m_frozenContactPenalty;  // UpdateDuals の間だけ預ける今の硬さ
        std::vector<std::array<int64_t, physics::PX_JOINT_ROWS>> m_frozenJointPenalty;
        int32_t m_colorCount = 0;
        uint64_t m_tick = 0;
        PhysicsStepStats m_stats;
        std::vector<physics::PxHeatEntry> m_heatEntries;  // 直近の Step の熱の入口(重みが 0 の点は積まない)
        physics::PxHeatLedger m_heatLedger{};
    };

}  // namespace bicameral::sim
