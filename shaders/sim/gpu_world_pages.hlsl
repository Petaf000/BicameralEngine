// gpu_world_pages.hlsl — 新しい世界(GpuWorld)の Pages の道(真実 = 48 B のページ)の入口と出口の段(T-1653・ADR-0654。
// 呼ぶ側は sim/gpu_world_page_steps.cpp。1 セルの式は common/cell_page_edit.hlsli = CPU の参照 sim/gpu_world_pages_reference.cpp と同じ関数):
//   ApplyWorldPageCommands: リングの先頭からこの刻みのコマンドを当てる(つつく・Pages の道の置く。1 グループ 256 スレッド。木の道の
//     ApplyWorldCommands と同じリング・同じ順)。1 つのコマンドの中は 1. 一様なページを使い始める(スレッド 0)→ 2. 一様の値を写す
//     → 3. セルに当てる(スレッドで分ける)。実験室の箱のコマンド(LAB_COMMAND_*)は Pages の道では当てない(段 4 以降。チケット)
//   SummarizeWorldPages: 要約の ledger(液体・押す物質 = レベル 0 のセルの体積の単位の和)。1 グループ = 表の入り口 1 つ
//   ExtractWorldPageView / ExtractWorldPageSolidMark: 見る体積(並びは common/view_volume.hlsli。量は体積の単位・温度は mK)
//   RemapWorldPages: 表の差し替えで物質 ID を名前で付け替える(プールの全部のセルと一様の値。消える物質の無い差し替えだけ)
//   ConductWorldPagesMark → ConductWorldPagesPlan → ConductWorldPagesCache → ConductWorldPages: 温度の伝導(T-1654 の段 4a・ADR-0655。
//     1 セルの式は common/cell_page_conduct.hlsli = CPU の参照 StepGpuWorldPagesConduction と同じ関数)。刻む単位の器の段の後・要約の前
// ルート署名: u0 表・u1 プール・u2 一様の値・u3 器の見出し + 密な並び・u4 出口(リング / 要約 / 見る体積)・u5 入口(出来事 / 物質の印 /
//   付け替えの表)/ 定数 8 語(0〜3 は段ごと・4 = プールのスロットの数・5 = 一様の値のスロットの数)。
//   伝導の段は u4 = 伝導の作業の置き場(GwpConduct*)・u5 = 物質の熱の表(CPC_HEAT_TOTAL_WORDS 語)。
// 浮動小数点は使わない(シミュのコード)。
#include "common/cell_page_conduct.hlsli"
#include "common/cell_page_edit.hlsli"
#include "common/gpu_world.hlsli"
#include "common/lab_box.hlsli"

cbuffer GwPageConstants : register(b0) {
    uint32_t g_constant0;
    uint32_t g_constant1;
    uint32_t g_constant2;
    uint32_t g_constant3;
    uint32_t g_poolPages;
    uint32_t g_uniformSlots;
    uint32_t g_constant6;
    uint32_t g_constant7;
};

RWStructuredBuffer<uint32_t> g_table : register(u0);
RWStructuredBuffer<uint32_t> g_pool : register(u1);
RWStructuredBuffer<uint32_t> g_uniform : register(u2);
RWStructuredBuffer<uint32_t> g_side : register(u3);
RWStructuredBuffer<uint32_t> g_worldOut : register(u4);
RWStructuredBuffer<uint32_t> g_worldIn : register(u5);

#include "sim/gpu_world_wide_add.hlsli"

// --- cell_page_edit.hlsli の約束 ---

struct GwpPages {
    uint32_t pagesX;
    uint32_t pagesY;
    uint32_t pagesZ;
    uint32_t poolPages;
    uint32_t uniformSlots;

    uint32_t Table(uint32_t index) { return g_table[index]; }
    void SetTable(uint32_t index, uint32_t value) { g_table[index] = value; }
    uint32_t Pool(uint32_t word) { return g_pool[word]; }
    void SetPool(uint32_t word, uint32_t value) { g_pool[word] = value; }
    uint32_t Uniform(uint32_t word) { return g_uniform[word]; }
    void SetUniform(uint32_t word, uint32_t value) { g_uniform[word] = value; }
    uint32_t Side(uint32_t word) { return g_side[word]; }
    void SetSide(uint32_t word, uint32_t value) { g_side[word] = value; }
};

// レベル 0 のページの数(x | y << 8 | z << 16)から(スロットの数は定数 4・5)
GwpPages MakeGwpPages(uint32_t packedPages) {
    GwpPages pages;
    pages.pagesX = packedPages & 0xFFu;
    pages.pagesY = (packedPages >> 8) & 0xFFu;
    pages.pagesZ = (packedPages >> 16) & 0xFFu;
    pages.poolPages = g_poolPages;
    pages.uniformSlots = g_uniformSlots;

    return pages;
}

// 物質の印(u5 = CPE_MASK_TOTAL_WORDS 語)
struct GwpMasks {
    uint32_t unused;

    uint32_t Mask(uint32_t word) { return g_worldIn[word]; }
};

// 付け替えの表(u5 = 今の ID → 新しい ID。limit = 今の物質の数)
struct GwpRemap {
    uint32_t limit;

    uint32_t NewId(uint32_t oldId) { return oldId < limit ? g_worldIn[oldId] : 0u; }
};

// 1 つのコマンドで使い始めた一様なページ(スロット・一様の値のスロット)
groupshared uint32_t gs_materialize[2 * CPE_MATERIALIZE_MAX];
groupshared uint32_t gs_materializeCount;

struct GwpList {
    uint32_t unused;

    uint32_t Count() { return gs_materializeCount; }

    void Add(uint32_t slot, uint32_t uniformSlot) {
        gs_materialize[2 * gs_materializeCount] = slot;
        gs_materialize[(2 * gs_materializeCount) + 1] = uniformSlot;
        gs_materializeCount = gs_materializeCount + 1;
    }
};

// --- cell_page_conduct.hlsli の約束(温度の伝導。T-1654)---
// u4 の伝導の作業の置き場(P = レベル 0 のページの数): [0, P) 一様なページの印・[P, 3P) 使い始めた (スロット, 一様の値のスロット)・
// [3P, 3P + プールのスロット × 256) 温度の控え(1 語 = セル 2 つ)。どれもティックの中だけの値(状態の区画に入れない)

uint32_t GwpLevel0Pages(GwpPages pages) {
    return pages.pagesX * pages.pagesY * pages.pagesZ;
}

struct GwpHeat {
    uint32_t unused;

    uint32_t Conductivity(uint32_t species) { return g_worldIn[species * CPC_HEAT_WORDS]; }
    uint32_t Capacity(uint32_t species) { return g_worldIn[(species * CPC_HEAT_WORDS) + 1]; }
};

struct GwpFlags {
    uint32_t unused;

    uint32_t Flag(uint32_t index) { return g_worldOut[index]; }
    void ClearFlag(uint32_t index) { g_worldOut[index] = 0; }
};

groupshared uint32_t gs_conductPlanned;

struct GwpConductList {
    uint32_t listBase;

    void Add(uint32_t slot, uint32_t uniformSlot) {
        g_worldOut[listBase + (2 * gs_conductPlanned)] = slot;
        g_worldOut[listBase + (2 * gs_conductPlanned) + 1] = uniformSlot;
        gs_conductPlanned = gs_conductPlanned + 1;
    }
};

struct GwpCache {
    uint32_t cacheBase;

    uint32_t Temperature(uint32_t slot, uint32_t cell) {
        const uint32_t word = g_worldOut[cacheBase + (slot * (CELL_PAGE_CELLS / 2)) + (cell / 2)];
        return (word >> ((cell % 2) * 16)) & 0xFFFFu;
    }
};

// --- コマンド ---

// 当てる種類か(つつく・Pages の道の置く)
bool GwpIsPageCommand(uint32_t type) {
    return type == GW_COMMAND_TYPE_POKE_CELL || type == GW_COMMAND_TYPE_PLACE_PAGE_CELLS;
}

// リングの base の語のコマンドの範囲(箱のセル。読めなければ valid = 0)
CpeRange GwpCommandRange(uint32_t base, uint32_t speciesCount, GwpPages pages) {
    const uint32_t type = g_worldOut[base + LAB_COMMAND_TYPE_WORD] & 0xFFFFu;
    const bool poke = type == GW_COMMAND_TYPE_POKE_CELL;
    CellEditPlacePayload payload;
    FX_UNROLL
    for (uint32_t word = 0; word < CELL_EDIT_PLACE_PAYLOAD_WORDS; ++word)
        payload.words[word] = g_worldOut[base + 4 + word];

    CellEditPlace place = CellEditDecodePlace(payload, speciesCount);
    place.valid = poke ? 0u : place.valid;
    CpeRange range = CpeMakeRange(poke ? 1u : 0u, payload.words[0], payload.words[1], payload.words[2], place,
                                  pages.pagesX * CPT_PAGE_EDGE, pages.pagesY * CPT_PAGE_EDGE,
                                  pages.pagesZ * CPT_PAGE_EDGE);
    range.valid = GwpIsPageCommand(type) ? range.valid : 0u;

    return range;
}

// 当てたコマンドを出来事に(スレッド 0 だけ。場所 = 中心のセルの中心の mm。木の道の GwRecordEvent と同じ並び)
void GwpRecordEvent(uint32_t base, CpeRange range, uint32_t tickLow, uint32_t tickHigh) {
    const uint32_t written = g_worldIn[GW_EVENT_COUNT];
    g_worldIn[GW_EVENT_COUNT] = written + 1;
    if (written >= GW_EVENT_CAPACITY)
        return;

    const uint32_t x = range.poke != 0 ? range.beginX : range.place.x;
    const uint32_t y = range.poke != 0 ? range.beginY : range.place.y;
    const uint32_t z = range.poke != 0 ? range.beginZ : range.place.z;
    const uint32_t event = GW_EVENT_HEADER_WORDS + (written * GW_EVENT_WORDS);
    g_worldIn[event] = tickLow;
    g_worldIn[event + 1] = tickHigh;
    g_worldIn[event + 2] = range.poke != 0 ? GW_EVENT_POKED : GW_EVENT_PLACED;
    g_worldIn[event + 3] = g_worldOut[base + LAB_COMMAND_TYPE_WORD] & 0xFFFFu;
    g_worldIn[event + 4] = g_worldOut[base + 2];  // sequence
    g_worldIn[event + 5] = ((2 * x + 1) * GW_CELL_SIZE_MM) >> 1;
    g_worldIn[event + 6] = ((2 * y + 1) * GW_CELL_SIZE_MM) >> 1;
    g_worldIn[event + 7] = ((2 * z + 1) * GW_CELL_SIZE_MM) >> 1;
}

// 属性つき([numthreads])の入口が続くと clang-format が並べ崩すので、ここから下(入口だけ)は整形を止める
// clang-format off
// g_constant0・1 = 刻みの下位・上位・g_constant2 = レベル 0 のページの数(x | y << 8 | z << 16)・g_constant3 = 表の物質の数。
// リングは (targetTick, sequence) の昇順。今の刻みより前のものは当てずに捨てる。コマンドの間・コマンドの中の段の間にグループの同期
// (全部のスレッドが同じリングの語を読むので、ループの回り方はグループの中で揃う)
[numthreads(GW_APPLY_GROUP_THREADS, 1, 1)] void ApplyWorldPageCommands(uint3 groupThreadId : SV_GroupThreadID) {
    const uint32_t thread = groupThreadId.x;
    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t speciesCount = g_constant3;
    const uint32_t tail = g_worldOut[GW_RING_TAIL];
    uint32_t head = g_worldOut[GW_RING_HEAD];
    GwpList list;
    list.unused = 0;
    for (uint32_t visited = 0; visited < GW_RING_CAPACITY && head != tail; ++visited) {
        const uint32_t base = GwRecordWord(head);
        const int32_t order = GwCompareTick(g_worldOut[base], g_worldOut[base + 1], g_constant0, g_constant1);
        if (order > 0)
            break;

        // 当てないコマンド(前の刻み・読めない)も同じ段を空で回す(同期を分岐の中に置かない)
        CpeRange range = GwpCommandRange(base, speciesCount, pages);
        range.valid = order == 0 ? range.valid : 0u;

        // --- 1. 一様なページを使い始める(スレッド 0)---
        if (thread == 0) {
            gs_materializeCount = 0;
            if (range.valid != 0) {
                CpePlanMaterialize(pages, list, range);
                GwpRecordEvent(base, range, g_constant0, g_constant1);
            }
        }

        DeviceMemoryBarrierWithGroupSync();

        // --- 2. 一様の値を写す ---
        const uint32_t copies = gs_materializeCount * CELL_PAGE_CELLS;
        for (uint32_t i = thread; i < copies; i += GW_APPLY_GROUP_THREADS) {
            const uint32_t k = i / CELL_PAGE_CELLS;
            CpeMaterializeCell(pages, gs_materialize[2 * k], gs_materialize[(2 * k) + 1], i % CELL_PAGE_CELLS);
        }

        DeviceMemoryBarrierWithGroupSync();

        // --- 3. セルに当てる ---
        const uint32_t volume = CpeRangeVolume(range);
        for (uint32_t i = thread; i < volume; i += GW_APPLY_GROUP_THREADS)
            CpeApplyRangeCell(pages, range, i);

        ++head;
        DeviceMemoryBarrierWithGroupSync();  // このコマンドが書いたセルを、次のコマンドの全部のスレッドが読めるように
    }

    if (thread == 0)
        g_worldOut[GW_RING_HEAD] = head;
}

// g_constant0 = 表の語の数・g_constant2 = レベル 0 のページの数。1 グループ = 表の入り口 1 つ(頭の語の後ろから)。
// ページは 64 スレッドが 8 セルずつ・一様の値はスレッド 0 が 512 倍。量 × 8^レベル = レベル 0 の体積の単位(Q241 の仮)
[numthreads(GW_GROUP_THREADS, 1, 1)] void SummarizeWorldPages(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
    const uint32_t index = CPT_LEVELS + groupId.x;
    if (index >= g_constant0)
        return;

    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t entry = g_table[index];
    const bool page = CptEntryIsPage(entry);
    if (!CpeEntryValid(pages, entry))
        return;

    GwpMasks masks;
    masks.unused = 0;
    uint64_t liquid = 0;
    uint64_t pushed = 0;
    if (page) {
        for (uint32_t cell = groupThreadId.x; cell < CELL_PAGE_CELLS; cell += GW_GROUP_THREADS) {
            const CpeCell value = CpeLoadCell(pages, entry, cell);
            liquid += CpeMarkedUnits(masks, value, CPE_MASK_LIQUID);
            pushed += CpeMarkedUnits(masks, value, CPE_MASK_PUSHED);
        }
    } else if (groupThreadId.x == 0) {
        const CpeCell value = CpeLoadCell(pages, entry, 0);
        liquid = (uint64_t)CpeMarkedUnits(masks, value, CPE_MASK_LIQUID) * CELL_PAGE_CELLS;
        pushed = (uint64_t)CpeMarkedUnits(masks, value, CPE_MASK_PUSHED) * CELL_PAGE_CELLS;
    }

    const uint32_t shift = 3 * CpeLevelOfIndex(pages, index);
    GwWaveAddWide(GW_SUMMARY_LIQUID_LOW, liquid << shift);
    GwWaveAddWide(GW_SUMMARY_PUSHED_LOW, pushed << shift);
    if (groupThreadId.x == 0)
        InterlockedAdd(g_worldOut[GW_SUMMARY_BLOCKS], 1u);
}

// 見る体積(木の道の ExtractWorldView と同じ並び・同じ定数の詰め方。g_constant1 = レベル 0 のページの数)
[numthreads(GW_GROUP_THREADS, 1, 1)] void ExtractWorldPageView(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t side = g_constant0 & 0xFFu;
    const uint32_t offsetX = (g_constant0 >> 8) & 0xFFu;
    const uint32_t offsetY = (g_constant0 >> 16) & 0xFFu;
    const uint32_t offsetZ = g_constant0 >> 24;
    const uint32_t cellIndex = dispatchThreadId.x;
    if (cellIndex >= side * side * side)
        return;

    GwpPages pages = MakeGwpPages(g_constant1);
    const uint32_t boxX = pages.pagesX * CPT_PAGE_EDGE;
    const uint32_t boxY = pages.pagesY * CPT_PAGE_EDGE;
    const uint32_t boxZ = pages.pagesZ * CPT_PAGE_EDGE;

    // --- 活性の印・物の欄(先頭のスレッドが受け持つ)---
    const uint32_t blocksPerSide = ViewVolumeBlocksPerSide(side);
    if (cellIndex < blocksPerSide * blocksPerSide * blocksPerSide) {
        const uint32_t lowX = (cellIndex % blocksPerSide) * VIEW_VOLUME_BLOCK_EDGE;
        const uint32_t lowY = ((cellIndex / blocksPerSide) % blocksPerSide) * VIEW_VOLUME_BLOCK_EDGE;
        const uint32_t lowZ = (cellIndex / (blocksPerSide * blocksPerSide)) * VIEW_VOLUME_BLOCK_EDGE;
        const bool inBox = lowX + VIEW_VOLUME_BLOCK_EDGE > offsetX && lowX < offsetX + boxX &&
                           lowY + VIEW_VOLUME_BLOCK_EDGE > offsetY && lowY < offsetY + boxY &&
                           lowZ + VIEW_VOLUME_BLOCK_EDGE > offsetZ && lowZ < offsetZ + boxZ;
        g_worldOut[ViewVolumeBlockFlagsOffset(side) + cellIndex] = inBox ? 1u : 0u;
    }

    if (cellIndex == 0)
        g_worldOut[ViewVolumeBodyOffset(side)] = 0;

    // --- セル(箱の外は 0)---
    const uint32_t x = cellIndex % side;
    const uint32_t y = (cellIndex / side) % side;
    const uint32_t z = cellIndex / (side * side);
    const bool inside = x >= offsetX && y >= offsetY && z >= offsetZ && x - offsetX < boxX && y - offsetY < boxY &&
                        z - offsetZ < boxZ;
    GwpMasks masks;
    masks.unused = 0;
    CpeViewValues view = (CpeViewValues)0;
    if (inside)
        view = CpeViewCell(pages, masks, x - offsetX, y - offsetY, z - offsetZ, g_constant2 & 0xFFFFu, g_constant2 >> 16, g_constant3);

    const uint32_t base = cellIndex * VIEW_VOLUME_CELL_WORDS;
    g_worldOut[base] = view.temperature;
    g_worldOut[base + 1] = view.amount0;
    g_worldOut[base + 2] = view.amount1;
    g_worldOut[base + 3] = view.amount2;
}

// 固い物の印(木の道の ExtractWorldSolidMark と同じ並び。固い物 = 相が固体の物質がセルの体積の半分以上)
[numthreads(GW_GROUP_THREADS, 1, 1)] void ExtractWorldPageSolidMark(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t side = g_constant0 & 0xFFu;
    const uint32_t offsetX = (g_constant0 >> 8) & 0xFFu;
    const uint32_t offsetY = (g_constant0 >> 16) & 0xFFu;
    const uint32_t offsetZ = g_constant0 >> 24;
    const uint32_t word = dispatchThreadId.x;
    if (word >= ViewVolumeSolidMarkWords(side))
        return;

    GwpPages pages = MakeGwpPages(g_constant1);
    GwpMasks masks;
    masks.unused = 0;
    uint32_t bits = 0;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        const uint32_t cellIndex = (word * 32) + bit;
        const uint32_t x = cellIndex % side;
        const uint32_t y = (cellIndex / side) % side;
        const uint32_t z = cellIndex / (side * side);
        const bool inside = cellIndex < side * side * side && x >= offsetX && y >= offsetY && z >= offsetZ &&
                            x - offsetX < pages.pagesX * CPT_PAGE_EDGE && y - offsetY < pages.pagesY * CPT_PAGE_EDGE &&
                            z - offsetZ < pages.pagesZ * CPT_PAGE_EDGE;
        if (inside && CpeViewCell(pages, masks, x - offsetX, y - offsetY, z - offsetZ, 0, 0, 0).solid != 0)
            bits |= 1u << bit;
    }

    g_worldOut[ViewVolumeSolidMarkOffset(side) + word] = bits;
}

// g_constant2 = 今の表の物質の数(付け替えの表の大きさ)。スロットの数は定数 4・5。
// 1 スレッド = 1 セル(プールの全部のスロットのセル → 一様の値。使っていないスロットは 0 のままなので付け替えても同じ)
[numthreads(GW_GROUP_THREADS, 1, 1)] void RemapWorldPages(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint32_t index = dispatchThreadId.x;
    const uint32_t poolCells = g_poolPages * CELL_PAGE_CELLS;
    GwpRemap remap;
    remap.limit = g_constant2;
    GwpPages pages = MakeGwpPages(0);
    if (index < poolCells) {
        const uint32_t slot = index / CELL_PAGE_CELLS;
        const uint32_t cell = index % CELL_PAGE_CELLS;
        CpeStoreCell(pages, slot, cell, CpeRemapCell(remap, CpeLoadCell(pages, CptMakePageEntry(slot), cell)));
        return;
    }

    const uint32_t uniformSlot = index - poolCells;
    if (uniformSlot >= g_uniformSlots)
        return;

    const CpeCell value = CpeRemapCell(remap, CpeLoadCell(pages, CptMakeUniformEntry(uniformSlot), 0));
    FX_UNROLL
    for (uint32_t word = 0; word < CPT_UNIFORM_WORDS; ++word)
        g_uniform[(uniformSlot * CPT_UNIFORM_WORDS) + word] = value.words[word];
}

// 温度の伝導 1. 一様なページの印(1 グループ = 表のレベル 0 の入り口 1 つ・64 スレッド = 面の上の位置)。g_constant2 = レベル 0 のページの数
[numthreads(GW_GROUP_THREADS, 1, 1)] void ConductWorldPagesMark(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t index = groupId.x;
    if (index >= GwpLevel0Pages(pages))
        return;

    GwpHeat heat;
    heat.unused = 0;
    if (CpcUniformNeedsPage(pages, heat, index, groupThreadId.x))
        InterlockedOr(g_worldOut[index], 1u);
}

// 2. 印の付いた一様なページを使い始める(1 グループ 256 スレッド。スレッド 0 が表の番号の順にスロットを取り、全部のスレッドで写す)
[numthreads(GW_APPLY_GROUP_THREADS, 1, 1)] void ConductWorldPagesPlan(uint3 groupThreadId : SV_GroupThreadID) {
    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t count = GwpLevel0Pages(pages);
    const uint32_t thread = groupThreadId.x;
    if (thread == 0) {
        gs_conductPlanned = 0;
        GwpFlags flags;
        flags.unused = 0;
        GwpConductList list;
        list.listBase = count;
        CpcPlanPages(pages, flags, list);
    }

    DeviceMemoryBarrierWithGroupSync();

    const uint32_t copies = gs_conductPlanned * CELL_PAGE_CELLS;
    for (uint32_t i = thread; i < copies; i += GW_APPLY_GROUP_THREADS) {
        const uint32_t k = i / CELL_PAGE_CELLS;
        CpeMaterializeCell(pages, g_worldOut[count + (2 * k)], g_worldOut[count + (2 * k) + 1], i % CELL_PAGE_CELLS);
    }
}

// 3. 温度の控え(1 スレッド = プールのセル 2 つ。使っていないスロットも写す = 表に依らない)
[numthreads(GW_GROUP_THREADS, 1, 1)] void ConductWorldPagesCache(uint3 dispatchThreadId : SV_DispatchThreadID) {
    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t i = dispatchThreadId.x;
    const uint32_t pairs = CELL_PAGE_CELLS / 2;
    if (i >= g_poolPages * pairs)
        return;

    g_worldOut[(3 * GwpLevel0Pages(pages)) + i] = CpcCacheWord(pages, i / pairs, i % pairs);
}

// 4. 伝導(グループ (x, y) = ページ y のセル 64 x 〜 64 x + 63。g_constant0 = ティックの下 32 bit = 鍵)
[numthreads(GW_GROUP_THREADS, 1, 1)] void ConductWorldPages(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
    GwpPages pages = MakeGwpPages(g_constant2);
    const uint32_t index = groupId.y;
    if (index >= GwpLevel0Pages(pages))
        return;

    GwpHeat heat;
    heat.unused = 0;
    GwpCache cache;
    cache.cacheBase = 3 * GwpLevel0Pages(pages);
    CpcConductCell(pages, heat, cache, index, (groupId.x * GW_GROUP_THREADS) + groupThreadId.x, g_constant0);
}
// clang-format on
