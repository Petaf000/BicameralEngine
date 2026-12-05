// debug_view_constants.h — デバッグ表示(render/debug_view)のフレームの定数。CPU がフレームごとにアップロードのバッファへ書き、
// shaders/render/debug_view.hlsl が ByteAddressBuffer で読む(並びと値の意味は両方で同じにする)。D3D12 に依存しない(単体テストから使う)。
#pragma once

#include <array>
#include <cstdint>

namespace bicameral::render {

    // 表示の仕方(debug_view.hlsl の VIEW_MODE_*)
    enum class DebugViewMode : uint8_t {
        Volume = 0,             // 吸収と発光(熱い所ほど明るく、濃い)
        MaximumProjection = 1,  // 光線の上の最大値(どこに熱があるか)
        Slice = 2,              // 断面だけ
    };

    // 色分けする量(debug_view.hlsl の VIEW_QUANTITY_*。T-0089)。物質の枠は抽出に写す物質(パッケージの view_quantities。T-0399)
    enum class DebugViewQuantity : uint8_t {
        Temperature = 0,  // 300 K より上の分
        Species1 = 1,     // 抽出の物質の枠 1(view_quantities.slot_1)
        Species2 = 2,
        Species3 = 3,
    };

    inline constexpr uint32_t DEBUG_VIEW_QUANTITY_COUNT = 4;

    // flags のビット(debug_view.hlsl の VIEW_FLAG_*)。ビット 8〜9 は色分けする量、12〜14 は減りを塗る枠
    inline constexpr uint32_t VIEW_FLAG_ACTIVE_BLOCKS = 1u << 0;  // 活性なブロックを重ねる
    inline constexpr uint32_t VIEW_FLAG_LOGARITHMIC = 1u << 1;    // 色は対数(無ければ線形)
    inline constexpr uint32_t VIEW_QUANTITY_SHIFT = 8;
    // ビット 12〜14 = 物質の枠 1〜3 が「幅からの減り」を塗る(空気の酸素の減りなど。T-0399)
    inline constexpr uint32_t VIEW_DEPLETION_SHIFT = 12;

    // 並びは debug_view.hlsl の LoadConstants と同じにする(16 バイトずつ読む)
    struct DebugViewConstants {
        // --- 何をどこに描くか ---
        uint32_t extractionIndex = 0;  // 読む抽出(0〜DEBUG_VIEW_EXTRACTION_COUNT-1。補間する時は新しい方)
        uint32_t width = 0;            // 描く大きさ(画素)
        uint32_t height = 0;
        uint32_t flags = 0;  // VIEW_FLAG_* の組み合わせ

        // --- 表示の仕方 ---
        uint32_t mode = 0;           // DebugViewMode
        uint32_t sliceAxis = 2;      // 断面の軸(0 = x・1 = y・2 = z)
        uint32_t slicePosition = 0;  // 断面のセルの番号(クリックがつつく面)

        // --- カメラ(render/debug_camera.h の CameraBasis。w は使わない)---
        uint32_t orthographic = 0;  // 平行投影なら 1(0 なら透視)
        std::array<float, 4> position{};
        std::array<float, 4> forward{};
        std::array<float, 4> right{};
        std::array<float, 4> up{};

        // --- 物質の枠 1〜3 の色が 1 になる量(µmol。0 = 塗らない。w は使わない。T-0399)---
        std::array<float, 4> speciesSpans{};

        // --- 見る体積(sim::WorldViewVolume。描画は格子の大きさを焼き込まずにここで受ける。T-1441)---
        uint32_t cellsPerSide = 0;      // N(N³ のセル)
        uint32_t blockFlagsOffset = 0;  // 抽出のブロックの活性の印の先頭(語)
        uint32_t bodyOffset = 0;        // 物の欄の先頭(語)
        // 物理の座標(2^-20 m)→ セル: 物理 × cellsPerPhysicsUnit − physicsOriginCells(原点の mm ÷ セルの大きさ)
        std::array<float, 3> physicsOriginCells{};
        float cellsPerPhysicsUnit = 0.0f;

        // --- ティックの間の補間(T-1575・ADR-0621。バイト 140〜147)---
        // 表示する時刻を挟む古い方の抽出と、その重み(0 = 新しい方だけ・1 = 古い方だけ)。連続の量(セルの温度と量・物の姿勢)だけ混ぜ、
        // 離散の量(活性の印)は新しい方を見せる
        uint32_t previousExtractionIndex = 0;
        float previousWeight = 0.0f;

        // --- 描画の質(T-1576・D-745。バイト 148〜155)---
        uint32_t marchStride = 1;  // 見る体積の光線がセルを読む間隔(frame/render_quality の段。1 = 毎セル)
        uint32_t
            renderLoadIterations = 0;  // 試験用の描画の負荷(読んだセルごとに足す計算の回数。--render-load。0 = 無し)
    };

    // 描画の質の段で解像度を下げた時に描く画素の数(T-1599・ADR-0630。percent は 1〜100。切り上げ・1 画素より小さくしない)。
    // 描画のリストの的(render/debug_view)と、フレームの定数の width・height(frame/frame_loop)の両方がこれで決める
    [[nodiscard]] inline constexpr uint32_t ScaledPixels(uint32_t pixels, uint32_t percent) {
        const uint64_t scaled = (uint64_t{pixels} * percent + 99) / 100;

        return scaled == 0 ? 1 : static_cast<uint32_t>(scaled);
    }

    // 抽出の組の数(debug_view.hlsl の extraction0〜6。世界の見る体積の書き先の数と同じ。frame/frame_loop が確かめる。T-1593 で 5 → 7)
    inline constexpr uint32_t DEBUG_VIEW_EXTRACTION_COUNT = 7;

    static_assert(sizeof(DebugViewConstants) == 156, "debug_view.hlsl の読み方と合わせる");

}  // namespace bicameral::render
