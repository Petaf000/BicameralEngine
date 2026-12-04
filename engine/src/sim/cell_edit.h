// cell_edit.h — セルの形で書くエディタの編集(置く筆)のコマンドを作る・読む口(T-0222・T-0245・T-1564)。
// 形と 1 セルに当てる関数は HLSL と共通の common/cell_edit.hlsli。型の番号は common/world_command.hlsli。
// 世界に依らない置き場(新しい世界 sim/gpu_world と仮の世界 sim/probe_sim が使う。R-13 で仮の世界を消しても残る)。
//
// データの流れ: エディタの筆(editor/brush_panel)・新しい世界の長さ → セルの直し(GpuWorld)→ MakeCellPlaceCommand → sim::Command
//   → 再生ファイル・GPU のキュー → GPU と CPU の参照が DecodeCellPlaceCommand(= CellEditDecodePlace)で読んで形の中のセルに当てる
#pragma once

#include <cstdint>
#include <span>

#include "common/cell_edit.hlsli"
#include "sim/command.h"
#include "sim/reaction_table.h"

namespace bicameral::sim {

    // 物を置く筆(T-0222・D-449。WORLD_COMMAND_TYPE_CELL_PLACE。common/cell_edit.hlsli)。中心 (x, y, z)・半径(セル)の球
    // (T-0245 から直方体・円柱も)の中のセルを、
    // contents(1 セルあたりの µmol。3 つまで)と温度で置き換える(replace)か、今の中身に足す。当てられない値(格子の外・半径や物質の数が
    // 上限を超える・表に無い物質)のコマンドは どの世界の GPU も CPU の参照も何もしない
    struct CellEditPlaceShape {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t z = 0;
        uint32_t radius = 0;  // セル。0 = 中心の 1 セル(上限 CELL_EDIT_PLACE_MAX_RADIUS)
        bool replace = true;  // false なら足す
        uint32_t temperatureMilliKelvin = 300000;

        // --- 球以外の形(T-0245・ADR-0089。common/cell_edit.hlsli の語 [0]・[1] の約束)---
        uint32_t kind = CELL_EDIT_PLACE_SHAPE_SPHERE;
        uint32_t size2 = 0;  // 直方体: y の半幅・円柱: 軸の向きの半幅(球は 0)
        uint32_t size3 = 0;  // 直方体: z の半幅・円柱: 軸(0 = x・1 = y・2 = z)(球は 0)
    };

    [[nodiscard]] Command MakeCellPlaceCommand(uint64_t targetTick, uint32_t sequence, const CellEditPlaceShape& shape,
                                               std::span<const SpeciesAmount> contents);

    // 置くコマンドの中身を読む(GPU と同じ CellEditDecodePlace。speciesCount はその刻みの表の物質の数。当てないコマンドは valid = 0)
    [[nodiscard]] CellEditPlace DecodeCellPlaceCommand(const Command& command, uint32_t speciesCount);

}  // namespace bicameral::sim
