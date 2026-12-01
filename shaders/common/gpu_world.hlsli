// gpu_world.hlsli — 新しい世界の骨組み GpuWorld(engine/src/sim/gpu_world。R-6・T-1434・ADR-0557)の GPU と CPU が共有する並び。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。段そのものは shaders/sim/gpu_world.hlsl。
//
// 刻みの要約(1 刻み GW_SUMMARY_WORDS 語。フレームの i 番目の刻みは i × GW_SUMMARY_WORDS 語から。段 SummarizeWorld が原子的な足し算で書く):
//   [0..1] 状態のハッシュの下位・上位(セルごとの混ぜた値の和。足す順に依らない = 同じ機械で同じ値)
//   [2..3] エネルギーの合計の下位・上位(mJ の和の mod 2^64。下位の桁上がりは段が上位へ足す)
//   [4] 本物のブロックの数(今は全部を刻むので = 計算したブロックの数)
//   [5..7] 空き
// 見る体積(1 セル GW_VIEW_CELL_WORDS 語。セルの番号 = x + N × (y + N × z)。仮の世界の抽出の 1 セルと同じ意味):
//   [0] 温度(mK)[1..3] 見る物質 3 つの量(µmol。uint32 で飽和)
#ifndef BICAMERAL_GPU_WORLD_HLSLI
#define BICAMERAL_GPU_WORLD_HLSLI

#include "fixed.hlsli"

#ifdef __cplusplus
namespace bicameral::gpuworld {
#endif

    FX_CONST uint32_t GW_SUMMARY_WORDS = 8;
    FX_CONST uint32_t GW_SUMMARY_HASH_LOW = 0;
    FX_CONST uint32_t GW_SUMMARY_HASH_HIGH = 1;
    FX_CONST uint32_t GW_SUMMARY_ENERGY_LOW = 2;
    FX_CONST uint32_t GW_SUMMARY_ENERGY_HIGH = 3;
    FX_CONST uint32_t GW_SUMMARY_BLOCKS = 4;

    FX_CONST uint32_t GW_VIEW_CELL_WORDS = 4;
    FX_CONST uint32_t GW_VIEW_SPECIES_COUNT = 3;

    // 段の 1 グループのスレッドの数(shaders/sim/gpu_world.hlsl の numthreads と同じ)
    FX_CONST uint32_t GW_GROUP_THREADS = 64;

#ifdef __cplusplus
}  // namespace bicameral::gpuworld
#endif

#endif  // BICAMERAL_GPU_WORLD_HLSLI
