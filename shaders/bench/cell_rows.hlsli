// cell_rows.hlsli — 反応の表の新しい行の形(design-cells §4.1)を 1 セル(中身の枠 8・量の 1.0 = 60000)に当てる関数と、
// 反応で 9 種目が出来た時の溢れの箱(§1.4 の 2)の 3 段の口。捨てる試作(T-1449 = C-4)。CPU の試験(tests/cell_rows_test.cpp)と
// GPU の測り(shaders/bench/cell_rows.hlsl)が同じ関数を呼ぶ。整数だけ(浮動小数点を使わない = shaders/common へ移せる形)。
//
// データの流れ: 作り手の行(tests/cell_rows_coverage.h の CrRowDefinition)→ ベイクと網羅の検査 → 行 3 × uint4・物質 1 × uint4 の表
//   → CrStepCell(刻みの初めのセル・隣の温度と詰まり・溢れの箱)→ 新しいセル・溢れの箱・帳簿へ出す量・待った行の数。
// 行の約束(§4.1):
//   条件 = 温度の下限〜上限(必須)・相手の物質の量の下限〜上限(任意)・面の速さ ≥ / ≤(任意。f16 の大きさのビットを整数で比べる)・
//          隣の条件 1 つ(任意: 面 1 つの温度の差か詰まり。霧 D-722)。どれも刻みの初めの値で見る(行の順に依らない)。
//   速さ = (a × 入る物 1 の残り + b) × dt × 温度の傾き(a = 残りの何割/秒・b = どれだけ/秒。片方 0 で 2 つの書き方)。端数は乱数の丸め。
//   取り合い = 各行の望む量から入る物ごとの和を出し、足りなければ同じ比で縮める(順に依らない)。
//   出る物 = 枠へ足す / 帳簿へ出す(消える。D-720)。固い・粒・液体の詰まりが u16 を超えるなら待つ。枠が無ければ一番少ない気体(この刻みに減らない物・同じなら ID の大きい方。
//   出来る物も比べる)を溢れの箱へ移す。箱が埋まっている・押し出せる気体が無い行はこの刻みは待つ(数える)。
//   熱 = 進行 1.0(60000)当たりの温度の変化(1/16 K。熱の容量で割った形)。
// 溢れの箱の口(§1.4 の 2。量はビット単位で保つ): ② 送る側が決まった面の順(+y・+x・−x・+z・−z・−y)で、その物質を持つ隣 →
//   空きの枠がある隣の最初を選ぶ(CrBoxChooseFace)→ ③ 受ける側が同じ面の順で入るだけ受ける印を立てる(CrBoxAccept)→
//   ④ 受ける側は印の包みを足し(CrBoxReceive)、送る側は相手の印を読んで箱を空ける。両側が同じ印を読むので量は消えも増えもしない。
// 呼ぶ側の約束: CR_ROW_PART(index, part)(行の 3 語のうち part)と CR_SPECIES(id)(物質の 1 語)を、C++ は下の CrTableView、
// HLSL はインクルードの前に自分のバッファで定義する。シミュの共通コードの決まり(CLAUDE.md §4)に合わせ、枠の配列は決まった数の回しで読む。
#ifndef BICAMERAL_CELL_ROWS_HLSLI
#define BICAMERAL_CELL_ROWS_HLSLI

#include "common/fixed.hlsli"

#ifdef __cplusplus
#define CR_NAMESPACE_BEGIN namespace bicameral::cell_rows {
#define CR_NAMESPACE_END }
#else
#define CR_NAMESPACE_BEGIN
#define CR_NAMESPACE_END
#endif

CR_NAMESPACE_BEGIN

#ifdef __cplusplus
struct CrWords4 {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
};

struct CrTableView {
    const CrWords4* rows;     // 行 × 3
    const CrWords4* species;  // 物質 ID(0〜255)
};

#define CR_TABLE_DECL FX_IN(CrTableView) crTable
#define CR_TABLE_ARG crTable
#define CR_ROW_PART(index, part) crTable.rows[(index) * 3u + (part)]
#define CR_SPECIES(id) crTable.species[(id)]
#else
#define CrWords4 uint4
#define CR_TABLE_DECL uint crTableUnused
#define CR_TABLE_ARG crTableUnused
#endif

// --- 定数 ---
FX_CONST uint32_t CR_SLOTS = 8;
FX_CONST uint32_t CR_FULL = 60000;  // 量の 1.0(ADR-0548 の 3)
FX_CONST uint32_t CR_CAP = 65535;   // u16 の上限(液体の溢れの余地を含む)
FX_CONST uint32_t CR_TICKS_PER_SECOND = 60;
FX_CONST uint32_t CR_COEF_ONE = 256;     // 行の量の係数の 1(Q8)
FX_CONST uint32_t CR_RATE_A_ONE = 4096;  // a の 1(= 残りの全部/秒)
FX_CONST uint32_t CR_NO_FACE = 7;
FX_CONST uint32_t CR_LEDGER_SLOTS = 4;  // 1 セル 1 刻みに帳簿へ出せる物質の数(超える行は待つ)

// 物質の語 x: 相(下 8 bit)・印(8〜15)/ y: 入る物 1 がこの物質の行の始まり(下 16)と数(上 16)/ z: 伝わりやすさ Q16 / w: 予備
FX_CONST uint32_t CR_PHASE_SOLID = 1;
FX_CONST uint32_t CR_PHASE_GRANULAR = 2;
FX_CONST uint32_t CR_PHASE_LIQUID = 3;
FX_CONST uint32_t CR_PHASE_GAS = 4;
FX_CONST uint32_t CR_SPECIES_PUSHED = 1;         // 押す物質
FX_CONST uint32_t CR_SPECIES_NEIGHBOR_ROWS = 2;  // 隣の条件を持つ行がある(呼ぶ側が隣を読むか決める)
FX_CONST uint32_t CR_SPECIES_NEIGHBOR_FILL = 4;  // 隣の詰まりの条件を持つ行がある

// 行の印(行の語 0.w の 8〜15 bit)
FX_CONST uint32_t CR_ROW_LEDGER_1 = 1;  // 出る物 1 を帳簿へ(消える)
FX_CONST uint32_t CR_ROW_LEDGER_2 = 2;
FX_CONST uint32_t CR_ROW_LEDGER_3 = 4;
FX_CONST uint32_t CR_ROW_SPEED_AT_LEAST = 8;
FX_CONST uint32_t CR_ROW_SPEED_AT_MOST = 16;
FX_CONST uint32_t CR_ROW_SPEED_GAS = 32;  // 気体の面の速さで見る(既定は液体)

// 隣の条件の何を(行の語 1.z の 16〜23 bit)
FX_CONST uint32_t CR_NEIGHBOR_NONE = 0;
FX_CONST uint32_t CR_NEIGHBOR_WARMER_AT_MOST = 1;  // 隣の温度 − 自分 ≤ 値(負 = 隣が値より冷たい)
FX_CONST uint32_t CR_NEIGHBOR_WARMER_AT_LEAST = 2;
FX_CONST uint32_t CR_NEIGHBOR_FILL_AT_MOST = 3;  // 隣の詰まり(固い・粒・液体の量の和)≤ 値
FX_CONST uint32_t CR_NEIGHBOR_FILL_AT_LEAST = 4;

// --- 型 ---
struct CrCell {
    uint32_t ids[8];           // ID の昇順・空(0)は後ろ
    uint32_t amounts[8];       // u16
    uint32_t temperature;      // 1/16 K
    uint32_t liquidSpeedBits;  // 液体の面の速さの大きさの最大(f16 の下 15 bit)
    uint32_t gasSpeedBits;
};

// 隣 6 面(+x・+y・+z・−x・−y・−z)の刻みの初めの温度と詰まり
struct CrNeighbors {
    uint32_t temperatures[6];
    uint32_t fills[6];
};

struct CrBox {
    uint32_t species;  // 0 = 空
    uint32_t amount;
    uint32_t face;  // 押し出す面(CR_NO_FACE = まだ決めていない・押し出せない)
};

struct CrRow {
    uint32_t inputs[2];
    uint32_t inputCoefs[2];
    uint32_t outputs[3];
    uint32_t outputCoefs[3];
    uint32_t flags;
    uint32_t lowTemperature;
    uint32_t highTemperature;
    uint32_t fullTemperature;
    int32_t heat;
    uint32_t partner;
    uint32_t partnerMin;
    uint32_t partnerMax;
    uint32_t neighborFace;
    uint32_t neighborWhat;
    int32_t neighborValue;
    uint32_t speedBits;
    uint32_t rateA;
    uint32_t rateB;
};

struct CrResult {
    CrCell cell;
    CrBox box;
    uint32_t ledgerSpecies[4];  // CR_LEDGER_SLOTS
    uint32_t ledgerAmounts[4];
    uint32_t rowsApplied;
    uint32_t rowsWaited;  // 箱が埋まっている・押し出せる気体が無い・帳簿の口が足りない・u16 を超える
    uint32_t evicted;     // 箱へ移した数(0 か 1)
};

// --- 小さい道具 ---
FX_FN uint32_t CrMin(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

FX_FN int32_t CrSigned16(uint32_t bits) {
    return (int32_t)(bits << 16) >> 16;
}

FX_FN uint32_t CrMix(uint32_t value) {
    value ^= value >> 16;
    value *= 0x7FEB352Du;
    value ^= value >> 15;
    value *= 0x846CA68Bu;
    value ^= value >> 16;
    return value;
}

FX_FN CrRow CrLoadRow(CR_TABLE_DECL, uint32_t index) {
    const CrWords4 w0 = CR_ROW_PART(index, 0u);
    const CrWords4 w1 = CR_ROW_PART(index, 1u);
    const CrWords4 w2 = CR_ROW_PART(index, 2u);

    CrRow row;
    row.inputs[0] = w0.x & 0xFFu;
    row.inputs[1] = (w0.x >> 8u) & 0xFFu;
    row.outputs[0] = (w0.x >> 16u) & 0xFFu;
    row.outputs[1] = w0.x >> 24u;
    row.outputs[2] = w0.w & 0xFFu;
    row.inputCoefs[0] = w0.y & 0xFFFFu;
    row.inputCoefs[1] = w0.y >> 16u;
    row.outputCoefs[0] = w0.z & 0xFFFFu;
    row.outputCoefs[1] = w0.z >> 16u;
    row.outputCoefs[2] = w0.w >> 16u;
    row.flags = (w0.w >> 8u) & 0xFFu;

    row.lowTemperature = w1.x & 0xFFFFu;
    row.highTemperature = w1.x >> 16u;
    row.fullTemperature = w1.y & 0xFFFFu;
    row.heat = CrSigned16(w1.y >> 16u);
    row.partner = w1.z & 0xFFu;
    row.neighborFace = (w1.z >> 8u) & 0xFFu;
    row.neighborWhat = (w1.z >> 16u) & 0xFFu;
    row.partnerMin = w1.w & 0xFFFFu;
    row.partnerMax = w1.w >> 16u;

    row.speedBits = w2.x & 0xFFFFu;
    row.neighborValue = CrSigned16(w2.x >> 16u);
    row.rateA = w2.y & 0xFFFFu;
    row.rateB = w2.y >> 16u;
    return row;
}

FX_FN uint32_t CrAmountOf(FX_IN(CrCell) cell, uint32_t id) {
    uint32_t amount = 0;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (id != 0u && cell.ids[slot] == id)
            amount = cell.amounts[slot];
    }

    return amount;
}

FX_FN uint32_t CrPhaseOf(CR_TABLE_DECL, uint32_t id) {
    return CR_SPECIES(id).x & 0xFFu;
}

FX_FN bool CrIsGas(CR_TABLE_DECL, uint32_t id) {
    return id != 0u && CrPhaseOf(CR_TABLE_ARG, id) == CR_PHASE_GAS;
}

// 固い・粒・液体の量の和(気体の空き = 1.0 − 詰まり)
FX_FN uint32_t CrFill(CR_TABLE_DECL, FX_IN(CrCell) cell) {
    uint32_t fill = 0;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (cell.ids[slot] != 0u && !CrIsGas(CR_TABLE_ARG, cell.ids[slot]))
            fill += cell.amounts[slot];
    }

    return fill;
}

// 枠を ID の昇順・空を後ろに並べ直す(奇偶の並べ替えの網。決まった添字だけ)。量 0 の枠は空にする
FX_FN CrCell CrNormalize(CrCell cell) {
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (cell.amounts[slot] == 0u)
            cell.ids[slot] = 0u;
        if (cell.ids[slot] == 0u)
            cell.amounts[slot] = 0u;
    }

    FX_UNROLL for (uint32_t pass = 0; pass < CR_SLOTS; ++pass) {
        FX_UNROLL for (uint32_t slot = pass & 1u; slot + 1u < CR_SLOTS; slot += 2u) {
            const uint32_t keyA = cell.ids[slot] == 0u ? 256u : cell.ids[slot];
            const uint32_t keyB = cell.ids[slot + 1u] == 0u ? 256u : cell.ids[slot + 1u];
            if (keyA > keyB) {
                const uint32_t id = cell.ids[slot];
                const uint32_t amount = cell.amounts[slot];
                cell.ids[slot] = cell.ids[slot + 1u];
                cell.amounts[slot] = cell.amounts[slot + 1u];
                cell.ids[slot + 1u] = id;
                cell.amounts[slot + 1u] = amount;
            }
        }
    }

    return cell;
}

// --- 条件と望む進行 ---
FX_FN bool CrNeighborHolds(FX_IN(CrRow) row, FX_IN(CrCell) start, FX_IN(CrNeighbors) neighbors) {
    if (row.neighborWhat == CR_NEIGHBOR_NONE)
        return true;

    if (row.neighborFace >= 6u)
        return false;

    uint32_t temperature = 0;
    uint32_t fill = 0;
    FX_UNROLL for (uint32_t face = 0; face < 6u; ++face) {
        if (face == row.neighborFace) {
            temperature = neighbors.temperatures[face];
            fill = neighbors.fills[face];
        }
    }

    const int32_t warmer = (int32_t)temperature - (int32_t)start.temperature;
    if (row.neighborWhat == CR_NEIGHBOR_WARMER_AT_MOST)
        return warmer <= row.neighborValue;
    if (row.neighborWhat == CR_NEIGHBOR_WARMER_AT_LEAST)
        return warmer >= row.neighborValue;
    if (row.neighborWhat == CR_NEIGHBOR_FILL_AT_MOST)
        return (int32_t)fill <= row.neighborValue;

    return (int32_t)fill >= row.neighborValue;
}

FX_FN bool CrConditionsHold(FX_IN(CrRow) row, FX_IN(CrCell) start, FX_IN(CrNeighbors) neighbors) {
    if (start.temperature < row.lowTemperature || start.temperature > row.highTemperature)
        return false;

    if (row.partner != 0u) {
        const uint32_t partner = CrAmountOf(start, row.partner);
        if (partner < row.partnerMin || partner > row.partnerMax)
            return false;
    }

    const uint32_t speed = (row.flags & CR_ROW_SPEED_GAS) != 0u ? start.gasSpeedBits : start.liquidSpeedBits;
    if ((row.flags & CR_ROW_SPEED_AT_LEAST) != 0u && speed < row.speedBits)
        return false;
    if ((row.flags & CR_ROW_SPEED_AT_MOST) != 0u && speed > row.speedBits)
        return false;

    return CrNeighborHolds(row, start, neighbors);
}

// 1 刻みに望む進行(入る物 1 の量で数えた値 × 256 ÷ 係数)。条件が合わない・入る物が無いなら 0
FX_FN uint32_t CrDesire(FX_IN(CrRow) row, FX_IN(CrCell) start, FX_IN(CrNeighbors) neighbors, uint32_t noise) {
    const uint32_t first = CrAmountOf(start, row.inputs[0]);
    const uint32_t second = row.inputs[1] != 0u ? CrAmountOf(start, row.inputs[1]) : CR_CAP;
    if (first == 0u || second == 0u || !CrConditionsHold(row, start, neighbors))
        return 0u;

    // (a × 残り + b)/秒 を入る物 1 の量で(a × 残り ≤ 65535² < 2^32)
    uint32_t numerator = (((row.rateA * first) >> 12u) + row.rateB) * CR_COEF_ONE;
    if (row.fullTemperature > row.lowTemperature) {
        const uint32_t span = row.fullTemperature - row.lowTemperature;
        const uint32_t above = CrMin(start.temperature - row.lowTemperature, span);
        numerator = (uint32_t)(((uint64_t)numerator * above) / span);
    }

    // 1 刻み = 1/60 秒・係数で割る。端数は乱数の丸め(同じセル・刻み・行で同じ)
    const uint32_t denominator = CR_TICKS_PER_SECOND * row.inputCoefs[0];
    uint32_t progress = numerator / denominator;
    if (noise % denominator < numerator % denominator)
        progress += 1u;

    progress = CrMin(progress, (first * CR_COEF_ONE) / row.inputCoefs[0]);
    if (row.inputs[1] != 0u)
        progress = CrMin(progress, (second * CR_COEF_ONE) / row.inputCoefs[1]);

    return progress;
}

FX_FN uint32_t CrRowNoise(uint32_t cellNoise, uint32_t rowIndex) {
    return CrMix(cellNoise ^ (rowIndex * 0x9E3779B9u));
}

// --- 出る物を置く ---
struct CrPlaced {
    CrCell cell;
    bool placed;
};

// 枠に足す(同じ物質の枠 → 空きの枠)。u16 を超える・枠が無いなら placed = false(cell は変えない)
FX_FN CrPlaced CrTryAdd(CrCell cell, uint32_t id, uint32_t amount) {
    CrPlaced result;
    result.cell = cell;
    result.placed = false;

    uint32_t emptySlot = CR_SLOTS;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (cell.ids[slot] == id && !result.placed) {
            result.placed = cell.amounts[slot] + amount <= CR_CAP;
            if (result.placed)
                result.cell.amounts[slot] = cell.amounts[slot] + amount;
            emptySlot = CR_SLOTS + 1u;  // 同じ物質の枠があれば空きは使わない
        }
        if (cell.ids[slot] == 0u && emptySlot == CR_SLOTS)
            emptySlot = slot;
    }

    if (emptySlot >= CR_SLOTS)
        return result;

    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (slot == emptySlot) {
            result.cell.ids[slot] = id;
            result.cell.amounts[slot] = amount;
        }
    }

    result.placed = true;
    return result;
}

FX_FN bool CrHasSlotFor(FX_IN(CrCell) cell, uint32_t id) {
    bool found = false;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (cell.ids[slot] == id || cell.ids[slot] == 0u)
            found = true;
    }

    return found;
}

// 帳簿の口(1 セル CR_LEDGER_SLOTS)に足す。口が足りなければ false
struct CrLedger {
    uint32_t species[4];
    uint32_t amounts[4];
};

struct CrLedgerAdded {
    CrLedger ledger;
    bool added;
};

FX_FN CrLedgerAdded CrAddLedger(CrLedger ledger, uint32_t id, uint32_t amount) {
    CrLedgerAdded result;
    result.ledger = ledger;
    result.added = false;
    FX_UNROLL for (uint32_t entry = 0; entry < CR_LEDGER_SLOTS; ++entry) {
        const bool fits = ledger.species[entry] == id || ledger.species[entry] == 0u;
        if (fits && !result.added) {
            result.ledger.species[entry] = id;
            result.ledger.amounts[entry] = ledger.amounts[entry] + amount;
            result.added = true;
        }
    }

    return result;
}

// 9 種目が出来る時に溢れの箱へ移す気体を選ぶ(§1.4 の 2)。候補 = 枠の気体のうちこの刻みに減らない物(demand 0)と、
// 出来る物 newId(気体なら)。量が一番少ない物・同じなら ID の大きい方。戻り値: 選んだ枠(0〜7)・8 = 出来る物そのもの・9 = 無い
FX_FN uint32_t CrChooseEviction(CR_TABLE_DECL, FX_IN(CrCell) cell, uint32_t consumedMask, uint32_t newId,
                                uint32_t newAmount) {
    uint32_t chosen = 9u;
    uint32_t chosenAmount = 0;
    uint32_t chosenId = 0;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        const uint32_t id = cell.ids[slot];
        const bool candidate = id != 0u && ((consumedMask >> slot) & 1u) == 0u && CrIsGas(CR_TABLE_ARG, id);
        const bool better = chosen == 9u || cell.amounts[slot] < chosenAmount ||
                            (cell.amounts[slot] == chosenAmount && id > chosenId);
        if (candidate && better) {
            chosen = slot;
            chosenAmount = cell.amounts[slot];
            chosenId = id;
        }
    }

    const bool newBetter = chosen == 9u || newAmount < chosenAmount || (newAmount == chosenAmount && newId > chosenId);
    if (CrIsGas(CR_TABLE_ARG, newId) && newBetter)
        chosen = 8u;

    return chosen;
}

// --- 1 行を当てる(入る物を引き、出る物を置く)---
struct CrApplied {
    CrCell cell;
    CrBox box;
    CrLedger ledger;
    bool applied;
    bool evicted;
};

FX_FN CrApplied CrApplyRow(CR_TABLE_DECL, FX_IN(CrRow) row, uint32_t progress, CrCell cell, CrBox box, CrLedger ledger,
                           uint32_t consumedMask) {
    CrApplied result;
    result.cell = cell;
    result.box = box;
    result.ledger = ledger;
    result.applied = false;
    result.evicted = false;

    // 入る物を引く(取り合いで縮めた進行なので足りる)。0 になった枠は空ける
    CrCell next = cell;
    FX_UNROLL for (uint32_t term = 0; term < 2u; ++term) {
        const uint32_t used = (progress * row.inputCoefs[term]) >> 8u;
        FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
            if (row.inputs[term] != 0u && next.ids[slot] == row.inputs[term]) {
                next.amounts[slot] -= CrMin(used, next.amounts[slot]);
                if (next.amounts[slot] == 0u)
                    next.ids[slot] = 0u;
            }
        }
    }

    // 出る物を置く(枠 → 帳簿 → 溢れの箱)
    CrBox nextBox = box;
    CrLedger nextLedger = ledger;
    bool evicted = false;
    bool condensedMade = false;
    FX_UNROLL for (uint32_t term = 0; term < 3u; ++term) {
        const uint32_t id = row.outputs[term];
        const uint32_t made = (progress * row.outputCoefs[term]) >> 8u;
        if (id == 0u || made == 0u)
            continue;

        if (((row.flags >> term) & 1u) != 0u) {
            const CrLedgerAdded added = CrAddLedger(nextLedger, id, made);
            if (!added.added)
                return result;
            nextLedger = added.ledger;
            continue;
        }

        if (!CrHasSlotFor(next, id)) {
            if (nextBox.species != 0u || evicted)
                return result;

            const uint32_t victim = CrChooseEviction(CR_TABLE_ARG, next, consumedMask, id, made);
            if (victim == 9u)
                return result;

            evicted = true;
            if (victim == 8u) {
                nextBox.species = id;
                nextBox.amount = made;
                nextBox.face = CR_NO_FACE;
                continue;
            }

            FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
                if (slot == victim) {
                    nextBox.species = next.ids[slot];
                    nextBox.amount = next.amounts[slot];
                    nextBox.face = CR_NO_FACE;
                    next.ids[slot] = 0u;
                    next.amounts[slot] = 0u;
                }
            }
        }

        const CrPlaced placed = CrTryAdd(next, id, made);
        if (!placed.placed)
            return result;
        next = placed.cell;
        if (!CrIsGas(CR_TABLE_ARG, id))
            condensedMade = true;
    }

    // 固い・粒・液体が増えた時は、詰まりが u16 を超えない(溢れの余地の外へは出さない。§4.1 の体積の約束)
    if (condensedMade && CrFill(CR_TABLE_ARG, next) > CR_CAP)
        return result;

    result.cell = next;
    result.box = nextBox;
    result.ledger = nextLedger;
    result.applied = true;
    result.evicted = evicted;
    return result;
}

// --- 1 セルの 1 刻み ---
// 物質ごとの行(入る物 1 がその物質の行。行 ID の順)を、枠の ID の昇順に回す = 行 ID の順。2 回回す:
// 1 回目で入る物ごとの望む量の和、2 回目で同じ比に縮めた進行を当てる(どちらも刻みの初めの値で条件と望む量を出す = 順に依らない)
FX_FN uint32_t CrRowRange(CR_TABLE_DECL, uint32_t id) {
    return id == 0u ? 0u : CR_SPECIES(id).y;
}

FX_FN CrResult CrStepCell(CR_TABLE_DECL, FX_IN(CrCell) start, FX_IN(CrNeighbors) neighbors, FX_IN(CrBox) boxIn,
                          uint32_t cellNoise) {
    // 1 回目: 入る物ごとの望む量の和(切り上げ)
    uint32_t demand[8];
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) demand[slot] = 0u;

    FX_UNROLL for (uint32_t owner = 0; owner < CR_SLOTS; ++owner) {
        const uint32_t range = CrRowRange(CR_TABLE_ARG, start.ids[owner]);
        for (uint32_t index = range & 0xFFFFu; index < (range & 0xFFFFu) + (range >> 16u); ++index) {
            const CrRow row = CrLoadRow(CR_TABLE_ARG, index);
            const uint32_t progress = CrDesire(row, start, neighbors, CrRowNoise(cellNoise, index));
            if (progress == 0u)
                continue;

            FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
                FX_UNROLL for (uint32_t term = 0; term < 2u; ++term) {
                    if (row.inputs[term] != 0u && start.ids[slot] == row.inputs[term])
                        demand[slot] += (progress * row.inputCoefs[term] + 255u) >> 8u;
                }
            }
        }
    }

    // 足りない入る物の縮め(Q16)と、この刻みに減る枠の印
    uint32_t scale[8];
    uint32_t consumedMask = 0;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        scale[slot] = demand[slot] > start.amounts[slot] ? (start.amounts[slot] << 16u) / demand[slot] : 65536u;
        if (demand[slot] != 0u)
            consumedMask |= 1u << slot;
    }

    // 2 回目: 縮めた進行を行 ID の順に当てる
    CrResult result;
    result.cell = start;
    result.box = boxIn;
    result.rowsApplied = 0;
    result.rowsWaited = 0;
    result.evicted = 0;
    CrLedger ledger;
    FX_UNROLL for (uint32_t entry = 0; entry < CR_LEDGER_SLOTS; ++entry) {
        ledger.species[entry] = 0u;
        ledger.amounts[entry] = 0u;
    }

    int64_t heatSum = 0;

    FX_UNROLL for (uint32_t owner = 0; owner < CR_SLOTS; ++owner) {
        const uint32_t range = CrRowRange(CR_TABLE_ARG, start.ids[owner]);
        for (uint32_t index = range & 0xFFFFu; index < (range & 0xFFFFu) + (range >> 16u); ++index) {
            const CrRow row = CrLoadRow(CR_TABLE_ARG, index);
            const uint32_t desire = CrDesire(row, start, neighbors, CrRowNoise(cellNoise, index));
            if (desire == 0u)
                continue;

            uint32_t rowScale = 65536u;
            FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
                const bool input = start.ids[slot] != 0u &&
                                   (start.ids[slot] == row.inputs[0] || start.ids[slot] == row.inputs[1]);
                if (input)
                    rowScale = CrMin(rowScale, scale[slot]);
            }

            const uint32_t progress = (uint32_t)(((uint64_t)desire * rowScale) >> 16u);
            if (progress == 0u)
                continue;

            const CrApplied applied = CrApplyRow(CR_TABLE_ARG, row, progress, result.cell, result.box, ledger,
                                                 consumedMask);
            if (!applied.applied) {
                result.rowsWaited += 1u;
                continue;
            }

            result.cell = applied.cell;
            result.box = applied.box;
            ledger = applied.ledger;
            result.rowsApplied += 1u;
            result.evicted += applied.evicted ? 1u : 0u;
            heatSum += (int64_t)row.heat * (int64_t)progress;
        }
    }

    // 熱(進行 1.0 = 60000 当たり。0 の向きに切る)
    const int64_t change = heatSum / (int64_t)CR_FULL;
    const int64_t temperature = (int64_t)start.temperature + change;
    result.cell.temperature = (uint32_t)(temperature < 0 ? 0 : (temperature > 65535 ? 65535 : temperature));
    result.cell = CrNormalize(result.cell);
    FX_UNROLL for (uint32_t entry = 0; entry < CR_LEDGER_SLOTS; ++entry) {
        result.ledgerSpecies[entry] = ledger.species[entry];
        result.ledgerAmounts[entry] = ledger.amounts[entry];
    }

    return result;
}

// --- 溢れの箱の 3 段の口(§1.4 の 2)---
// 押し出しの面の順 +y・+x・−x・+z・−z・−y(面の番号 +x 0・+y 1・+z 2・−x 3・−y 4・−z 5)
FX_FN uint32_t CrPushFace(uint32_t order) {
    return order == 0u ? 1u : (order == 1u ? 0u : (order == 2u ? 3u : (order == 3u ? 2u : (order == 4u ? 5u : 4u))));
}

FX_FN uint32_t CrOppositeFace(uint32_t face) {
    return face < 3u ? face + 3u : face - 3u;
}

FX_FN bool CrHasSpecies(FX_IN(CrCell) cell, uint32_t id) {
    bool found = false;
    FX_UNROLL for (uint32_t slot = 0; slot < CR_SLOTS; ++slot) {
        if (cell.ids[slot] == id)
            found = true;
    }

    return found;
}

// 隣 6 つ(present = 格子の中か)
struct CrSixCells {
    CrCell cells[6];
    uint32_t presentMask;
};

// ②: 送る側が面を選ぶ。その物質を持つ隣 → 空きの枠がある隣(どちらも気体の空きがある = 詰まり < 1.0)。無ければ CR_NO_FACE
FX_FN uint32_t CrBoxChooseFace(CR_TABLE_DECL, FX_IN(CrBox) box, FX_IN(CrSixCells) neighbors) {
    if (box.species == 0u)
        return CR_NO_FACE;

    uint32_t holder = CR_NO_FACE;
    uint32_t empty = CR_NO_FACE;
    FX_UNROLL for (uint32_t order = 0; order < 6u; ++order) {
        const uint32_t face = CrPushFace(order);
        FX_UNROLL for (uint32_t index = 0; index < 6u; ++index) {
            if (index != face || ((neighbors.presentMask >> index) & 1u) == 0u)
                continue;

            const CrCell cell = neighbors.cells[index];
            if (CrFill(CR_TABLE_ARG, cell) >= CR_FULL)
                continue;
            if (holder == CR_NO_FACE && CrHasSpecies(cell, box.species))
                holder = face;
            if (empty == CR_NO_FACE && cell.ids[CR_SLOTS - 1u] == 0u)
                empty = face;
        }
    }

    return holder != CR_NO_FACE ? holder : empty;
}

// 隣 6 つの箱(index = 受ける側から見た面。その隣の箱の face が受ける側を向いていれば包み)
struct CrSixBoxes {
    CrBox boxes[6];
};

// ③: 受ける側が同じ面の順で入るだけ受ける(u16 を超えない・枠がある)。受けた面の印(6 bit)
FX_FN uint32_t CrBoxAccept(FX_IN(CrCell) cell, FX_IN(CrSixBoxes) incoming) {
    CrCell trial = cell;
    uint32_t accepted = 0;
    FX_UNROLL for (uint32_t order = 0; order < 6u; ++order) {
        const uint32_t face = CrPushFace(order);
        FX_UNROLL for (uint32_t index = 0; index < 6u; ++index) {
            const CrBox box = incoming.boxes[index];
            if (index != face || box.species == 0u || box.face != CrOppositeFace(index))
                continue;

            const CrPlaced placed = CrTryAdd(trial, box.species, box.amount);
            if (placed.placed) {
                trial = placed.cell;
                accepted |= 1u << index;
            }
        }
    }

    return accepted;
}

// ④ 受ける側: 受けた包みを足す(③ と同じ順・同じ式なので必ず置ける)
FX_FN CrCell CrBoxReceive(CrCell cell, FX_IN(CrSixBoxes) incoming, uint32_t accepted) {
    FX_UNROLL for (uint32_t order = 0; order < 6u; ++order) {
        const uint32_t face = CrPushFace(order);
        FX_UNROLL for (uint32_t index = 0; index < 6u; ++index) {
            if (index != face || ((accepted >> index) & 1u) == 0u)
                continue;

            const CrPlaced placed = CrTryAdd(cell, incoming.boxes[index].species, incoming.boxes[index].amount);
            cell = placed.cell;
        }
    }

    return CrNormalize(cell);
}

CR_NAMESPACE_END

#endif  // BICAMERAL_CELL_ROWS_HLSLI
