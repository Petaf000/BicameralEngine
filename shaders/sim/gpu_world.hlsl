// gpu_world.hlsl — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6・T-1434・ADR-0557)の、刻みの後の 2 つの段。
//   SummarizeWorld:   刻みの要約(状態のハッシュ・エネルギーの合計・本物のブロックの数)を u4 の要約の欄へ原子的な足し算で書く
//   ExtractWorldView: 見る体積(N³ の密なセル。温度 + 見る物質 3 つの量)を u4 の書き先へ書く(描画は読むだけ)
// ルート署名は多重解像度のもの(multires_bindings.hlsli。sim/gpu_multires.cpp)に、外のバッファ u4 を足して使う(lab_box.hlsl と同じ形)。
// 並びは common/gpu_world.hlsli。
//
// 決定性(design-rehome §4・D-709): 足すのは 32bit の整数の原子的な足し算だけ(足す順に依らない)。浮動小数点は使わない。
// 64bit の値は 32bit の 2 つに分けて足し、下位の桁上がりは 32bit の比べで上位へ回す(64bit の引き算・比べを並べない。CLAUDE.md §4)。
// 今は 1 スレッド 1 セルで原子的に足す(箱が小さい間の骨組み。広い世界ではグループの中で先にまとめる = R-6b)。
#include "common/gpu_world.hlsli"
#include "common/lab_box.hlsli"
#include "sim/multires_bindings.hlsli"

// 要約の欄(SummarizeWorld)か見る体積の書き先(ExtractWorldView)
RWStructuredBuffer<uint32_t> g_worldOut : register(u4);

// --- 刻みの要約 ---

// 32bit の混ぜ(murmur3 の仕上げ)
uint32_t GwFinish(uint32_t value) {
    value ^= value >> 16;
    value *= 0x85EBCA6Bu;
    value ^= value >> 13;
    value *= 0xC2B2AE35u;
    value ^= value >> 16;

    return value;
}

uint32_t GwMix(uint32_t state, uint32_t word) {
    return GwFinish(state ^ (word + 0x9E3779B9u));
}

// 1 セルを 1 つの道(seed)で混ぜる。物質の枠は数の分だけ(空きの枠の残りの値を読まない)
uint32_t GwCellHash(uint32_t seed, uint32_t position, MrBlock block, RxCell cell) {
    uint32_t state = GwMix(seed, position);
    state = GwMix(state, (uint32_t)block.level);
    state = GwMix(state, (uint32_t)(uint64_t)block.originX);
    state = GwMix(state, (uint32_t)(uint64_t)block.originY);
    state = GwMix(state, (uint32_t)(uint64_t)block.originZ);

    const uint64_t energyBits = (uint64_t)cell.energy;
    state = GwMix(state, (uint32_t)energyBits);
    state = GwMix(state, (uint32_t)(energyBits >> 32));
    state = GwMix(state, cell.speciesCount);

    FX_UNROLL
    for (uint32_t i = 0; i < RX_MAX_CELL_SPECIES; ++i) {
        if (i < cell.speciesCount) {
            state = GwMix(state, cell.species[i]);
            state = GwMix(state, (uint32_t)cell.amounts[i]);
            state = GwMix(state, (uint32_t)(cell.amounts[i] >> 32));
        }
    }

    return GwFinish(state);
}

// 64bit の和を 32bit の 2 つで(下位の桁上がりを上位へ)
void GwAddWide(uint32_t lowWord, uint32_t low, uint32_t high) {
    uint32_t previous = 0;
    InterlockedAdd(g_worldOut[lowWord], low, previous);

    const uint32_t carry = (previous + low) < previous ? 1u : 0u;
    InterlockedAdd(g_worldOut[lowWord + 1], high + carry);
}

// g_external0 = 要約する枠の数(GpuMultires::BlockCapacity)。1 スレッド = 枠の 1 セル(枠 × 512 スレッド)。
// 本物のブロックだけ(影・写しは世界の真実ではない)。一様なブロックは一様の値を 512 セルに広げて数える(LoadBlockCell)
[numthreads(64, 1, 1)] void SummarizeWorld(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t slot = dispatchThreadId.x / MR_BLOCK_CELLS;
    const uint32_t index = dispatchThreadId.x & (MR_BLOCK_CELLS - 1);
    if (slot >= g_external0)
        return;

    const MrBlock block = g_blocks[slot];
    if (block.kind != MR_BLOCK_REAL)
        return;

    const RxCell cell = LoadBlockCell(block, slot, index);
    const uint32_t position = dispatchThreadId.x;
    InterlockedAdd(g_worldOut[GW_SUMMARY_HASH_LOW], GwCellHash(0x2545F491u, position, block, cell));
    InterlockedAdd(g_worldOut[GW_SUMMARY_HASH_HIGH], GwCellHash(0x9E3779B9u, position, block, cell));

    const uint64_t energyBits = (uint64_t)cell.energy;
    GwAddWide(GW_SUMMARY_ENERGY_LOW, (uint32_t)energyBits, (uint32_t)(energyBits >> 32));

    if (index == 0)
        InterlockedAdd(g_worldOut[GW_SUMMARY_BLOCKS], 1u);
}

// --- 見る体積 ---

// セルの温度(mK。空のセル・負の温度は 0)
uint32_t GwTemperature(RxCell cell) {
    if (cell.speciesCount == 0)
        return 0;

    const RxThermal thermal = RxComputeThermal(MakeTable(), cell);

    return thermal.temperature > 0 ? (uint32_t)thermal.temperature : 0u;
}

// セルの物質 species の量(µmol。uint32 で飽和)
uint32_t GwAmountOf(RxCell cell, uint32_t species) {
    uint32_t low = 0;
    uint32_t high = 0;

    FX_UNROLL
    for (uint32_t i = 0; i < RX_MAX_CELL_SPECIES; ++i) {
        if (i < cell.speciesCount && cell.species[i] == species) {
            low = (uint32_t)cell.amounts[i];
            high = (uint32_t)(cell.amounts[i] >> 32);
        }
    }

    return high != 0 ? 0xFFFFFFFFu : low;
}

// g_external0 = N(1 辺のセルの数)・g_external1 = 箱の形(LabPackShape)・g_external2 = 見る物質 0 | 見る物質 1 << 16・
// g_external3 = 見る物質 2。1 スレッド = 見る体積の 1 セル。見る体積のセル = 箱のレベル 0 のセル(細かくした所は覆われて空 = R-11)
[numthreads(64, 1, 1)] void ExtractWorldView(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t side = g_external0;
    const uint32_t cellIndex = dispatchThreadId.x;
    if (cellIndex >= side * side * side)
        return;

    const uint32_t x = cellIndex % side;
    const uint32_t y = (cellIndex / side) % side;
    const uint32_t z = cellIndex / (side * side);
    const LabBoxShape shape = LabUnpackShape(g_external1);
    const uint32_t slot = LabRootSlot(shape, x / MR_BLOCK_EDGE, y / MR_BLOCK_EDGE, z / MR_BLOCK_EDGE);
    const RxCell cell = LoadCell(slot, MrCellIndex(x % MR_BLOCK_EDGE, y % MR_BLOCK_EDGE, z % MR_BLOCK_EDGE));

    const uint32_t base = cellIndex * GW_VIEW_CELL_WORDS;
    g_worldOut[base] = GwTemperature(cell);
    g_worldOut[base + 1] = GwAmountOf(cell, g_external2 & 0xFFFFu);
    g_worldOut[base + 2] = GwAmountOf(cell, g_external2 >> 16);
    g_worldOut[base + 3] = GwAmountOf(cell, g_external3);
}
