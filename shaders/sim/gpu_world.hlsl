// gpu_world.hlsl — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6・T-1434・T-1436・ADR-0557)の段。
//   EnqueueWorldCommands: フレームの新しいコマンドを u4 のコマンドのリングの末尾へ(T-1436)
//   ApplyWorldCommands:   刻みの始めに、リングの先頭からこの刻みのコマンドを 256 スレッドで当てる(T-1436。順は 1 つずつ = ADR-0125)
//   SummarizeWorld:       刻みの要約の帳簿の量(エネルギー・液体の量・押す物質の量の合計・本物のブロックの数)を u4 の要約の欄へ
//                         (T-1435・T-1596。体のエネルギーの欄は体の段が足す = 口だけ)
//   SummarizeWorldRegion: 状態の区画 1 つ(の置き場 1 つ)の要約を u4 の要約の欄へ(区画の一覧は GpuWorld が VisitNestState から作る。T-1435)
//   ExtractWorldView: 見る体積(N³ の密なセル。温度 + 見る物質 3 つの量)を u4 の書き先へ書く(描画は読むだけ)
//   ExtractWorldSolidMark: 見る体積の固い物の印の区画(1 セル 1 ビット)を u4 の書き先へ書く(エディタの時だけ。T-1441・D-733)
// ルート署名は多重解像度のもの(multires_bindings.hlsli。sim/gpu_multires.cpp)に、外のバッファ u4・u5 を足して使う(lab_box.hlsl と同じ形)。
// 並びは common/gpu_world.hlsli。
//
// 決定性(design-rehome §4・D-709): 足すのは 32bit の整数の原子的な足し算だけ(足す順に依らない)。浮動小数点は使わない。
// 64bit の値は 32bit の 2 つに分けて足し、下位の桁上がりは 32bit の比べで上位へ回す(64bit の引き算・比べを並べない。CLAUDE.md §4)。
// 要約の段は波(wave)の中で先に整数の和にまとめ、波の先頭だけが原子的に足す(T-1435。整数の和なので足す順に依らない)。
// 出来事は当てる段のスレッド 0 がコマンドの順に書く(1 グループ = 分け方に依らない。T-1435)。
#include "common/cell_edit.hlsli"
#include "common/gpu_world.hlsli"
#include "common/lab_box.hlsli"
#include "sim/multires_bindings.hlsli"

// 要約の欄(SummarizeWorld・SummarizeWorldRegion)・見る体積の書き先(ExtractWorldView)・コマンドのリング(Enqueue・Apply)
RWStructuredBuffer<uint32_t> g_worldOut : register(u4);
// 帳簿の物質の印(液体・押す物質。SummarizeWorld)・区画の語(SummarizeWorldRegion)・新しいコマンド(Enqueue)・出来事のリスト(Apply)
RWStructuredBuffer<uint32_t> g_worldIn : register(u5);

// --- 刻みの要約 ---

// 64bit の和を 32bit の 2 つで(下位の桁上がりを上位へ)
void GwAddWide(uint32_t lowWord, uint32_t low, uint32_t high) {
    uint32_t previous = 0;
    InterlockedAdd(g_worldOut[lowWord], low, previous);

    const uint32_t carry = (previous + low) < previous ? 1u : 0u;
    InterlockedAdd(g_worldOut[lowWord + 1], high + carry);
}

// 64bit の値を波の中で足し、波の先頭が 1 回だけ原子的に足す。下位の語は 16bit の 2 つに分けて足す
// (波が 128 レーンまでなら 16bit × 128 は 32bit に収まる = 桁上がりを失わない)。64bit の引き算・比べは使わない(CLAUDE.md §4)
void GwWaveAddWide(uint32_t lowWord, uint64_t value) {
    const uint32_t low = (uint32_t)value;
    const uint32_t lowerHalves = WaveActiveSum(low & 0xFFFFu);
    const uint32_t upperHalves = WaveActiveSum(low >> 16);
    const uint32_t high = WaveActiveSum((uint32_t)(value >> 32));
    if (!WaveIsFirstLane())
        return;

    const uint32_t sumLow = lowerHalves + (upperHalves << 16);
    const uint32_t carry = sumLow < lowerHalves ? 1u : 0u;
    const uint32_t sumHigh = high + (upperHalves >> 16) + carry;
    if (sumLow != 0 || sumHigh != 0)
        GwAddWide(lowWord, sumLow, sumHigh);
}

// 帳簿の物質の印の 1 つ(u5 の base から。物質 s は語 base + s / 32 のビット s % 32。common/gpu_world.hlsli の GwMarkedAmount の約束)
struct GwLedgerMask {
    uint32_t speciesLimit;
    uint32_t base;  // 0 = 液体・GW_PUSHED_MASK_BASE = 押す物質

    bool Marked(uint32_t species) {
        if (species >= speciesLimit)
            return false;

        return ((g_worldIn[base + (species >> 5)] >> (species & 31u)) & 1u) != 0;
    }
};

// 属性つき([numthreads])の入口が続くと clang-format が並べ崩すので、入口の間は整形を止める
// clang-format off
// g_external0 = 要約する枠の数(GpuMultires::BlockCapacity)・g_external1 = 表の物質の数(帳簿の印の範囲)。
// 1 グループ = 枠 1 つ(64 スレッドが 8 セルずつ)。本物のブロックだけ(影・写しは世界の真実ではない)。一様なブロックは一様の値を
// 512 セルに広げて数える(LoadBlockCell)。グループの中は同じ枠なので、本物でなければグループごと戻る(波の和の前に揃って戻る)。
// 細かいレベルのブロックはスレッドの和をレベル 0 の単位の整数部と余りに分けて足す(GwSplitLevelAmount。T-1582・ADR-0619)。
// 押す物質の量は液体と同じ数え方(T-1596・ADR-0622)
[numthreads(64, 1, 1)] void SummarizeWorld(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
    const uint32_t slot = groupId.x;
    if (slot >= g_external0)
        return;

    const MrBlock block = g_blocks[slot];
    if (block.kind != MR_BLOCK_REAL)
        return;

    GwLedgerMask liquidMask;
    liquidMask.speciesLimit = g_external1;
    liquidMask.base = 0;
    GwLedgerMask pushedMask;
    pushedMask.speciesLimit = g_external1;
    pushedMask.base = GW_PUSHED_MASK_BASE;
    uint64_t energy = 0;
    uint64_t liquid = 0;
    uint64_t pushed = 0;
    for (uint32_t index = groupThreadId.x; index < MR_BLOCK_CELLS; index += GW_GROUP_THREADS) {
        const RxCell cell = LoadBlockCell(block, slot, index);
        energy += (uint64_t)cell.energy;
        liquid += GwMarkedAmount(liquidMask, cell);
        pushed += GwMarkedAmount(pushedMask, cell);
    }

    const uint32_t level = (uint32_t)block.level;
    const GwLevelAmount energyParts = GwSplitLevelEnergy((int64_t)energy, level);
    const GwLevelAmount liquidParts = GwSplitLevelAmount(liquid, level);
    const GwLevelAmount pushedParts = GwSplitLevelAmount(pushed, level);
    GwWaveAddWide(GW_SUMMARY_ENERGY_LOW, energyParts.whole);
    GwWaveAddWide(GW_SUMMARY_LIQUID_LOW, liquidParts.whole);
    GwWaveAddWide(GW_SUMMARY_PUSHED_LOW, pushedParts.whole);
    GwWaveAddWide(GW_SUMMARY_ENERGY_REMAINDER_LOW, energyParts.remainder);
    GwWaveAddWide(GW_SUMMARY_LIQUID_REMAINDER_LOW, liquidParts.remainder);
    GwWaveAddWide(GW_SUMMARY_PUSHED_REMAINDER_LOW, pushedParts.remainder);
    if (groupThreadId.x == 0)
        InterlockedAdd(g_worldOut[GW_SUMMARY_BLOCKS], 1u);
}

// 状態の区画 1 つの置き場 1 つ: g_external0 = 語(セル)の数・g_external1 = 最初の語の区画の中の番号・
// g_external2 = 区画の要約の最初の語(GW_SUMMARY_REGION_BASE + 2r)・g_external3 = 読み方(GW_REGION_*)。
// 語は u5(置き場の始めに結ぶ)、セルは u1 の密な並び(番号 = 添字)。1 スレッドが GW_REGION_ITEMS_PER_THREAD 個
// (グループの中で隣り合うスレッドが隣り合う語を読む)を足してから波の和
[numthreads(64, 1, 1)] void SummarizeWorldRegion(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
    const uint32_t first = groupId.x * GW_GROUP_THREADS * GW_REGION_ITEMS_PER_THREAD;
    uint32_t lane0 = 0;
    uint32_t lane1 = 0;
    for (uint32_t k = 0; k < GW_REGION_ITEMS_PER_THREAD; ++k) {
        const uint32_t item = first + (k * GW_GROUP_THREADS) + groupThreadId.x;
        if (item >= g_external0)
            break;

        const uint32_t position = g_external1 + item;
        if (g_external3 == GW_REGION_CELLS) {
            const RxCell cell = g_cells[item];
            lane0 += GwRegionCellHash(0, position, cell);
            lane1 += GwRegionCellHash(1, position, cell);
        } else {
            const uint32_t word = g_worldIn[item];
            lane0 += GwRegionWordHash(0, position, word);
            lane1 += GwRegionWordHash(1, position, word);
        }
    }

    const uint32_t sum0 = WaveActiveSum(lane0);
    const uint32_t sum1 = WaveActiveSum(lane1);
    if (!WaveIsFirstLane())
        return;

    InterlockedAdd(g_worldOut[g_external2], sum0);
    InterlockedAdd(g_worldOut[g_external2 + 1], sum1);
}
// clang-format on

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

// 箱の軸ごとのセルの数(根を x・y・z に違う数だけ並べてよい。T-1558。C++ の GpuWorldBoxCells)
uint3 GwBoxCells(LabBoxShape shape) {
    return uint3(shape.rootsX, shape.rootsY, shape.rootsZ) * MR_BLOCK_EDGE;
}

// 見る体積のブロック block(活性の印の 4³ セル)が箱 [offset, offset + boxSide) に掛かるか(軸ごと)
bool GwViewBlockInBox(uint32_t block, uint32_t offset, uint32_t boxSide) {
    const uint32_t low = block * VIEW_VOLUME_BLOCK_EDGE;

    return low + VIEW_VOLUME_BLOCK_EDGE > offset && low < offset + boxSide;
}

// 見る体積のセル 1 つの値(T-1557・ADR-0614): 温度・見る物質 3 つの量(µmol)・固い物か。箱の外は inside が偽で全部 0
struct GwViewValues {
    bool inside;
    uint32_t temperature;
    uint32_t amount0;
    uint32_t amount1;
    uint32_t amount2;
    bool solid;
};

// 葉の値の体積の重みつきの和(重み: レベル LAB_MAX_REFINE_LEVELS の細かいセル = 1、レベル 0 のセル = GW_VIEW_CELL_WEIGHT)
struct GwViewSum {
    uint64_t temperature;
    uint64_t amount0;
    uint64_t amount1;
    uint64_t amount2;
    uint32_t solidVolume;
};

FX_CONST uint32_t GW_VIEW_WEIGHT_SHIFT = 3 * LAB_MAX_REFINE_LEVELS;  // 8^LAB_MAX_REFINE_LEVELS = 64
FX_CONST uint32_t GW_VIEW_CELL_WEIGHT = 1u << GW_VIEW_WEIGHT_SHIFT;

// 葉 1 つを重み weight で足す。values が偽なら固い物かだけ(固い物の印の段。温度は求めない)。見る物質は g_external2・g_external3
void GwAddViewLeaf(inout GwViewSum sum, RxCell cell, uint32_t weight, bool values) {
    sum.solidVolume += GwIsSolidCell(cell) ? weight : 0u;
    if (!values)
        return;

    sum.temperature += (uint64_t)GwTemperature(cell) * weight;
    sum.amount0 += (uint64_t)GwAmountOf(cell, g_external2 & 0xFFFFu) * weight;
    sum.amount1 += (uint64_t)GwAmountOf(cell, g_external2 >> 16) * weight;
    sum.amount2 += (uint64_t)GwAmountOf(cell, g_external3) * weight;
}

// セル index の八分の一の中の番号(MrChildCell の local の形)
uint32_t GwLocalInOctant(uint32_t index) {
    return (MrCellX(index) & 3u) | ((MrCellY(index) & 3u) << 2) | ((MrCellZ(index) & 3u) << 4);
}

// 細かくした(本物の子に覆われた)根のセル local を覆う葉を足す。子のセル 8 つ(重み 8)のうち、さらに覆われたものは孫のセル 8 つ
// (重み 1)。細かくする印の段の数は LAB_MAX_REFINE_LEVELS = 2 まで(lab_box.hlsli の LabRefineCommandValid)なので孫は葉
void GwAddCoveredLeaves(inout GwViewSum sum, MrBlock root, uint32_t local, bool values) {
    const uint32_t child = MR_CHILD_OF(root, MrOctantOfCell(local));
    const MrBlock childBlock = g_blocks[child];
    const uint32_t childBase = GwLocalInOctant(local);
    for (uint32_t j = 0; j < 8; ++j) {
        const uint32_t index = MrChildCell(childBase, j);
        if (!MrIsCoveredCell(childBlock, index)) {
            GwAddViewLeaf(sum, LoadBlockCell(childBlock, child, index), GW_VIEW_CELL_WEIGHT >> 3, values);
            continue;
        }

        const uint32_t grand = MR_CHILD_OF(childBlock, MrOctantOfCell(index));
        const MrBlock grandBlock = g_blocks[grand];
        const uint32_t grandBase = GwLocalInOctant(index);
        for (uint32_t k = 0; k < 8; ++k)
            GwAddViewLeaf(sum, LoadBlockCell(grandBlock, grand, MrChildCell(grandBase, k)), 1u, values);
    }
}

// 見る体積のセル cellIndex(x + N(y + Nz))の値。g_external0・g_external1 は下の段と同じ。見る体積のセル = 箱のレベル 0 のセル。
// 細かくした所(覆われたレベル 0 のセル。T-1557)は覆う葉の体積の平均: 葉の量の単位は 8^-レベル µmol(同じ濃度なら同じ数。
// lab_box.hlsli)なので、数の体積の平均がレベル 0 のセルの量(µmol)。温度は体積の平均(熱容量の重みは付けない = 見るだけの値・
// 世界には返さない)。固い物は体積の半分以上が固い物の葉。覆われていないセルは前と同じ値(重み × 64 ÷ 64)
GwViewValues GwLoadViewValues(uint32_t cellIndex, bool values) {
    const uint32_t side = g_external0 & 0xFFu;
    const uint32_t x = cellIndex % side;
    const uint32_t y = (cellIndex / side) % side;
    const uint32_t z = cellIndex / (side * side);
    const uint32_t offsetX = (g_external0 >> 8) & 0xFFu;
    const uint32_t offsetY = (g_external0 >> 16) & 0xFFu;
    const uint32_t offsetZ = g_external0 >> 24;
    const LabBoxShape shape = LabUnpackShape(g_external1);
    const uint3 boxCells = GwBoxCells(shape);
    const bool inside = x >= offsetX && y >= offsetY && z >= offsetZ && x - offsetX < boxCells.x &&
                        y - offsetY < boxCells.y && z - offsetZ < boxCells.z;
    GwViewValues result = (GwViewValues)0;
    if (!inside)
        return result;

    const uint32_t boxX = x - offsetX;
    const uint32_t boxY = y - offsetY;
    const uint32_t boxZ = z - offsetZ;
    const uint32_t slot = LabRootSlot(shape, boxX / MR_BLOCK_EDGE, boxY / MR_BLOCK_EDGE, boxZ / MR_BLOCK_EDGE);
    const uint32_t local = MrCellIndex(boxX % MR_BLOCK_EDGE, boxY % MR_BLOCK_EDGE, boxZ % MR_BLOCK_EDGE);
    const MrBlock root = g_blocks[slot];
    GwViewSum sum = (GwViewSum)0;
    if (MrIsCoveredCell(root, local))
        GwAddCoveredLeaves(sum, root, local, values);
    else
        GwAddViewLeaf(sum, LoadBlockCell(root, slot, local), GW_VIEW_CELL_WEIGHT, values);

    result.inside = true;
    result.temperature = (uint32_t)(sum.temperature >> GW_VIEW_WEIGHT_SHIFT);
    result.amount0 = (uint32_t)(sum.amount0 >> GW_VIEW_WEIGHT_SHIFT);
    result.amount1 = (uint32_t)(sum.amount1 >> GW_VIEW_WEIGHT_SHIFT);
    result.amount2 = (uint32_t)(sum.amount2 >> GW_VIEW_WEIGHT_SHIFT);
    result.solid = 2 * sum.solidVolume >= GW_VIEW_CELL_WEIGHT;

    return result;
}

// 入口が続くので整形を止める(上の SummarizeWorld と同じ)
// clang-format off
// g_external0 = N(見る体積の 1 辺)| 箱の最小の角の見る体積のセル x << 8 | y << 16 | z << 24・g_external1 = 箱の形(LabPackShape)・
// g_external2 = 見る物質 0 | 見る物質 1 << 16・g_external3 = 見る物質 2。1 スレッド = 見る体積の 1 セル。見る体積のセル = 箱のレベル 0 のセル
// (細かくした所は覆う葉の体積の平均。GwLoadViewValues。T-1557)。箱の外のセルは 0。並びは common/gpu_world.hlsli(描画の抽出の並び。T-1500)
[numthreads(64, 1, 1)] void ExtractWorldView(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t side = g_external0 & 0xFFu;
    const uint32_t offsetX = (g_external0 >> 8) & 0xFFu;
    const uint32_t offsetY = (g_external0 >> 16) & 0xFFu;
    const uint32_t offsetZ = g_external0 >> 24;
    const uint32_t cellIndex = dispatchThreadId.x;
    if (cellIndex >= side * side * side)
        return;

    const LabBoxShape shape = LabUnpackShape(g_external1);
    const uint3 boxCells = GwBoxCells(shape);  // 見る体積は箱を囲む立方体でもよい(箱の外は印 0。T-1558)

    // --- 活性の印・物の欄(先頭のスレッドが受け持つ)---
    const uint32_t blocksPerSide = ViewVolumeBlocksPerSide(side);
    if (cellIndex < blocksPerSide * blocksPerSide * blocksPerSide) {
        const uint32_t blockX = cellIndex % blocksPerSide;
        const uint32_t blockY = (cellIndex / blocksPerSide) % blocksPerSide;
        const uint32_t blockZ = cellIndex / (blocksPerSide * blocksPerSide);
        const bool inBox = GwViewBlockInBox(blockX, offsetX, boxCells.x) &&
                           GwViewBlockInBox(blockY, offsetY, boxCells.y) && GwViewBlockInBox(blockZ, offsetZ, boxCells.z);
        g_worldOut[ViewVolumeBlockFlagsOffset(side) + cellIndex] = inBox ? 1u : 0u;
    }

    if (cellIndex == 0)
        g_worldOut[ViewVolumeBodyOffset(side)] = 0;  // 物の数(新しい世界はまだ物を持たない)

    // --- セル ---
    const uint32_t base = cellIndex * VIEW_VOLUME_CELL_WORDS;
    const GwViewValues view = GwLoadViewValues(cellIndex, true);
    g_worldOut[base] = view.temperature;
    g_worldOut[base + 1] = view.amount0;
    g_worldOut[base + 2] = view.amount1;
    g_worldOut[base + 3] = view.amount2;
}

// 固い物の印の区画(T-1441・D-733。GpuWorld が WorldFrameInput::writeSolidMark のフレームだけ ExtractWorldView の後ろに起動する)。
// g_external0・g_external1 は ExtractWorldView と同じ。1 スレッド = 印の 1 語(見る体積のセル 32 個。下位ビットが若い番号)。箱の外は 0
[numthreads(64, 1, 1)] void ExtractWorldSolidMark(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t side = g_external0 & 0xFFu;
    const uint32_t word = dispatchThreadId.x;
    if (word >= ViewVolumeSolidMarkWords(side))
        return;

    uint32_t bits = 0;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        const GwViewValues view = GwLoadViewValues((word * 32) + bit, false);
        if (view.inside && view.solid)
            bits |= 1u << bit;
    }

    g_worldOut[ViewVolumeSolidMarkOffset(side) + word] = bits;
}
// clang-format on

// --- コマンドのリング(T-1436。並びは common/gpu_world.hlsli)---

// リングの position 番目(通し番号)のコマンドの最初の語
uint32_t GwRecordWord(uint32_t position) {
    return GW_RING_HEADER_WORDS + ((position & (GW_RING_CAPACITY - 1)) * GW_COMMAND_WORDS);
}

// 刻みの前後を 32bit の語で比べる(64bit の比べを並べない。CLAUDE.md §4)。-1 = a が前・0 = 同じ・1 = a が後
int32_t GwCompareTick(uint32_t aLow, uint32_t aHigh, uint32_t bLow, uint32_t bHigh) {
    if (aHigh != bHigh)
        return aHigh < bHigh ? -1 : 1;

    if (aLow != bLow)
        return aLow < bLow ? -1 : 1;

    return 0;
}

// common/lab_box.hlsli の Blocks の約束(箱の根の枠)
struct GwBlocks {
    uint32_t unused;

    MrBlock Block(uint32_t slot) { return g_blocks[slot]; }
};

GwBlocks MakeGwBlocks() {
    GwBlocks blocks;
    blocks.unused = 0;

    return blocks;
}

// 枠 slot のセル local にコマンドを当てる(lab_box.hlsl の LabCells::Apply と同じ。一様なブロックには当てない)。当てたら true
bool GwApplyCell(uint32_t slot, uint32_t local, LabCommand command) {
    const MrBlock block = g_blocks[slot];
    if (MrIsUniform(block))
        return false;

    const uint32_t address = PageCellAddress(block.page, local);
    const RxCell before = g_cells[address];
    const RxCell after = LabApplyCommand(MakeTable(), before, command);
    g_cells[address] = after;

    // --- 改造の帳簿(T-0712): 消した中身は出・置いた中身は入(整数の原子的な足し算 = 足す順に依らない)---
    AddWorldLedgerCell(WL_REASON_EDIT, WL_DIRECTION_OUT, block.level, before);
    AddWorldLedgerCell(WL_REASON_EDIT, WL_DIRECTION_IN, block.level, after);

    return true;
}

// --- 世界の長さのコマンドを箱のセルへ直したもの(GW_COMMAND_TYPE_*。T-1500。中身は仮の世界と同じ形 = cell_edit.hlsli)---

bool GwIsBoxCellCommand(LabCommand command) {
    const uint32_t type = LabCommandType(command);

    return type == GW_COMMAND_TYPE_POKE_CELL || type == GW_COMMAND_TYPE_PLACE_CELLS;
}

CellEditPlace GwDecodePlace(LabCommand command, uint32_t speciesCount) {
    CellEditPlacePayload payload;
    FX_UNROLL
    for (uint32_t word = 0; word < CELL_EDIT_PLACE_PAYLOAD_WORDS; ++word)
        payload.words[word] = command.words[4 + word];

    return CellEditDecodePlace(payload, speciesCount);
}

// 箱のセル (x, y, z)(レベル 0)につつき・置くを当てる。当てたら true(一様なブロック・覆われたセル・入らないセルは当てない)
bool GwApplyBoxCell(LabBoxShape shape, uint32_t x, uint32_t y, uint32_t z, bool poke, CellEditPlace place) {
    const uint32_t slot = LabRootSlot(shape, x / MR_BLOCK_EDGE, y / MR_BLOCK_EDGE, z / MR_BLOCK_EDGE);
    const uint32_t local = MrCellIndex(x % MR_BLOCK_EDGE, y % MR_BLOCK_EDGE, z % MR_BLOCK_EDGE);
    const MrBlock block = g_blocks[slot];
    if (MrIsUniform(block) || MrIsCoveredCell(block, local))
        return false;

    const uint32_t address = PageCellAddress(block.page, local);
    const RxCell before = g_cells[address];
    RxCell after = before;
    if (poke) {
        after.energy = before.energy + CellEditPokeEnergy(MakeTable(), before);
    } else {
        const CellEditPlaced placed = CellEditApplyPlace(MakeTable(), before, place);
        if (placed.applied == 0)
            return false;

        after = placed.cell;
    }

    g_cells[address] = after;

    // --- 改造の帳簿(GwApplyCell と同じ。つつきの熱も明示的な湧き出し = 改造の入)---
    AddWorldLedgerCell(WL_REASON_EDIT, WL_DIRECTION_OUT, block.level, before);
    AddWorldLedgerCell(WL_REASON_EDIT, WL_DIRECTION_IN, block.level, after);

    return true;
}

// 置くの形を箱の中で切った範囲(軸ごと [begin, end))
uint32_t GwPlaceEnd(uint32_t center, uint32_t extent, uint32_t boxSide) {
    return min(CellEditPlaceEnd(center, extent), boxSide);
}

// つつき・置くを、グループのスレッドで分けて当てる(1 つのコマンドの中のセルは互いに読まない = 分け方に依らない。ADR-0125)。当てたセルの根を返す
uint64_t GwApplyBoxCellCommand(LabBoxShape shape, LabCommand command, uint32_t speciesCount, uint32_t thread) {
    const uint3 boxCells = GwBoxCells(shape);
    if (LabCommandType(command) == GW_COMMAND_TYPE_POKE_CELL) {
        const uint32_t x = command.words[4];
        const uint32_t y = command.words[5];
        const uint32_t z = command.words[6];
        const bool inside = x < boxCells.x && y < boxCells.y && z < boxCells.z;
        if (thread != 0 || !inside)
            return 0;

        const CellEditPlace unused = (CellEditPlace)0;

        return GwApplyBoxCell(shape, x, y, z, true, unused)
                   ? LabRootBit(LabRootSlot(shape, x / MR_BLOCK_EDGE, y / MR_BLOCK_EDGE, z / MR_BLOCK_EDGE))
                   : 0;
    }

    const CellEditPlace place = GwDecodePlace(command, speciesCount);
    if (place.valid == 0 || place.x >= boxCells.x || place.y >= boxCells.y || place.z >= boxCells.z)
        return 0;

    const uint32_t beginX = CellEditPlaceBegin(place.x, place.extentX);
    const uint32_t beginY = CellEditPlaceBegin(place.y, place.extentY);
    const uint32_t beginZ = CellEditPlaceBegin(place.z, place.extentZ);
    const uint32_t sizeX = GwPlaceEnd(place.x, place.extentX, boxCells.x) - beginX;
    const uint32_t sizeY = GwPlaceEnd(place.y, place.extentY, boxCells.y) - beginY;
    const uint32_t volume = sizeX * sizeY * (GwPlaceEnd(place.z, place.extentZ, boxCells.z) - beginZ);
    uint64_t touched = 0;
    for (uint32_t i = thread; i < volume; i += GW_APPLY_GROUP_THREADS) {
        const uint32_t x = beginX + (i % sizeX);
        const uint32_t y = beginY + ((i / sizeX) % sizeY);
        const uint32_t z = beginZ + (i / (sizeX * sizeY));
        if (CellEditPlaceCovers(place, x, y, z) && GwApplyBoxCell(shape, x, y, z, false, place))
            touched |= LabRootBit(LabRootSlot(shape, x / MR_BLOCK_EDGE, y / MR_BLOCK_EDGE, z / MR_BLOCK_EDGE));
    }

    return touched;
}

// 当てる空間の葉のセル(lab_box.hlsli の LabApplyToTarget と同じセルの集まり)を、グループのスレッドで分けて当てる。
// ブロックの中の範囲の通し番号 i をスレッド thread が thread, thread + 256, … と受け持つ。1 つのコマンドの中のセルは互いに読まないので、
// どのスレッドがどの順に当てても 1 スレッドで (z, y, x) の順に当てたのと同じ結果(ADR-0125 と同じ理由)。当てたセルを含む根を返す
uint64_t GwApplyToTarget(LabBoxShape shape, LabTarget target, LabCommand command, uint32_t thread) {
    uint64_t touched = 0;
    const uint32_t roots = LabRootCount(shape);
    for (uint32_t root = 0; root < roots; ++root) {
        const bool refined = MrHasRealChild(g_blocks[root]);
        for (uint32_t ordinal = 0; ordinal < LAB_SUBTREE_SLOTS; ++ordinal) {
            if (ordinal > 0 && !refined)
                break;

            const uint32_t slot = LabSubtreeSlot(MakeGwBlocks(), root, ordinal);
            if (slot == MR_NO_BLOCK)
                continue;

            const MrBlock block = g_blocks[slot];
            const LabRegion local = LabClipToBlock(block, target);
            if (local.lowX > local.highX)
                continue;

            const uint32_t sizeX = local.highX - local.lowX + 1;
            const uint32_t sizeY = local.highY - local.lowY + 1;
            const uint32_t volume = sizeX * sizeY * (local.highZ - local.lowZ + 1);
            for (uint32_t i = thread; i < volume; i += GW_APPLY_GROUP_THREADS) {
                const uint32_t x = local.lowX + (i % sizeX);
                const uint32_t y = local.lowY + ((i / sizeX) % sizeY);
                const uint32_t z = local.lowZ + (i / (sizeX * sizeY));
                const uint32_t index = MrCellIndex(x, y, z);
                if (!MrIsCoveredCell(block, index) && GwApplyCell(slot, index, command))
                    touched |= LabRootBit(root);
            }
        }
    }

    return touched;
}

// 1 つのコマンド(lab_box.hlsl の ApplyLabCommands のループの中身と同じ分け方)。speciesCount = 表の物質の数
uint64_t GwApplyCommand(LabBoxShape shape, LabCommand command, uint32_t speciesCount, uint32_t thread) {
    if (GwIsBoxCellCommand(command))
        return GwApplyBoxCellCommand(shape, command, speciesCount, thread);

    // 表を替えた印: セルは変えず、箱の根を全部つつく(T-0218)
    if (LabCommandMarksTable(command))
        return LabAllRoots(shape);

    if (LabRegionCommandValid(command, speciesCount, shape))
        return GwApplyToTarget(shape, LabRegionTarget(command), command, thread);

    const uint32_t cell = LabCommandCell(command, speciesCount, shape);
    if (cell != LAB_NO_CELL)
        return GwApplyToTarget(shape, LabCellTarget(cell), command, thread);

    return 0;
}

// つついた根の木の全部の枠を「つつかれた」にする(lab_box.hlsl の PokeRoots と同じ)
void GwPokeRoots(LabBoxShape shape, uint64_t roots) {
    for (uint32_t root = 0; root < LabRootCount(shape); ++root) {
        if (((roots >> root) & 1) == 0)
            continue;

        for (uint32_t ordinal = 0; ordinal < LAB_SUBTREE_SLOTS; ++ordinal) {
            const uint32_t slot = LabSubtreeSlot(MakeGwBlocks(), root, ordinal);
            if (slot != MR_NO_BLOCK)
                g_blocks[slot].busyTick = MR_BUSY_POKED;
        }
    }
}

// --- 出来事(T-1435。u5 = このフレームの出来事のリスト。並びは common/gpu_world.hlsli)---

// 範囲の真ん中のセルの中心(世界の mm。レベル level のセルは GW_CELL_SIZE_MM >> level)
uint32_t GwCenterMm(uint32_t low, uint32_t high, uint32_t level) {
    const uint32_t cell = (low + high) / 2;

    return ((2 * cell + 1) * GW_CELL_SIZE_MM) >> (level + 1);
}

// 当てられるコマンド(置く・温度を決める)を出来事にする。スレッド 0 だけが呼ぶ(コマンドの順に書く = 分け方に依らない)
void GwRecordEvent(LabBoxShape shape, LabCommand command, uint32_t speciesCount, uint32_t tickLow, uint32_t tickHigh) {
    LabTarget target = LabRegionTarget(command);
    bool poked = LabSetsTemperatureOnly(command);
    if (GwIsBoxCellCommand(command)) {
        // つつき・置く(T-1500): 場所は中心のセル。当てられない形(箱の外・断る中身)は出来事にしない
        const uint3 boxCells = GwBoxCells(shape);
        poked = LabCommandType(command) == GW_COMMAND_TYPE_POKE_CELL;
        const CellEditPlace place = GwDecodePlace(command, speciesCount);
        const uint32_t x = poked ? command.words[4] : place.x;
        const uint32_t y = poked ? command.words[5] : place.y;
        const uint32_t z = poked ? command.words[6] : place.z;
        if ((!poked && place.valid == 0) || x >= boxCells.x || y >= boxCells.y || z >= boxCells.z)
            return;

        target.level = 0;
        target.region.lowX = x;
        target.region.highX = x;
        target.region.lowY = y;
        target.region.highY = y;
        target.region.lowZ = z;
        target.region.highZ = z;
    } else if (!LabRegionCommandValid(command, speciesCount, shape)) {
        const uint32_t cell = LabCommandCell(command, speciesCount, shape);
        if (cell == LAB_NO_CELL)
            return;

        target = LabCellTarget(cell);
    }

    const uint32_t written = g_worldIn[GW_EVENT_COUNT];
    g_worldIn[GW_EVENT_COUNT] = written + 1;
    if (written >= GW_EVENT_CAPACITY)
        return;

    const uint32_t base = GW_EVENT_HEADER_WORDS + (written * GW_EVENT_WORDS);
    g_worldIn[base] = tickLow;
    g_worldIn[base + 1] = tickHigh;
    g_worldIn[base + 2] = poked ? GW_EVENT_POKED : GW_EVENT_PLACED;
    g_worldIn[base + 3] = LabCommandType(command);
    g_worldIn[base + 4] = command.words[2];  // sequence
    g_worldIn[base + 5] = GwCenterMm(target.region.lowX, target.region.highX, target.level);
    g_worldIn[base + 6] = GwCenterMm(target.region.lowY, target.region.highY, target.level);
    g_worldIn[base + 7] = GwCenterMm(target.region.lowZ, target.region.highZ, target.level);
}

groupshared uint32_t gs_gwTouched[2];  // グループで当てた根の印(下位・上位)

// clang-format は属性つき([numthreads])の入口が続くと並べ崩すので、ここから下(入口だけ)は整形を止める
// clang-format off
// --- フレームの始め: 新しいコマンドをリングの末尾へ(1 スレッド = 1 コマンド)---
// u4 = リング・u5 = 新しいコマンド。g_external0 = 数・g_external1 = 足す場所(末尾の通し番号。足すのは CPU の頼みだけなので CPU が知っている)。
// 容量を超えないことは CPU が守る(GpuWorld::FreeCommandSlots)
[numthreads(GW_GROUP_THREADS, 1, 1)] void EnqueueWorldCommands(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t index = dispatchThreadId.x;
    if (index == 0)
        g_worldOut[GW_RING_TAIL] = g_external1 + g_external0;

    if (index >= g_external0)
        return;

    const uint32_t destination = GwRecordWord(g_external1 + index);
    for (uint32_t word = 0; word < GW_COMMAND_WORDS; ++word)
        g_worldOut[destination + word] = g_worldIn[(index * GW_COMMAND_WORDS) + word];
}

// --- 刻みの始め: リングの先頭から番号の順に 1 つずつ当てる(1 グループ 256 スレッド。仮の世界の ApplyCommands と同じ形 = ADR-0125)---
// u4 = リング・u5 = このフレームの出来事のリスト。g_external0・1 = 刻みの下位・上位・g_external2 = 箱の形(LabPackShape)・g_external3 = 表の物質の数。
// リングは (targetTick, sequence) の昇順なので、targetTick が今の刻みを超えたら止まる。今の刻みより前のもの(CPU は渡さない。
// 戻した後の残りなど)は当てずに捨てる。コマンドの間にグループの同期(次のコマンドは前のコマンドが書いたセルを読む = 同じセルの順を保つ)。
// 全部のスレッドが同じリングの語を読むので、ループの回り方はグループの中で揃う(同期を分岐の中に置かない)
[numthreads(GW_APPLY_GROUP_THREADS, 1, 1)] void ApplyWorldCommands(uint3 groupThreadId : SV_GroupThreadID) {
    const uint32_t thread = groupThreadId.x;
    const LabBoxShape shape = LabUnpackShape(g_external2);
    const uint32_t tail = g_worldOut[GW_RING_TAIL];
    uint32_t head = g_worldOut[GW_RING_HEAD];
    if (thread == 0) {
        gs_gwTouched[0] = 0;
        gs_gwTouched[1] = 0;
    }

    GroupMemoryBarrierWithGroupSync();

    uint64_t touched = 0;
    for (uint32_t visited = 0; visited < GW_RING_CAPACITY && head != tail; ++visited) {
        const uint32_t base = GwRecordWord(head);
        const int32_t order = GwCompareTick(g_worldOut[base], g_worldOut[base + 1], g_external0, g_external1);
        if (order > 0)
            break;

        if (order == 0) {
            LabCommand command;
            FX_UNROLL
            for (uint32_t word = 0; word < LAB_COMMAND_WORDS; ++word)
                command.words[word] = g_worldOut[base + word];

            touched |= GwApplyCommand(shape, command, g_external3, thread);
            if (thread == 0)
                GwRecordEvent(shape, command, g_external3, g_external0, g_external1);
        }

        ++head;
        DeviceMemoryBarrierWithGroupSync();  // このコマンドが書いたセルを、次のコマンドの全部のスレッドが読めるように
    }

    InterlockedOr(gs_gwTouched[0], (uint32_t)touched);
    InterlockedOr(gs_gwTouched[1], (uint32_t)(touched >> 32));
    GroupMemoryBarrierWithGroupSync();
    if (thread != 0)
        return;

    g_worldOut[GW_RING_HEAD] = head;

    // --- 変えた根の木は「つつかれた」(次の刻みで全部のセルを評価し直す。multires_tree.cpp の PokeBlock)---
    GwPokeRoots(shape, (uint64_t)gs_gwTouched[0] | ((uint64_t)gs_gwTouched[1] << 32));
}
// clang-format on
