// cell_rows.hlsl — 反応の新しい行(shaders/bench/cell_rows.hlsli)を 48 B のセルの頁(8³・5 枚の面。cell_page.hlsl と同じ並び)で回し、
// 反応の段の費用を測る捨てる試作(T-1449 = C-4。design-cells §2.3 の 3「反応を ④ の終わりに」と段を分けた形の比べ)。
// 呼ぶ順と測り方は tests/gpu_cell_rows_bench.cpp。木なしの一様な格子で、全部の頁が起きて毎刻み計算する。
//
// 段(1 グループ = 1 頁 = 512 スレッド・1 スレッド = 1 セル。読みの頁 → 書きの頁):
//   CrHeat      温度の伝導だけ(C-1a と同じ式。物質の伝わりやすさは行の表の物質の語 z)。A と C を読み C を書く
//   CrHeatReact 伝導 + 反応を 1 本で(伝導した後のセルがレジスタにあるまま行を当てる)。A B C D E を読み A B C を書く
//   CrHeatReact を CR_COPY_ONLY = 1 で: 伝導 + 読み書きだけ(行を当てない。反応の計算の分 = CrHeatReact − これ)
//   CrReact     反応だけ(CrHeat の後に分けた段。readOwnC = 0 なら書きの頁の C = 伝導の後を読む。1 なら読みの頁の C = 反応だけの確かめ)
// 隣の条件: 隣の温度は刻みの初め(読みの頁の C)。詰まりは行の表の印がある時だけ隣の A B を読む。溢れの箱は 1 セル u32(物質 | 面 << 8 | 量 << 16)。
// 帳簿へ出る量は物質ごとの u32 へ(ウェーブで足してから原子的に)。行の関数は整数だけ(cell_rows.hlsli)。計測の段の外枠だけ shaders/bench/ に置く。

RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
RWByteAddressBuffer boxes : register(u2);
RWByteAddressBuffer ledger : register(u3);  // 物質 ID ごと u32
RWByteAddressBuffer stats : register(u4);   // [0] 当てた行 [1] 待った行 [2] 箱へ移した

cbuffer CrConstants : register(b0) {
    uint pagesX;
    uint pagesY;
    uint pagesZ;
    uint scene;
    uint tick;
    uint seed;
    uint readOwnC;
    uint padding;
};

#ifndef CR_COPY_ONLY
#define CR_COPY_ONLY 0
#endif

StructuredBuffer<uint4> crSpecies : register(t0);
StructuredBuffer<uint4> crRows : register(t1);
StructuredBuffer<uint> sceneIds : register(t2);  // 場面の物質 ID(gpu_cell_rows_bench.cpp の SceneSpecies の順)

#define CR_ROW_PART(index, part) crRows[(index) * 3u + (part)]
#define CR_SPECIES(id) crSpecies[(id)]
#include "bench/cell_rows.hlsli"

static const uint CR_PAGE_BYTES = 24576;
static const uint CR_PLANE_A = 0;
static const uint CR_PLANE_B = 4096;
static const uint CR_PLANE_C = 12288;
static const uint CR_PLANE_D = 16384;
static const uint CR_PLANE_E = 20480;

static const int3 CR_FACE_OFFSETS[6] = {int3(1, 0, 0),  int3(0, 1, 0),  int3(0, 0, 1),
                                        int3(-1, 0, 0), int3(0, -1, 0), int3(0, 0, -1)};

// --- 番地 ---
uint3 CellsSize() {
    return uint3(pagesX, pagesY, pagesZ) * 8u;
}

uint CellSlot(uint3 cell) {
    const uint3 page = cell >> 3u;
    const uint3 local = cell & 7u;
    return ((page.z * pagesY + page.y) * pagesX + page.x) * 512u + (local.z * 8u + local.y) * 8u + local.x;
}

uint PlaneAddress(uint slot, uint plane, uint stride) {
    return (slot >> 9u) * CR_PAGE_BYTES + plane + (slot & 511u) * stride;
}

bool Inside(int3 cell) {
    return all(cell >= 0) && all(cell < (int3)CellsSize());
}

// --- セルの読み書き ---
CrCell UnpackCell(uint2 ids, uint4 amounts, uint temperature) {
    CrCell cell;
    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        const uint idWord = slot < 4u ? ids.x : ids.y;
        const uint amountWord = slot < 2u ? amounts.x : (slot < 4u ? amounts.y : (slot < 6u ? amounts.z : amounts.w));
        cell.ids[slot] = (idWord >> ((slot & 3u) * 8u)) & 0xFFu;
        cell.amounts[slot] = (amountWord >> ((slot & 1u) * 16u)) & 0xFFFFu;
    }

    cell.temperature = temperature & 0xFFFFu;
    cell.liquidSpeedBits = 0;
    cell.gasSpeedBits = 0;
    return cell;
}

CrCell LoadCell(RWByteAddressBuffer pages, uint slot) {
    return UnpackCell(pages.Load2(PlaneAddress(slot, CR_PLANE_A, 8u)), pages.Load4(PlaneAddress(slot, CR_PLANE_B, 16u)),
                      pages.Load(PlaneAddress(slot, CR_PLANE_C, 8u)));
}

uint SpeedBits(uint2 faces) {
    return max(max(faces.x & 0x7FFFu, (faces.x >> 16u) & 0x7FFFu), faces.y & 0x7FFFu);
}

void StoreCell(uint slot, CrCell cell, uint cWordHigh, uint cWordY) {
    uint2 ids = uint2(0, 0);
    uint4 amounts = uint4(0, 0, 0, 0);
    [unroll] for (uint slot8 = 0; slot8 < 8u; ++slot8) {
        const uint idBits = cell.ids[slot8] << ((slot8 & 3u) * 8u);
        const uint amountBits = cell.amounts[slot8] << ((slot8 & 1u) * 16u);
        if (slot8 < 4u)
            ids.x |= idBits;
        else
            ids.y |= idBits;
        if (slot8 < 2u)
            amounts.x |= amountBits;
        else if (slot8 < 4u)
            amounts.y |= amountBits;
        else if (slot8 < 6u)
            amounts.z |= amountBits;
        else
            amounts.w |= amountBits;
    }

    pagesWrite.Store2(PlaneAddress(slot, CR_PLANE_A, 8u), ids);
    pagesWrite.Store4(PlaneAddress(slot, CR_PLANE_B, 16u), amounts);
    pagesWrite.Store2(PlaneAddress(slot, CR_PLANE_C, 8u), uint2(cWordHigh | cell.temperature, cWordY));
}

CrBox LoadBox(uint slot) {
    const uint word = boxes.Load(slot * 4u);
    CrBox box;
    box.species = word & 0xFFu;
    box.face = (word >> 8u) & 0xFFu;
    box.amount = word >> 16u;
    return box;
}

// --- 帳簿と数え(ウェーブで足してから 1 回の原子的な足し算)---
void AddLedger(uint species, uint amount) {
    if (WaveActiveAllEqual(species)) {
        const uint sum = WaveActiveSum(amount);
        if (WaveIsFirstLane() && species != 0u && sum != 0u)
            ledger.InterlockedAdd(species * 4u, sum);
        return;
    }

    if (species != 0u && amount != 0u)
        ledger.InterlockedAdd(species * 4u, amount);
}

void AddStats(CrResult result) {
    const uint applied = WaveActiveSum(result.rowsApplied);
    const uint waited = WaveActiveSum(result.rowsWaited);
    const uint evicted = WaveActiveSum(result.evicted);
    if (!WaveIsFirstLane())
        return;
    if (applied != 0u)
        stats.InterlockedAdd(0, applied);
    if (waited != 0u)
        stats.InterlockedAdd(4, waited);
    if (evicted != 0u)
        stats.InterlockedAdd(8, evicted);
}

// --- 反応(伝導の後のセルに)---
uint SpeciesFlags(CrCell cell) {
    uint flags = 0;
    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        if (cell.ids[slot] != 0u)
            flags |= (crSpecies[cell.ids[slot]].x >> 8u) & 0xFFu;
    }

    return flags;
}

// 隣の詰まり(印がある時だけ)。隣の温度は呼ぶ側が入れる
CrNeighbors NeighborFills(uint3 cell, CrNeighbors neighbors, uint flags) {
    const uint crTableUnused = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        neighbors.fills[face] = 0u;
        const int3 neighbor = (int3)cell + CR_FACE_OFFSETS[face];
        if ((flags & CR_SPECIES_NEIGHBOR_FILL) != 0u && Inside(neighbor))
            neighbors.fills[face] = CrFill(CR_TABLE_ARG, LoadCell(pagesRead, CellSlot((uint3)neighbor)));
    }

    return neighbors;
}

void React(uint3 cell, uint slot, CrCell start, CrNeighbors neighbors, uint cWordHigh, uint cWordY) {
    const uint crTableUnused = 0;
    start.liquidSpeedBits = SpeedBits(pagesRead.Load2(PlaneAddress(slot, CR_PLANE_E, 8u)));
    start.gasSpeedBits = SpeedBits(pagesRead.Load2(PlaneAddress(slot, CR_PLANE_D, 8u)));
    neighbors = NeighborFills(cell, neighbors, SpeciesFlags(start));

    const uint noise = CrMix(slot ^ (tick * 0x632BE5ABu) ^ seed);
#if CR_COPY_ONLY
    // 読み書きだけの比べ(行を当てない。④ に反応を入れた時の読み書きの分を測る)
    const CrBox box = LoadBox(slot);
    StoreCell(slot, start, cWordHigh, cWordY);
    boxes.Store(slot * 4u, box.species | (box.face << 8u) | (box.amount << 16u) | (noise & neighbors.fills[0]));
#else
    const CrResult result = CrStepCell(CR_TABLE_ARG, start, neighbors, LoadBox(slot), noise);
    StoreCell(slot, result.cell, cWordHigh, cWordY);
    boxes.Store(slot * 4u, result.box.species | (result.box.face << 8u) | (result.box.amount << 16u));
    [unroll] for (uint entry = 0; entry < CR_LEDGER_SLOTS; ++entry)
        AddLedger(result.ledgerSpecies[entry], result.ledgerAmounts[entry]);
    AddStats(result);
#endif
}

// 隣の温度(刻みの初め)。格子の外は自分と同じ
CrNeighbors NeighborTemperatures(uint3 cell, uint ownTemperature) {
    CrNeighbors neighbors;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        const int3 neighbor = (int3)cell + CR_FACE_OFFSETS[face];
        neighbors.temperatures[face] = Inside(neighbor)
                                           ? pagesRead.Load(PlaneAddress(CellSlot((uint3)neighbor), CR_PLANE_C, 8u)) &
                                                 0xFFFFu
                                           : ownTemperature;
        neighbors.fills[face] = 0u;
    }

    return neighbors;
}

// --- 初め ---
uint Hash(uint3 cell) {
    uint h = cell.x * 0x8DA6B343u ^ cell.y * 0xD8163841u ^ cell.z * 0xCB1AB31Fu ^ seed;
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    return h;
}

// 場面: 0 反応しないセル(地面 + 水・293 K)/ 1 燃えるセル(7 種・900 K)/ 2 森の火(16 に 1 つ燃える・16 に 1 つ 9 種目が出来る)/
//       3 空気だけ(中身 0)
CrCell SceneCell(uint3 cell) {
    CrCell result = UnpackCell(uint2(0, 0), uint4(0, 0, 0, 0), 4688u);
    if (scene == 3u)
        return result;

    const uint h = Hash(cell);
    if (scene == 2u && (h & 15u) == 1u) {
        // 9 種目が出来るセル: 灰の無い 8 種(燃えると灰が出来る → 減らない気体 = 湯気を溢れの箱へ・箱が埋まれば待つ)
        const uint crowded[8] = {2u, 4u, 5u, 6u, 7u, 8u, 9u, 10u};
        [unroll] for (uint slot = 0; slot < 8u; ++slot) {
            result.ids[slot] = sceneIds[crowded[slot]];
            result.amounts[slot] = 3000u + ((h >> slot) & 255u) * 8u;
        }

        result.temperature = 14400u;
        return CrNormalize(result);
    }

    const bool burning = scene == 1u || (scene == 2u && (h & 15u) == 0u);
    if (!burning) {
        result.ids[0] = sceneIds[0];  // 粒の土
        result.amounts[0] = 30000u + (h >> 8u) % 2000u;
        result.ids[1] = sceneIds[1];  // 水
        result.amounts[1] = 20000u;
        result.temperature = 4688u + (h >> 20u) % 64u;
        return CrNormalize(result);
    }

    const uint amounts[7] = {20000u, 2000u, 3000u, 2000u, 1500u, 500u, 20000u};
    [unroll] for (uint slot = 0; slot < 7u; ++slot) {
        result.ids[slot] = sceneIds[2u + slot];  // 木・灰・煙・湯気・燃える気体・毒・酸素の不足
        result.amounts[slot] = amounts[slot] + (h >> slot) % 256u;
    }

    result.temperature = 14400u + (h >> 20u) % 160u;  // 900 K 前後
    return CrNormalize(result);
}

[numthreads(8, 8, 8)] void CrInit(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const CrCell init = SceneCell(cell);
    StoreCell(slot, init, 0u, 0u);
    pagesWrite.Store2(PlaneAddress(slot, CR_PLANE_D, 8u), uint2(0, 0));
    pagesWrite.Store2(PlaneAddress(slot, CR_PLANE_E, 8u), uint2(0, 0));
    pagesRead.Store2(PlaneAddress(slot, CR_PLANE_A, 8u), pagesWrite.Load2(PlaneAddress(slot, CR_PLANE_A, 8u)));
    pagesRead.Store4(PlaneAddress(slot, CR_PLANE_B, 16u), pagesWrite.Load4(PlaneAddress(slot, CR_PLANE_B, 16u)));
    pagesRead.Store2(PlaneAddress(slot, CR_PLANE_C, 8u), pagesWrite.Load2(PlaneAddress(slot, CR_PLANE_C, 8u)));
    pagesRead.Store2(PlaneAddress(slot, CR_PLANE_D, 8u), uint2(0, 0));
    pagesRead.Store2(PlaneAddress(slot, CR_PLANE_E, 8u), uint2(0, 0));
    boxes.Store(slot * 4u, 0u);
    if (cell.y == 0u && cell.z == 0u && cell.x < 256u)
        ledger.Store(cell.x * 4u, 0u);
    if (cell.y == 0u && cell.z == 0u && cell.x < 64u)
        stats.Store(cell.x * 4u, 0u);
}

// --- 段 ---
// 伝導(C-1a と同じ形: k = 両側の小さい方・6 面の重みの和 ≤ 7/8)。隣の温度を返す
int Conduct(uint3 cell, uint slot, uint temperature, out CrNeighbors neighbors) {
    const uint k = crSpecies[pagesRead.Load(PlaneAddress(slot, CR_PLANE_A, 8u)) & 0xFFu].z;
    int delta = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        neighbors.temperatures[face] = temperature;
        neighbors.fills[face] = 0u;
        const int3 neighbor = (int3)cell + CR_FACE_OFFSETS[face];
        if (!Inside(neighbor))
            continue;

        const uint neighborSlot = CellSlot((uint3)neighbor);
        const uint kn = crSpecies[pagesRead.Load(PlaneAddress(neighborSlot, CR_PLANE_A, 8u)) & 0xFFu].z;
        const uint tn = pagesRead.Load(PlaneAddress(neighborSlot, CR_PLANE_C, 8u)) & 0xFFFFu;
        neighbors.temperatures[face] = tn;
        delta += (int)min(k, kn) * ((int)tn - (int)temperature);
    }

    return clamp((int)temperature + ((delta + 32768) >> 16), 0, 65535);
}

[numthreads(8, 8, 8)] void CrHeat(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, CR_PLANE_C, 8u));
    CrNeighbors neighbors;
    const int next = Conduct(cell, slot, c.x & 0xFFFFu, neighbors);
    pagesWrite.Store2(PlaneAddress(slot, CR_PLANE_C, 8u), uint2((c.x & 0xFFFF0000u) | (uint)next, c.y));
}

    [numthreads(8, 8, 8)] void CrHeatReact(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, CR_PLANE_C, 8u));
    CrNeighbors neighbors;
    const int next = Conduct(cell, slot, c.x & 0xFFFFu, neighbors);

    CrCell start = LoadCell(pagesRead, slot);
    start.temperature = (uint)next;
    React(cell, slot, start, neighbors, c.x & 0xFFFF0000u, c.y);
}

[numthreads(8, 8, 8)] void CrReact(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const uint2 c = readOwnC != 0u ? pagesRead.Load2(PlaneAddress(slot, CR_PLANE_C, 8u))
                                   : pagesWrite.Load2(PlaneAddress(slot, CR_PLANE_C, 8u));
    CrCell start = LoadCell(pagesRead, slot);
    start.temperature = c.x & 0xFFFFu;
    React(cell, slot, start, NeighborTemperatures(cell, start.temperature), c.x & 0xFFFF0000u, c.y);
}
