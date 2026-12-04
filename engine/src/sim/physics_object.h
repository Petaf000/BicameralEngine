// physics_object.h — 物の連立(物 = 切れていないジョイントでつながった動く塊のまとまり)の CPU の手本の部品(T-1555 本 4・ADR-0591 の (B2))。
// 物の全部の塊の 6 自由度をまとめた連立
//   (M/h² + 接触の k J Jᵀ + Σ ジョイントの k J Jᵀ)Δx = 慣性の誤差 + 接触の J f + Σ ジョイントの J f
// を 6×6 のブロックの疎な LDLᵀ(整数。式は shaders/common/physics_object_ldlt.hlsli)で解く。
// 段取り(消す順・埋まり・段)は物を作り直した時に 1 回作り、語(左辺・分解・右辺・解)は物ごとの一時の池に置く(gaps D-3)。
// 試作 tools/physics_lab/object_fixed.cpp(double の尺度の変換)を、尺度を整数の msb で決める形に直した。GPU(本 5)は同じ語の並びと段取りを読む。
//
// データの流れ: PhysicsWorld(塊ごとの 6×6 と、物の中のジョイントの間のブロック)→ LoadPhysicsObjectMatrix → FactorPhysicsObject
//   → 反復ごとに LoadPhysicsObjectRhs → SolvePhysicsObject → ReadPhysicsObjectSolution(Δ から引く解。PxSolveSymmetric6 と同じ単位)
#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "common/physics_math.hlsli"

namespace bicameral::sim {

    // 物の見出し(gaps D-3・design-objects §1.2 の 64 B。GPU の物の連立〔本 5〕も同じ並びで読む)
    struct PhysicsObjectHeader {
        // --- 塊とジョイントの範囲(PhysicsWorld の一覧の中)---
        uint32_t firstBody;   // 物の塊の一覧(消す順)の始まり
        uint32_t bodyCount;   // 塊の数(2 以上)
        uint32_t firstJoint;  // 物の中のジョイントの一覧の始まり
        uint32_t jointCount;
        uint32_t firstOuterJoint;  // 外のジョイント(動かない物・ほかの物との)の一覧の始まり
        uint32_t outerJointCount;

        // --- gaps D-3 の 3 つ ---
        uint32_t scheduleStart;  // 段取りの池の始まり(PhysicsObjectPlan::Schedule と同じ並び)
        uint32_t wordStart;      // 作業の語の池の始まり(int64。ウェイク中の物だけの一時の池)
        uint32_t levelCount;     // 段の数(消去の木の高さ。GPU の代入の段の鎖の長さ)

        // --- 尺度と印 ---
        uint32_t blockCount;  // 対角 + 下のブロック(埋まりを含む)
        uint32_t fillBlocks;  // 埋まりのブロック(輪のある物だけ 0 でない)
        int32_t rhsExponent;  // 右辺の全体の尺度 t(反復ごとに書き直す)
        uint32_t flags;       // PHYSICS_OBJECT_FACTORED など
        uint32_t reserved[3];
    };
    static_assert(sizeof(PhysicsObjectHeader) == 64);

    inline constexpr uint32_t
        PHYSICS_OBJECT_FACTORED = 1;  // この小刻みの左辺を分解した((B2) は小刻みの初めの反復で 1 回)

    // 記号の分解(埋まり込み)と段取り。位置は消す順の位置(0 から)。消す順は「次数 2 以下の互いに隣でない塊をまとめて消す回」を重ねる
    // (列なら奇数・偶数の縮約。深さ ≈ log₂ 塊の数。試作の ObjectOrder::Levels。GPU の段の鎖を短くする)
    struct PhysicsObjectPlan {
        int32_t n = 0;
        int32_t blockCount = 0;  // 0..n-1 は対角、その後ろが下のブロック(埋まりを含む)
        int32_t levelCount = 0;
        int32_t fillBlocks = 0;
        std::vector<int32_t> order;       // 消す順の位置 → 呼ぶ側の位置
        std::vector<int32_t> positionOf;  // 呼ぶ側の位置 → 消す順の位置
        std::vector<int32_t> blockRow;
        std::vector<int32_t> blockColumn;
        std::vector<int32_t> contributionStart;                  // ブロックごと(blockCount + 1)
        std::vector<std::pair<int32_t, int32_t>> contributions;  // (ブロック (i, m), ブロック (j, m))
        std::vector<int32_t> lowerStart, lowerList;              // 列 k の下のブロック
        std::vector<int32_t> rowStart, rowList;                  // 行 k の左のブロック
        std::vector<int32_t> levelColumnStart, levelColumns;     // 段ごとの列
        std::vector<int32_t> levelBlockStart, levelBlocks;       // 段ごとの、列の下のブロック

        // 1 物ぶんの語の並び(int64): A・L・W(ブロックごとに 36)・D と逆数(列ごとに 12)・右辺・Z・X(列ごとに 6)・尺度(自由度ごとに 1)
        [[nodiscard]] size_t OffsetL() const { return (size_t)blockCount * 36; }
        [[nodiscard]] size_t OffsetW() const { return (size_t)blockCount * 72; }
        [[nodiscard]] size_t OffsetD() const { return (size_t)blockCount * 108; }
        [[nodiscard]] size_t OffsetRhs() const { return OffsetD() + (size_t)n * 12; }
        [[nodiscard]] size_t OffsetZ() const { return OffsetD() + (size_t)n * 18; }
        [[nodiscard]] size_t OffsetX() const { return OffsetD() + (size_t)n * 24; }
        [[nodiscard]] size_t OffsetExponents() const { return OffsetD() + (size_t)n * 30; }
        [[nodiscard]] size_t Words() const { return OffsetD() + (size_t)n * 36; }

        // GPU の段取り(uint の列。先頭 16 語に数と各表の始まり。試作 object_direct_gpu.hlsl の SCHEDULE_* と同じ)
        [[nodiscard]] std::vector<uint32_t> Schedule() const;
    };

    // edges は呼ぶ側の位置の組(物の中のジョイントの両端)
    [[nodiscard]] PhysicsObjectPlan BuildPhysicsObjectPlan(int32_t n,
                                                           const std::vector<std::pair<int32_t, int32_t>>& edges);

    // 物の連立の左辺(呼ぶ側の並び。値は物ごとの 6×6 と同じ 2^-8)。offDiagonal の block は A[row][column]
    struct PhysicsObjectMatrix {
        struct OffDiagonal {
            int32_t row = 0;
            int32_t column = 0;
            physics::PxMat6 block{};
        };

        std::vector<physics::PxMat6> diagonal;
        std::vector<OffDiagonal> offDiagonal;
    };

    // 左辺を語へ(自由度ごとに 2 の冪でずらして対角を [2^40, 2^42) に。尺度は語の後ろに持つ)。words は plan.Words() 語
    void LoadPhysicsObjectMatrix(const PhysicsObjectPlan& plan, const PhysicsObjectMatrix& matrix,
                                 std::span<int64_t> words);
    // 右辺(2^-16。呼ぶ側の並び)を語へ。右辺の全体の尺度 t を返す
    [[nodiscard]] int32_t LoadPhysicsObjectRhs(const PhysicsObjectPlan& plan, std::span<const physics::PxVec6> rhs,
                                               std::span<int64_t> words);
    // 解を、物ごとの 6×6 の解と同じ単位(Δ の 2^-32。H X = g × 2^24)で(呼ぶ側の並び)
    [[nodiscard]] std::vector<physics::PxVec6> ReadPhysicsObjectSolution(const PhysicsObjectPlan& plan,
                                                                         int32_t rhsExponent,
                                                                         std::span<const int64_t> words);

    // 分解と前後の代入(GPU と同じ式・同じ段)
    void FactorPhysicsObject(const PhysicsObjectPlan& plan, std::span<int64_t> words);
    void SolvePhysicsObject(const PhysicsObjectPlan& plan, std::span<int64_t> words);

}  // namespace bicameral::sim
