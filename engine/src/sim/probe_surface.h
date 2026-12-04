// probe_surface.h — 仮の世界の固い物の印(筆の「面に沿って置く」。T-0332・docs/design/14 §2「実装(T-0332)」)の CPU リファレンス。
// GPU は仮の世界が見る体積(抽出)の固い物の印の区画へ書き(shaders/sim/probe_surface.hlsl。エディタの時だけ。T-1441・D-733)、
// 口のフックで sim/view_solid_mark が読み戻す。物とみなすのは common/probe_surface.hlsli の ProbeIsSolidCell(GPU と同じ関数)。
// gpu_probe_place の試験が GPU の印とこの関数を比べる。浮動小数点は使わない(engine/src/sim は検査の対象)。
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "common/probe_surface.hlsli"

namespace bicameral::sim {

    // 世界のセル(1 世代 PROBE_CELL_COUNT 個)の印(語 w のビット b = セルの番号 32w + b。PROBE_SURFACE_WORDS 語)
    [[nodiscard]] std::vector<uint32_t> BuildProbeSurfaceMask(std::span<const reaction::RxCell> cells);

}  // namespace bicameral::sim
