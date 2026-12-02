// brush_preview.h — カーソルの下に筆の形を描くための線を作る(T-0279。docs/design/14 §2「実装(T-0279)」)。
//
// データの流れ:
//   窓のカーソルの画素(render/debug_view_controller の CursorCell。断面のセル = 見る体積のセル)
//   → 筆のパネル(editor/brush_panel の PreviewPlace)がそのセルを中心にした今の筆の形(sim::WorldPlace。世界の mm)
//   → BuildBrushPreview が、置くコマンドの形の意味(sim/world_command.h: 中心から端のセルの中心までの長さ = セルの中心が形の中なら覆う)で
//     「断面の上で形が覆う見る体積のセルの縁」と「形を囲む箱(見る体積の中に切る)」の線分を見る体積のセルの座標で作る(R-4b・T-1442)
//   → ProjectBrushPreview がカメラ(render/debug_camera の ProjectToPixel)で画面の線分にする
//   → エディタの殻(editor/editor_overlay)が ImGui の背景の描画リストに引く。
// 描画側だけ(View の状態。D-107)。世界にも再生ファイルにも入らない。浮動小数点を使ってよい(シミュの外)。
// GPU も D3D12 も ImGui も知らない(CPU だけのテスト brush_preview_test)。
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "render/debug_camera.h"
#include "sim/world_command.h"
#include "sim/world_port.h"

namespace bicameral::editor {

    // 見る体積のセルの座標の線分(セル (x, y, z) は [x, x + 1) × [y, y + 1) × [z, z + 1)。断面の線は面の真ん中 plane + 0.5)
    struct BrushPreviewSegment {
        render::Vector3 from;
        render::Vector3 to;
        bool onSlice = false;  // 断面の上で覆うセルの縁(false = 形を囲む箱)
    };

    struct BrushPreview {
        uint32_t sliceCells = 0;  // 断面の上で形が覆うセルの数(置くと当たるセル。0 なら断面は形に掛からない)
        std::vector<BrushPreviewSegment> segments;
    };

    // place = 置く形(世界の mm)・volume = 見る体積(線はこのセルの座標)・maxSizeMm = 当てる側が大きさで断らない上限
    // (超える形・中心が見る体積の外の形・知らない形は何も描かない)・sliceAxis・slicePlane = 断面(クリックが当たる面。見る体積のセル)
    [[nodiscard]] BrushPreview BuildBrushPreview(const sim::WorldPlace& place, const sim::WorldViewVolume& volume,
                                                 uint32_t maxSizeMm, uint32_t sliceAxis, uint32_t slicePlane);

    // 画面の線分(画素。左上が 0)
    struct BrushPreviewLine {
        std::array<float, 2> from{};
        std::array<float, 2> to{};
        bool onSlice = false;
    };

    // 線分を画面へ(どちらかの端がカメラの後ろなら落とす)
    [[nodiscard]] std::vector<BrushPreviewLine> ProjectBrushPreview(const BrushPreview& preview,
                                                                    const render::CameraBasis& basis, uint32_t width,
                                                                    uint32_t height);

}  // namespace bicameral::editor
