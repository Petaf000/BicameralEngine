// view_volume.hlsli — 見る体積(世界が描画のために写す格子)の語の並びと区画の先頭(T-0015・T-0089・T-1441・T-1564・T-1572)。
// HLSL と C++ で共通。世界に依らない置き場: 新しい世界(common/gpu_world.hlsli が読み、shaders/sim/gpu_world.hlsl がこの並びで書く)・
// 仮の世界(common/probe_sim.hlsli の PROBE_EXTRACTION_* = 1 辺 PROBE_GRID_SIZE で書いたもの)・描画(shaders/render/debug_view.hlsl)が読む。
//
// 並び(uint32 の語。1 辺 n のセル。n は VIEW_VOLUME_BLOCK_EDGE の倍数):
//   [0, n³ × 4) セルごとの 4 語(セルの番号 = x + n × (y + n × z)):
//     [0] 温度(mK)[1..3] 見る物質 3 つの物質量(µmol、uint32 で飽和。見る物質はフレームの入力で渡す。世界の結果に入らない)
//   → (n / VIEW_VOLUME_BLOCK_EDGE)³ ブロックごとの活性の印(1 = 境界の前の刻みで計算した)
//   → 覗きの欄(T-0096): 見出し [0] 段の数 [1..3] 空き、段 i ごとに [4 + 4i] レベル [5 + 4i .. 7 + 4i] 原点 x・y・z(そのレベルのセルの単位、int32)
//      → 段 i のセル(ブロックの中の番号順に 512 個)の 4 語(世界のセルと同じ意味)
//   → 物の欄(T-0098): 見出し [0] 物の数(VIEW_VOLUME_MAX_BODIES まで)[1..15] 空き、
//      物 i ごとに 16 語: [0..5] 重心の x・y・z(int64 の下位・上位。2^-20 m、物理の座標)[6..9] 向き (x, y, z, w)(Q1.30)
//      [10..12] 半分の辺(2^-20 m)[13] 印(VIEW_VOLUME_BODY_DYNAMIC・VIEW_VOLUME_BODY_ACTIVE)[14, 15] 空き
//   → 固い物の印(T-1441・D-733。エディタの時だけ): 1 セル 1 ビット
#ifndef BICAMERAL_VIEW_VOLUME_HLSLI
#define BICAMERAL_VIEW_VOLUME_HLSLI

#ifdef __cplusplus
#include <cstdint>
#define VIEW_VOLUME_FN constexpr inline
#define VIEW_VOLUME_CONST inline constexpr
#define VIEW_VOLUME_NAMESPACE_BEGIN namespace bicameral::sim {
#define VIEW_VOLUME_NAMESPACE_END }
#else
#define VIEW_VOLUME_FN
#define VIEW_VOLUME_CONST static const
#define VIEW_VOLUME_NAMESPACE_BEGIN
#define VIEW_VOLUME_NAMESPACE_END
#endif

VIEW_VOLUME_NAMESPACE_BEGIN

// --- セル ---
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_CELL_WORDS = 4;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_SPECIES_COUNT = 3;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_BLOCK_EDGE = 4;  // 活性の印のブロックの 1 辺(4³ セル)

// --- 覗きの欄(T-0096)---
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_MAX_LEVELS = 9;     // 影の鎖の段の数の上限(k = 1〜9。0.5 m → 約 1 mm)
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_BLOCK_EDGE = 8;     // 段の 1 辺のセルの数(multires.hlsli の MR_BLOCK_EDGE)
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_BLOCK_CELLS = 512;  // 段のセルの数(multires.hlsli の MR_BLOCK_CELLS)
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_HEADER_WORDS = 64;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_LEVEL_WORDS = 4;  // 段ごとの見出しの語(レベル・原点 3 つ)
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_PEEK_WORDS = VIEW_VOLUME_PEEK_HEADER_WORDS +
                                                    (VIEW_VOLUME_PEEK_MAX_LEVELS * VIEW_VOLUME_PEEK_BLOCK_CELLS *
                                                     VIEW_VOLUME_CELL_WORDS);

// --- 物の欄(T-0098)---
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_BODY_HEADER_WORDS = 16;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_BODY_WORDS = 16;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_MAX_BODIES = 64;
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_BODY_DYNAMIC = 1;  // 物の欄の印: 動く物(地面・壁でない)
VIEW_VOLUME_CONST uint32_t VIEW_VOLUME_BODY_ACTIVE = 2;   // 世界にいる

// --- 区画の先頭(語。1 辺 n のセル)---

VIEW_VOLUME_FN uint32_t ViewVolumeBlockFlagsOffset(uint32_t n) {
    return n * n * n * VIEW_VOLUME_CELL_WORDS;
}

// 活性の印のブロックの 1 辺の数(ブロックの番号 = x + b × (y + b × z))
VIEW_VOLUME_FN uint32_t ViewVolumeBlocksPerSide(uint32_t n) {
    return n / VIEW_VOLUME_BLOCK_EDGE;
}

VIEW_VOLUME_FN uint32_t ViewVolumePeekOffset(uint32_t n) {
    const uint32_t blocks = ViewVolumeBlocksPerSide(n);
    return ViewVolumeBlockFlagsOffset(n) + (blocks * blocks * blocks);
}

VIEW_VOLUME_FN uint32_t ViewVolumeBodyOffset(uint32_t n) {
    return ViewVolumePeekOffset(n) + VIEW_VOLUME_PEEK_WORDS;
}

// 固い物の印を除いた見る体積の語の数(物の欄の終わり)
VIEW_VOLUME_FN uint32_t ViewVolumeWords(uint32_t n) {
    return ViewVolumeBodyOffset(n) + VIEW_VOLUME_BODY_HEADER_WORDS + (VIEW_VOLUME_MAX_BODIES * VIEW_VOLUME_BODY_WORDS);
}

// 固い物の印の区画(T-1441・D-733): エディタの時だけ書き先の最後(物の欄の後ろ)に持つ。ゲームの実行では持たない(VRAM も段も 0)。
// 1 セル 1 ビット: 語 w のビット b = セルの番号 32w + b(番号は x + n(y + nz))。n は VIEW_VOLUME_BLOCK_EDGE の倍数なので n³ は 32 で割り切れる
VIEW_VOLUME_FN uint32_t ViewVolumeSolidMarkOffset(uint32_t n) {
    return ViewVolumeWords(n);
}

VIEW_VOLUME_FN uint32_t ViewVolumeSolidMarkWords(uint32_t n) {
    return (n * n * n) / 32;
}

VIEW_VOLUME_NAMESPACE_END

#endif  // BICAMERAL_VIEW_VOLUME_HLSLI
