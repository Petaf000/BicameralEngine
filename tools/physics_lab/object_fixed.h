// object_fixed.h — 物ごとの直接の解きを整数(int64 の固定小数点)で解く CPU の手本と、GPU の段取り(T-1425・O-2c の捨てる試作)。
// 式は shaders/common/physics_object_ldlt.hlsli(HLSL と共通)。語の並び(1 物ぶん)と段取りは object_direct_gpu.hlsl と同じ。
// ツールなので double を使ってよい(尺度の変換だけ。分解と代入は整数)。main の土台には足さない。
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "lab_math.h"

namespace bicameral::lab {

    // 消す順: Sequential = 最小の次数の順(列なら端から 1 つずつ。深さ = 塊の数)。
    // Levels = 次数 2 以下の互いに隣でない塊をまとめて消す回を重ねる(列なら奇数・偶数の縮約。深さ ≈ log₂ 塊の数)
    enum class ObjectOrder : uint8_t { Sequential, Levels };

    // 物の連立(double・呼ぶ側の並び)。offDiagonal の block は A[row][column](row の塊の 6 行 × column の塊の 6 列)
    struct ObjectMatrix {
        struct OffDiagonal {
            int row = 0;
            int column = 0;
            Mat6 block{};
        };

        int n = 0;
        std::vector<Mat6> diagonal;
        std::vector<OffDiagonal> offDiagonal;
    };

    // 記号の分解(埋まり込み)と段取り。位置は消す順の位置(0 から)
    struct ObjectPlan {
        int n = 0;
        int blockCount = 0;  // 0..n-1 は対角、その後ろが下のブロック(埋まりを含む)
        int levelCount = 0;
        int fillBlocks = 0;
        std::vector<int> order;       // 消す順の位置 → 呼ぶ側の位置
        std::vector<int> positionOf;  // 呼ぶ側の位置 → 消す順の位置
        std::vector<int> blockRow;
        std::vector<int> blockColumn;
        std::vector<int> contributionStart;               // ブロックごと(blockCount + 1)
        std::vector<std::pair<int, int>> contributions;   // (ブロック (i, m), ブロック (j, m))
        std::vector<int> lowerStart, lowerList;           // 列 k の下のブロック
        std::vector<int> rowStart, rowList;               // 行 k の左のブロック
        std::vector<int> levelColumnStart, levelColumns;  // 段ごとの列
        std::vector<int> levelBlockStart, levelBlocks;    // 段ごとの、列の下のブロック

        // 1 物ぶんの語の並び(int64): A・L・W(ブロックごとに 36)・D と逆数(列ごとに 12)・右辺・Z・X(列ごとに 6)
        [[nodiscard]] size_t OffsetL() const { return (size_t)blockCount * 36; }
        [[nodiscard]] size_t OffsetW() const { return (size_t)blockCount * 72; }
        [[nodiscard]] size_t OffsetD() const { return (size_t)blockCount * 108; }
        [[nodiscard]] size_t OffsetRhs() const { return OffsetD() + (size_t)n * 12; }
        [[nodiscard]] size_t OffsetZ() const { return OffsetD() + (size_t)n * 18; }
        [[nodiscard]] size_t OffsetX() const { return OffsetD() + (size_t)n * 24; }
        [[nodiscard]] size_t Words() const { return OffsetD() + (size_t)n * 30; }

        // GPU の段取り(uint の列。先頭に数と各表の始まり。object_direct_gpu.hlsl の SCHEDULE_* と同じ)
        [[nodiscard]] std::vector<uint32_t> Schedule() const;
    };

    [[nodiscard]] ObjectPlan BuildObjectPlan(int n, const std::vector<std::pair<int, int>>& edges, ObjectOrder order);

    // 整数の連立 1 物ぶん(語の並びは GPU と同じ)と、自由度ごとの尺度(2 の冪)
    struct FixedObject {
        std::vector<int64_t> words;
        std::vector<int> exponents;  // 消す順の位置 × 6
        int rhsExponent = 0;         // 右辺の全体の尺度 t
    };

    // 左辺を整数へ(対角を [2^40, 2^42) に揃える)
    void LoadFixedMatrix(const ObjectPlan& plan, const ObjectMatrix& matrix, FixedObject& fixed);
    // 右辺を整数へ(呼ぶ側の並び)
    void LoadFixedRhs(const ObjectPlan& plan, const std::vector<Vec6>& rhs, FixedObject& fixed);
    // 解を double へ(呼ぶ側の並び)
    [[nodiscard]] std::vector<Vec6> ReadFixedSolution(const ObjectPlan& plan, const FixedObject& fixed);

    // CPU の手本(GPU と同じ式・同じ段)
    void FactorFixed(const ObjectPlan& plan, int64_t* words);
    void SolveFixed(const ObjectPlan& plan, int64_t* words);

    // 語の中の一番大きい値のビット数(符号を除く)。first から count 語
    [[nodiscard]] int MaxBits(const int64_t* words, size_t count);

}  // namespace bicameral::lab
