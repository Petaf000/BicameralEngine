// physics_scene.h — 物理の原理の確認(T-0016、08 §6 の場面 A・C の小さい版)に使う場面の定義。
// 値はすべて整数(04 §2 の単位)で決め、浮動小数点の試作(tools/physics_lab)と整数のソルバーの両方が同じ場面を読む。
// 試験用の場面で、ゲームの中身ではない(D-006)。
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "sim/world_layout.h"

namespace bicameral::sim {

    // 丸めた凸の当たりの形(T-1586・D-748): 格子の点(ボクセルの中心)の凸包を、丸めの半径の球で掃いた形。
    // 局所の点 = latticeOrigin + 格子 × latticeStep(物の中心からの相対。2^-20 m)。凸包の頂点は 32 まで(physics_convex.h)
    struct PhysicsSceneConvex {
        std::vector<std::array<int32_t, 3>> lattice;
        int64_t latticeStep = 0;                 // 格子の 1 つ(2^-20 m。ボクセルの大きさ)
        std::array<int64_t, 3> latticeOrigin{};  // 格子 (0, 0, 0) の局所の位置(2^-20 m)
        int64_t rounding = 0;                    // 丸めの半径(2^-20 m。ボクセルの半分が既定の案 = T-1503 の roundedpc)
    };

    // 物の 1 つ。形は直方体(T-0016 の範囲。ボクセルの物は T-0043)。convex を指せば当たりは丸めた凸
    // (質量と慣性は今は halfExtent の箱のまま = 仮。割れの道具〔T-1492〕が凸の体積から作る)
    struct PhysicsSceneBody {
        // --- 形 ---
        std::array<int64_t, 3> halfExtent{};  // 半分の辺(2^-20 m)

        // --- 質量(0 = 動かない物: 地面・壁)---
        uint64_t massMilligrams = 0;

        // --- 初めの状態 ---
        std::array<int64_t, 3> position{};                  // 重心(2^-20 m、y が上)
        std::array<int32_t, 4> rotation{0, 0, 0, 1 << 30};  // 四元数 (x, y, z, w)、Q1.30
        std::array<int64_t, 3> velocity{};                  // 初めの速さ(2^-20 m/s。割れた直後の欠片の場面。T-1592)
        std::array<int64_t, 3> angularVelocity{};           // 初めの回る速さ(2^-20 rad/s)

        // --- 現れる・消える刻み(0 = 初めから / UINT64_MAX = 消えない)---
        uint64_t spawnTick = 0;
        uint64_t removeTick = UINT64_MAX;

        // --- 材料の値(T-1555・D-740)---
        uint32_t rollingResistanceQ16 =
            0;  // 転がりの抵抗の係数(Q16.16。0 = 抵抗しない。丸めた凸の当たりの点だけに効く。D-748)

        // --- 当たりの形(T-1586)---
        int32_t convex = -1;  // PhysicsScene::convexShapes の番号(-1 = 箱)
    };

    // ジョイントの行の硬さの「硬い」(physics::PX_JOINT_HARD と同じ値。physics_world.h の static_assert)
    constexpr int64_t SCENE_JOINT_HARD = -1;

    // ジョイントの強さの 2 つ目の書き方(T-1621・D-761・ADR-0636): 材料の強さ(Pa)と断面を書き、エンジンが載せる時に
    // 引き = σ × A・ずれ = τ × A(τ を書かなければ σ ÷ 2)・曲げ = σ × S を計算する(整数。端は 0 の方へ切る)。
    // strengthPa と sectionArea を書いたら使う形。全部 0 = 使わない。書き間違い(負・欠け・直接の値と両方)は MakePhysicsJoint が止める
    struct PhysicsSceneJointMaterial {
        int64_t strengthPa = 0;       // 引き・押しの強さ σ(Pa)
        int64_t shearStrengthPa = 0;  // ずれの強さ τ(Pa。0 = σ ÷ 2)
        int64_t sectionArea = 0;      // 断面積 A(2^-40 m²)
        int64_t
            sectionModulus = 0;  // 曲げの断面係数 S = I ÷ c(2^-48 m³。曲げは y・z の回りで 1 つの値なので弱い軸の値)
    };

    // 断面積と断面係数(PhysicsSceneJointMaterial の sectionArea・sectionModulus と同じ単位)
    struct PhysicsJointSection {
        int64_t area = 0;     // 2^-40 m²
        int64_t modulus = 0;  // 2^-48 m³
    };

    // 幅 × 高さ(2^-20 m)の長方形の断面。A = b × h、S は弱い軸の値 = b × h × min(b, h) ÷ 6(端は 0 の方へ切る)
    [[nodiscard]] PhysicsJointSection MakeRectangleJointSection(int64_t width, int64_t height);

    // ジョイント 1 つ(T-1556・ADR-0605・ADR-0609)。2 つの物の留める点をつなぐ。休む時の向きの差は場面の初めの向きから
    struct PhysicsSceneJoint {
        uint32_t bodyA = 0;
        uint32_t bodyB = 0;
        std::array<int64_t, 3> localA{};  // A の局所座標の留める点(2^-20 m)
        std::array<int64_t, 3> localB{};
        // 行の硬さ(0〜2 = 留める点のずれ・A の x/y/z。3〜5 = 回りの差・A の x/y/z の回り)。
        // 0 = 自由 / SCENE_JOINT_HARD = 硬い / 正 = 有限の硬さ(位置は 2^-8 N/m、回りは 2^-8 N·m/rad)
        std::array<int64_t, 6> stiffness{};

        // --- 強さと傷み(T-1570。0 の強さはその向きでは切れない。全部 0 = 切れない)---
        // 強さは 2 つの書き方のどちらか一方(D-761・ADR-0636): 断面を掛けた値を直接書く(break*)か、材料と断面を書く(material)
        int64_t breakForce = 0;                  // 引き・押しの強さ(A の x の向きの力。2^-16 N)
        int64_t breakShear = 0;                  // ずれの強さ(A の y・z の向きの力の大きさ。2^-16 N)
        int64_t breakTorque = 0;                 // 曲げの強さ(A の y・z の回りの回る力の大きさ。2^-16 N·m)
        PhysicsSceneJointMaterial material;      // 材料の強さと断面(T-1621)
        uint32_t damageThresholdQ16 = 1u << 15;  // 傷み始めの力の比 θ(既定 0.5)
        uint32_t damageRateQ16 = 1u << 16;       // 傷みの速さ(1/s。既定 1: 力の比が θ を 1 超えると 1 秒で切れる)
    };

    struct PhysicsScene {
        std::string name;
        std::vector<PhysicsSceneBody> bodies;
        std::vector<PhysicsSceneJoint> joints;         // T-1556(無ければ前の版と同じ)
        std::vector<PhysicsSceneConvex> convexShapes;  // T-1586(物の convex が指す。今は CPU の手本だけ)

        uint64_t tickCount = 0;
        uint32_t frictionQ16 = 1u << 15;  // 摩擦係数(Q16.16。全部の組で同じ)

        // 物の連立(T-1555 本 4・ADR-0591 の (B2)): 切れていないジョイントでつながった動く塊を物にまとめ、物ごとの直接の解きで解く。
        // 今は CPU の手本だけ(GPU は本 5)なので既定は false(= 前の版と同じ)
        bool objectDirectSolve = false;
    };

    // 場面 A: 1 m の立方体 10 段(各 500 kg)を地面に積む。60 s
    [[nodiscard]] PhysicsScene MakeStackScene();

    // 表の世界の組み立ての物(パッケージの world_bodies。T-0398・ADR-0172)の場面。60 s。物が無ければ空の場面。
    // 長さ(mm)は 2^-20 m に、質量(g)は mg に直す(割り切れない端は 0 の方へ切る)。向きは回さない。
    // サンプルの世界(data/packages/combustion_test/world_bodies.luau)は仮の世界の積み木(T-0098): 地面と 1 m の立方体 10 段
    [[nodiscard]] PhysicsScene MakeLayoutPhysicsScene(const WorldLayout& layout);

    // 質量比: 1 kg の箱の上に 100 kg の箱。10 s
    [[nodiscard]] PhysicsScene MakeMassRatioScene();

    // C 小: 囲い(内側 3 m 四方)の中に大きさ 0.25〜1 m の箱 50 個を 0.25 s ごとに落として山にし、16 s で囲いの壁を 1 枚消して崩す。30 s
    [[nodiscard]] PhysicsScene MakePileScene(uint64_t seed);

    // 大きな島(T-0094): 地面の上にれんが(1 × 0.5 × 1 m・500 kg)を 20 個 × 15 段、段ごとに半分ずらして積んだ壁。300 個が全部つながる。5 s
    [[nodiscard]] PhysicsScene MakeWallScene();

    // --- ジョイントの場面(T-1556)---
    // 振り子: 動かない留め具(0.1 m)から 1 m 横に、0.2 m・10 kg の箱を玉のジョイント(位置の 3 行だけ硬い)で吊って放す。10 s
    [[nodiscard]] PhysicsScene MakePendulumScene();

    // 鎖: 留め具から横に、0.3 m の棒 10 本(2 kg)を端どうし玉のジョイントでつないで放す(隣どうしは触れて置くが当たりを取らない。D-739)。10 s
    [[nodiscard]] PhysicsScene MakeChainScene();

    // 橋: 2 本の柱の間に 1 m の板 2 枚。柱と板は固める(6 行とも硬い)、板どうしは位置とねじれが硬く曲げが有限の硬さ。
    // 1 s で 30 kg の箱を真ん中の近くに落とす。10 s
    [[nodiscard]] PhysicsScene MakeBridgeScene();

    // 切れる橋(T-1570): 橋と同じ形で、柱と板は縦の面で回る蝶番・板どうしのジョイントに曲げの強さ 400 N·m。
    // 1 s で 200 kg の箱を落とすと切れ、切れた後は板どうしが当たりを取る(D-739)。10 s
    [[nodiscard]] PhysicsScene MakeBridgeBreakScene();

    // 材料で書いた切れる橋(T-1621): 切れる橋と同じ形で、板どうしのジョイントの強さを材料の強さ 3.2 MPa と板の断面
    // (幅 30 cm × 厚さ 5 cm の長方形。曲げ ≈ 400 N·m・引き ≈ 48 kN・ずれ ≈ 24 kN)で書く。10 s
    [[nodiscard]] PhysicsScene MakeBridgeBreakMaterialScene();

}  // namespace bicameral::sim
