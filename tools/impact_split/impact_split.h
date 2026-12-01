// impact_split.h — O-3 の試作(T-1413): 衝撃の記録 1 つで、当たった所を中心に物の塊を分け直す(design-objects §2.2・D-716)。
// 入: 粗い塊に分けた物(voxel_object.h)+ つなぎ目の一覧 + 衝撃の記録(場所・向き・エネルギー・点か線か)。
// 出: 分け直した塊・つなぎ目の一覧(塊の隣どうし。切れた印と傷み付き)・段ごとの CPU の時間。
// つなぎ目の柔らかさと傷みの法則は O-2(physics_lab)。ここは「どこで分かれ、どのつなぎ目が切れたか」まで。
#pragma once

#include <cstdint>
#include <vector>

#include "voxel_object.h"

namespace bicameral::impact {

    // 衝撃の記録(design-objects §1.2 の 48 B の中身。ぶつかる・爆風・切るが同じ形で出す)
    struct ImpactRecord {
        Vec3 pointM;             // 当たった点(物の中の座標)
        Vec3 direction;          // 当たった向き(単位。物の中へ向く)
        double energyJ = 0;      // 割るのに使えるエネルギー(= もろさ η × 失った力学的エネルギー)
        bool line = false;       // 刃・線に当たった
        Vec3 lineDirection;      // 線の向き(単位)
        double lineLengthM = 0;  // 線の長さ
        uint64_t key = 0;        // 種の乱数の鍵(物の番号・刻みから)
    };

    struct SplitParameters {
        double radiusFactor = 1.25;        // 影響の半径の係数(E で切り切れる半径 × これまで種を撒く。§2.2 の 1)
        double densityExponent = 2.0;      // 種の密さ ρ(r) = ρ0 ÷ (1 + (r / r0)^n)(§2.2 の 2 は n = 2)
        double directionBias = 0.5;        // 切る順で、当たった向きの奥を先にする重み(§2.2 の 7)
        double bladeAlignPenaltyM = 0.5;   // 線の時、刃の面に沿わない面の順を遅らせる距離(刃は面を先に割り、欠けは後)
        double bladeOffPlaneWeight = 4.0;  // 線の時、刃の面から離れた面(並んだ別の境)の順を遅らせる重み
        double bladeSideDensity = 0.3;     // 線の時、刃の面の外の種の密さの割合
    };

    // つなぎ目 = 隣り合う 2 つの塊の、触れているボクセルの面の集まり(design-objects §1.2)
    struct Joint {
        uint32_t chunkA = 0;  // chunkA < chunkB
        uint32_t chunkB = 0;
        uint32_t faceCount = 0;
        Vec3 centroidM;  // 面の重心
        Vec3 normal;     // 面の向きの平均(A から B へ。単位)
        double areaM2 = 0;
        double damage = 0;  // 払いきれなかった割合(0〜1)。柔らかさとの結び付けは O-2
        bool cut = false;
    };

    struct SplitTimings {
        double targetMs = 0;   // 影響の半径と対象の塊・ボクセルを集める
        double seedsMs = 0;    // 種を撒く
        double assignMs = 0;   // 一番近い種へ振り分け
        double connectMs = 0;  // つながっていない所を分ける
        double infoMs = 0;     // 塊の値(質量・重心・慣性・箱)
        double jointsMs = 0;   // つなぎ目を作り直す
        double cutMs = 0;      // エネルギーの順に切る

        double TotalMs() const { return targetMs + seedsMs + assignMs + connectMs + infoMs + jointsMs + cutMs; }
    };

    struct SplitReport {
        double radiusM = 0;
        uint32_t targetChunks = 0;
        uint32_t targetVoxels = 0;  // 影響するボクセル V
        uint32_t seeds = 0;         // 撒いた種 K
        uint32_t chunksBefore = 0;
        uint32_t chunksAfter = 0;
        uint32_t jointsAffected = 0;
        uint32_t jointsCut = 0;
        double energyUsedJ = 0;
        double cutAreaM2 = 0;
        SplitTimings timings;
    };

    // 物の全部のつなぎ目(作る時)
    std::vector<Joint> BuildAllJoints(const VoxelObject& object);

    // 衝撃の記録 1 つで分け直す(§2.2 の 1〜7)
    SplitReport SplitAtImpact(VoxelObject& object, std::vector<Joint>& joints, const ImpactRecord& impact,
                              const Material& material, const SplitParameters& parameters, Workspace& workspace);

    // 切れていないつなぎ目でつながった塊の集まり(= 実際に離れる欠片)。塊ごとの欠片の番号を返す(空の塊は NO_CHUNK)。
    std::vector<uint32_t> FindPieces(const VoxelObject& object, const std::vector<Joint>& joints, uint32_t& pieceCount);

    inline uint64_t PairKey(uint32_t a, uint32_t b) {
        return a < b ? (static_cast<uint64_t>(a) << 32) | b : (static_cast<uint64_t>(b) << 32) | a;
    }

}  // namespace bicameral::impact
