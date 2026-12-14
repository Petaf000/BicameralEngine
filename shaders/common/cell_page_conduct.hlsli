// cell_page_conduct.hlsli — 新しい世界(GpuWorld)の Pages の道の温度の伝導(T-1654 の段 4a・ADR-0655・design-gpuworld-pages §4 の段 4):
// 同じレベル(今はレベル 0 だけ)の隣どうしの面の熱の流れで、ページのセルの温度(面 C の u16・1/16 K)を毎ティック進める。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。GPU(shaders/sim/gpu_world_pages.hlsl の Conduct*)と
// CPU の参照(sim/gpu_world_pages.cpp の StepGpuWorldPagesConduction)が同じ関数を呼ぶので、結果はビット単位で同じ。
//
// データの流れ(1 ティック):
//   1. 印: 一様なページのうち、6 面の隣のセルとの面の流れが 0 でないものに印(CpcUniformNeedsPage)
//   2. 使い始める: 印の付いた一様なページを表の番号の順にプールの空きスロットへ(CpcPlanPages。尽きたら一様のまま)→ 一様の値を写す
//   3. 温度の控え: プールの全部のセルの温度をティックの初めの値として控える(隣が書き換える前の値を読むため)
//   4. 伝導: ページのセルごとに、控えの温度と面 A・B(物質と量。このティックは変わらない)から 6 面の流れを足して温度を書く(CpcConductCell)
//
// 式(木の heat_conduction.hlsli と同じ関数を呼ぶ = 二重書きしない):
//   - セルの値は体積の割合で混ぜる(空きは真空 = 熱を運ばない・持たない): 伝導率 = Σ 量 × 物質の伝導率 ÷ 60000・
//     熱容量(µJ/K)= Σ 量 × 物質の 1 単位あたりの熱容量(物質の熱の表 = sim::MakePageHeatWords。表の差し替えで写し直す)
//   - 面の流れ = HcFaceFlow(min(両側の面の係数の上限 HcFaceLimit)× ΔT。両側が同じ大きさ・逆の向き = 反対称)。温度は 1/16 K × 125 = 0.5 mK の単位で渡すので、流れは 0.5 mJ の単位
//   - 温度の変わり = ΣF × 8000 ÷ 熱容量(1/16 K)。割り切れない余りは決まった鍵の乱数で丸める(D-742 と同じ形 = cell_coarsen.hlsli の鍵。
//     最も近い整数に丸めると 0.5 m のセルの現実の伝導率では 1 ティックの変わりがほぼ 1/32 K 未満で、伝導が止まる。平均で熱は保存)
//   - 面の相手がページでない(一様のまま・無い・覆われた・箱の外)面は断熱。一様なページは 1. 2. で先に使い始めるので、断熱になるのはプールが尽きた時だけ
// 配列は決まった数の回し(FX_UNROLL)の定まった添字でだけ読む(T-0397)。浮動小数点は使わない(シミュのコード。04 §4)。
#ifndef BICAMERAL_CELL_PAGE_CONDUCT_HLSLI
#define BICAMERAL_CELL_PAGE_CONDUCT_HLSLI

#include "cell_coarsen.hlsli"
#include "cell_page_edit.hlsli"
#include "heat_conduction.hlsli"

#ifdef __cplusplus
#define CPC_NAMESPACE_BEGIN                          \
    namespace bicameral::cell_page_conduct {         \
        using namespace ::bicameral::fx;             \
        using namespace ::bicameral::cell_planes;    \
        using namespace ::bicameral::cell_table;     \
        using namespace ::bicameral::cell_page;      \
        using namespace ::bicameral::cell_coarsen;   \
        using namespace ::bicameral::cell_page_edit; \
        using namespace ::bicameral::reaction;
#define CPC_NAMESPACE_END }
#else
#define CPC_NAMESPACE_BEGIN
#define CPC_NAMESPACE_END
#endif

CPC_NAMESPACE_BEGIN

FX_CONST uint32_t CPC_SPECIES = 256;  // 物質 ID u8
FX_CONST uint32_t
    CPC_HEAT_WORDS = 2;  // 物質 1 つの熱の値: [0] 伝導率 mW/(m·K)・[1] レベル 0 の 1 単位あたりの熱容量 µJ/K
FX_CONST uint32_t CPC_HEAT_TOTAL_WORDS = CPC_SPECIES * CPC_HEAT_WORDS;
FX_CONST uint32_t CPC_TEMPERATURE_WORD = 6;              // 1 セルの 12 語の中の温度の語(面 C の頭。下 16 bit)
FX_CONST uint32_t CPC_AMOUNT_WORDS = 6;                  // 面 A・B(物質 ID・量)の語
FX_CONST uint32_t CPC_TEMPERATURE_TO_HALF_MK = 125;      // 1/16 K = 62.5 mK = 125 × 0.5 mK
FX_CONST uint64_t CPC_NANO_PER_MICRO = 1000;             // µJ/K → nJ/K(HcFaceLimit の熱容量)
FX_CONST uint64_t CPC_SIXTEENTHS_PER_FLOW_MICRO = 8000;  // ΔT(1/16 K)= ΣF(0.5 mJ)× 8000 ÷ 熱容量(µJ/K)
FX_CONST uint32_t CPC_KEY_CHANNEL = 0xC0u;               // 鍵の乱数の「何の量か」(cell_coarsen の物質の枠・温度と別)
FX_CONST uint32_t CPC_FACE_CELLS = CPT_PAGE_EDGE * CPT_PAGE_EDGE;  // ページの面 1 つのセル

// セルの熱の値(温度は 0.5 mK の単位・面の係数の上限は 2^-32 mJ/mK・熱容量は µJ/K)
struct CpcHeat {
    uint32_t temperature;
    uint32_t conductance;
    uint64_t faceLimit;
    uint64_t capacity;
};

// 隣のセル(entry が CPT_NONE なら無い = 箱の外)
struct CpcNeighbor {
    uint32_t entry;
    uint32_t cell;
};

// --- 1 セル ---

// セルの面 A・B(物質と量)と温度(1/16 K)から熱の値(Heat の約束: Conductivity(id)・Capacity(id))
template <typename Heat>
FX_FN CpcHeat CpcCellHeat(Heat heat, CpeCell cell, uint32_t temperature) {
    const CpeSlots slots = CpeUnpack(cell);
    uint64_t weighted = 0;
    uint64_t capacity = 0;
    FX_UNROLL
    for (uint32_t i = 0; i < CPE_SLOTS; ++i) {
        const uint32_t species = slots.id[i];
        const uint64_t units = species != 0 ? (uint64_t)slots.units[i] : 0;
        weighted += units * (uint64_t)heat.Conductivity(species);
        capacity += units * (uint64_t)heat.Capacity(species);
    }

    // 伝導率 = Σ ÷ 60000(空きは真空)→ コンダクタンス(0.5 m のセル = HC_CONDUCTANCE_SHIFT)
    const uint64_t conductance = (weighted / (uint64_t)CPE_UNITS_FULL) >> HC_CONDUCTANCE_SHIFT;
    CpcHeat result;
    result.temperature = temperature * CPC_TEMPERATURE_TO_HALF_MK;
    result.conductance = conductance < HC_UINT32_MAX ? (uint32_t)conductance : (uint32_t)HC_UINT32_MAX;
    result.capacity = capacity;
    result.faceLimit = HcFaceLimit(result.conductance, capacity * CPC_NANO_PER_MICRO);

    return result;
}

// 面の流れ(自分 → 隣が正・0.5 mJ)= 木の HcFaceFlow
FX_FN int64_t CpcFaceFlow(CpcHeat self, CpcHeat neighbor) {
    HcThermalCache a;
    a.temperature = self.temperature;
    a.conductance = self.conductance;
    a.faceLimit = self.faceLimit;
    HcThermalCache b;
    b.temperature = neighbor.temperature;
    b.conductance = neighbor.conductance;
    b.faceLimit = neighbor.faceLimit;

    return HcFaceFlow(a, b);
}

// 出ていく流れの和 flowOut(0.5 mJ)で温度(1/16 K)を進める。変わり = |ΣF| × 8000 ÷ 熱容量 を Q32 で出し、
// 小数の部分は鍵 key の乱数で切り上げるか決める(確率 = 小数の部分。D-742 と同じ形)。0〜65535 で止める
FX_FN uint32_t CpcNextTemperature(uint32_t temperature, int64_t flowOut, uint64_t capacity, uint32_t key) {
    if (capacity == 0 || flowOut == 0)
        return temperature;

    // |ΣF| × 16000 ≤ 6 × 熱容量 × 16000 程度なので、Q32 の商は 2^48 未満(上の 64 bit < 除数)
    FxU128 numerator;
    const uint64_t scaled = FxAbsU64(flowOut) * CPC_SIXTEENTHS_PER_FLOW_MICRO;
    numerator.hi = scaled >> 32;
    numerator.lo = scaled << 32;
    const uint64_t stepsQ32 = FxDivU128By64(numerator, capacity).quotient;
    const uint32_t whole = (uint32_t)(stepsQ32 >> 32);
    const uint32_t up = CcKeyHash(key) < (uint32_t)(stepsQ32 & HC_UINT32_MAX) ? 1u : 0u;
    const uint32_t step = whole < CPE_TEMPERATURE_MAX ? whole + up : CPE_TEMPERATURE_MAX;

    // 32 bit の符号付きで足し引きして止める(64 bit の引き算と比べを並べない。T-1078)
    const int32_t next = flowOut > 0 ? (int32_t)temperature - (int32_t)step : (int32_t)temperature + (int32_t)step;
    if (next < 0)
        return 0;

    return next > (int32_t)CPE_TEMPERATURE_MAX ? CPE_TEMPERATURE_MAX : (uint32_t)next;
}

// --- 置き場 ---

// 表のレベル 0 の番号 index(頭の語の後ろから)のページの位置
FX_FN uint32_t CpcPageX(uint32_t index, uint32_t pagesX) {
    return index % pagesX;
}

FX_FN uint32_t CpcPageZ(uint32_t index, uint32_t pagesX, uint32_t pagesZ) {
    return (index / pagesX) % pagesZ;
}

FX_FN uint32_t CpcPageY(uint32_t index, uint32_t pagesX, uint32_t pagesZ) {
    return index / (pagesX * pagesZ);
}

// 箱のレベル 0 のセル (x, y, z) の面 face(0 −x・1 +x・2 −y・3 +y・4 −z・5 +z)の隣(同じレベル 0 の表で引く。壊れた入り口は無い)
template <typename Pages>
FX_FN CpcNeighbor CpcNeighborOf(Pages pages, uint32_t x, uint32_t y, uint32_t z, uint32_t face) {
    const uint32_t axis = face / 2;
    const bool plus = (face % 2) != 0;
    const uint32_t at = axis == 0 ? x : (axis == 1 ? y : z);
    const uint32_t pagesOnAxis = axis == 0 ? pages.pagesX : (axis == 1 ? pages.pagesY : pages.pagesZ);
    CpcNeighbor neighbor;
    neighbor.entry = CPT_NONE;
    neighbor.cell = 0;
    const bool outside = plus ? at + 1 >= pagesOnAxis * CPT_PAGE_EDGE : at == 0;
    if (outside)
        return neighbor;

    const uint32_t nx = axis == 0 ? (plus ? x + 1 : x - 1) : x;
    const uint32_t ny = axis == 1 ? (plus ? y + 1 : y - 1) : y;
    const uint32_t nz = axis == 2 ? (plus ? z + 1 : z - 1) : z;
    const uint32_t entry = pages.Table(CPT_LEVELS + CptPageCoordIndex(nx / CPT_PAGE_EDGE, ny / CPT_PAGE_EDGE,
                                                                      nz / CPT_PAGE_EDGE, pages.pagesX, pages.pagesZ));
    neighbor.entry = CpeEntryValid(pages, entry) ? entry : CPT_NONE;
    neighbor.cell = CptLocalIndex(nx % CPT_PAGE_EDGE, ny % CPT_PAGE_EDGE, nz % CPT_PAGE_EDGE);

    return neighbor;
}

// ページのセルの面 A・B だけ(温度の語は読まない = 伝導の段の間に持ち主のスレッドが書く)
template <typename Pages>
FX_FN CpeCell CpcLoadAmounts(Pages pages, uint32_t slot, uint32_t cell) {
    CpeCell value;
    FX_UNROLL
    for (uint32_t word = 0; word < CPT_UNIFORM_WORDS; ++word)
        value.words[word] = word < CPC_AMOUNT_WORDS ? pages.Pool(CpePoolWord(slot, cell, word)) : 0u;

    return value;
}

// --- 1. 一様なページの印(1 つの一様なページを 64 スレッドで: facePosition = 面の上の位置 0〜63 を 6 面とも)---
// 表のレベル 0 の番号 index の一様なページの面の位置 facePosition のセルと、隣のセル(ページか一様)の面の流れが 0 でなければ true
template <typename Pages, typename Heat>
FX_FN bool CpcUniformNeedsPage(Pages pages, Heat heat, uint32_t index, uint32_t facePosition) {
    const uint32_t entry = pages.Table(CPT_LEVELS + index);
    if (!CptEntryIsUniform(entry) || !CpeEntryValid(pages, entry))
        return false;

    const CpeCell value = CpeLoadCell(pages, entry, 0);
    const CpcHeat self = CpcCellHeat(heat, value, CpeTemperature(value));
    const uint32_t originX = CpcPageX(index, pages.pagesX) * CPT_PAGE_EDGE;
    const uint32_t originY = CpcPageY(index, pages.pagesX, pages.pagesZ) * CPT_PAGE_EDGE;
    const uint32_t originZ = CpcPageZ(index, pages.pagesX, pages.pagesZ) * CPT_PAGE_EDGE;
    const uint32_t a = facePosition % CPT_PAGE_EDGE;
    const uint32_t b = facePosition / CPT_PAGE_EDGE;
    bool need = false;
    FX_UNROLL
    for (uint32_t face = 0; face < 6; ++face) {
        // 面の上の (a, b) = 残りの 2 軸の順(x の面なら y・z、y の面なら x・z、z の面なら x・y)
        const uint32_t axis = face / 2;
        const uint32_t edge = (face % 2) != 0 ? CPT_PAGE_EDGE - 1 : 0;
        const uint32_t localX = axis == 0 ? edge : a;
        const uint32_t localY = axis == 1 ? edge : (axis == 0 ? a : b);
        const uint32_t localZ = axis == 2 ? edge : b;
        const CpcNeighbor neighbor = CpcNeighborOf(pages, originX + localX, originY + localY, originZ + localZ, face);
        if (neighbor.entry == CPT_NONE)
            continue;

        const CpeCell other = CpeLoadCell(pages, neighbor.entry, neighbor.cell);
        need = need || CpcFaceFlow(self, CpcCellHeat(heat, other, CpeTemperature(other))) != 0;
    }

    return need;
}

// --- 2. 印の付いた一様なページを使い始める(1 スレッドで表の番号の順に。Flags の約束: Flag(index)・ClearFlag(index)、
// List の約束: Add(slot, uniformSlot)。セルの写しは呼ぶ側が CpeMaterializeCell で)。印は全部 0 に戻す ---
template <typename Pages, typename Flags, typename List>
FX_FN void CpcPlanPages(Pages pages, Flags flags, List list) {
    const uint32_t count = pages.pagesX * pages.pagesY * pages.pagesZ;
    uint32_t nextFree = 0;
    for (uint32_t index = 0; index < count; ++index) {
        if (flags.Flag(index) == 0)
            continue;

        flags.ClearFlag(index);
        const uint32_t tableIndex = CPT_LEVELS + index;
        const uint32_t entry = pages.Table(tableIndex);
        if (!CptEntryIsUniform(entry) || !CpeEntryValid(pages, entry))
            continue;

        while (nextFree < pages.poolPages && (pages.Side(CpSideWord(nextFree, CP_H_FLAGS)) & CP_FLAG_IN_USE) != 0)
            ++nextFree;

        // スロットが尽きたら一様のまま(その面は断熱。C-6 の数えは段 4c 以降)
        if (nextFree >= pages.poolPages)
            continue;

        for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
            pages.SetSide(CpSideWord(nextFree, word), word == CP_H_FLAGS ? CP_FLAG_IN_USE : 0u);

        pages.SetTable(tableIndex, CptMakePageEntry(nextFree));
        list.Add(nextFree, CptEntrySlot(entry));
    }
}

// --- 3. 温度の控え(スロット slot のセル 2 つ = 1 語: 下 16 bit がセル 2 × pair・上 16 bit が 2 × pair + 1)---
template <typename Pages>
FX_FN uint32_t CpcCacheWord(Pages pages, uint32_t slot, uint32_t pair) {
    const uint32_t low = pages.Pool(CpePoolWord(slot, 2 * pair, CPC_TEMPERATURE_WORD)) & 0xFFFFu;
    const uint32_t high = pages.Pool(CpePoolWord(slot, (2 * pair) + 1, CPC_TEMPERATURE_WORD)) & 0xFFFFu;

    return low | (high << 16);
}

// --- 4. 伝導(表のレベル 0 の番号 index のページのセル cell。Cache の約束: Temperature(slot, cell) = 控えの温度)---
// セルどうしは互いの温度の語を読まない(控えを読む)ので、スレッドの分け方と順に依らない。tickLow = 鍵のティック
template <typename Pages, typename Heat, typename Cache>
FX_FN void CpcConductCell(Pages pages, Heat heat, Cache cache, uint32_t index, uint32_t cell, uint32_t tickLow) {
    const uint32_t entry = pages.Table(CPT_LEVELS + index);
    if (!CptEntryIsPage(entry) || !CpeEntryValid(pages, entry))
        return;

    const uint32_t slot = CptEntrySlot(entry);
    const uint32_t temperature = cache.Temperature(slot, cell);
    const CpcHeat self = CpcCellHeat(heat, CpcLoadAmounts(pages, slot, cell), temperature);
    const uint32_t x = (CpcPageX(index, pages.pagesX) * CPT_PAGE_EDGE) + (cell % CPT_PAGE_EDGE);
    const uint32_t y = (CpcPageY(index, pages.pagesX, pages.pagesZ) * CPT_PAGE_EDGE) +
                       ((cell / CPT_PAGE_EDGE) % CPT_PAGE_EDGE);
    const uint32_t z = (CpcPageZ(index, pages.pagesX, pages.pagesZ) * CPT_PAGE_EDGE) +
                       (cell / (CPT_PAGE_EDGE * CPT_PAGE_EDGE));
    int64_t flowOut = 0;
    FX_UNROLL
    for (uint32_t face = 0; face < 6; ++face) {
        const CpcNeighbor neighbor = CpcNeighborOf(pages, x, y, z, face);
        if (!CptEntryIsPage(neighbor.entry))
            continue;

        const uint32_t neighborSlot = CptEntrySlot(neighbor.entry);
        const CpcHeat other = CpcCellHeat(heat, CpcLoadAmounts(pages, neighborSlot, neighbor.cell),
                                          cache.Temperature(neighborSlot, neighbor.cell));
        flowOut += CpcFaceFlow(self, other);
    }

    const uint32_t key = CcCoarsenKey(tickLow, (index * CELL_PAGE_CELLS) + cell, CPC_KEY_CHANNEL);
    const uint32_t next = CpcNextTemperature(temperature, flowOut, self.capacity, key);
    if (next == temperature)
        return;

    const uint32_t word = CpePoolWord(slot, cell, CPC_TEMPERATURE_WORD);
    pages.SetPool(word, (pages.Pool(word) & 0xFFFF0000u) | next);
}

CPC_NAMESPACE_END

#endif  // BICAMERAL_CELL_PAGE_CONDUCT_HLSLI
