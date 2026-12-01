// gpu_world.hlsl — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6・T-1434・T-1436・ADR-0557)の段。
//   EnqueueWorldCommands: フレームの新しいコマンドを u4 のコマンドのリングの末尾へ(T-1436)
//   ApplyWorldCommands:   刻みの始めに、リングの先頭からこの刻みのコマンドを 256 スレッドで当てる(T-1436。順は 1 つずつ = ADR-0125)
//   SummarizeWorld:   刻みの要約(状態のハッシュ・エネルギーの合計・本物のブロックの数)を u4 の要約の欄へ原子的な足し算で書く
//   ExtractWorldView: 見る体積(N³ の密なセル。温度 + 見る物質 3 つの量)を u4 の書き先へ書く(描画は読むだけ)
// ルート署名は多重解像度のもの(multires_bindings.hlsli。sim/gpu_multires.cpp)に、外のバッファ u4・u5 を足して使う(lab_box.hlsl と同じ形)。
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

// --- コマンドのリング(T-1436。並びは common/gpu_world.hlsli)---

// Enqueue の新しいコマンド(このフレームに CPU が写した列。GW_COMMAND_WORDS 語ずつ)
RWStructuredBuffer<uint32_t> g_worldIn : register(u5);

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
// u4 = リング。g_external0・1 = 刻みの下位・上位・g_external2 = 箱の形(LabPackShape)・g_external3 = 表の物質の数。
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
            for (uint32_t word = 0; word < LAB_COMMAND_WORDS; ++word)
                command.words[word] = g_worldOut[base + word];

            touched |= GwApplyCommand(shape, command, g_external3, thread);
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
