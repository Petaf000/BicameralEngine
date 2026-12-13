// gpu_world.hlsli — 新しい世界の骨組み GpuWorld(engine/src/sim/gpu_world。R-6・T-1434・ADR-0557)の GPU と CPU が共有する並びと混ぜ方。
// HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。段そのものは shaders/sim/gpu_world.hlsl。
//
// 刻みの要約(1 刻み GW_SUMMARY_WORDS 語。フレームの i 番目の刻みは i × GW_SUMMARY_WORDS 語から。段は整数の原子的な足し算だけで書く。T-1435):
//   [0..1] エネルギーの合計の下位・上位(mJ の和の mod 2^64。下位の桁上がりは段が上位へ足す)
//   [2..3] 液体の量の合計の下位・上位(表の相が液体の物質の µmol の和。D-709 の帳簿の量)
//          どちらもレベル 0 の単位の整数部。細かいレベルのセル(単位 8^-k)の余りは [32..35](T-1582・ADR-0619。GwSplitLevelAmount)
//   [4] 本物のブロックの数(今は全部を刻むので = 計算したブロックの数)
//   [5..7] C-6 の計器(T-1565・ADR-0607。セルのページの器を持つ世界だけ。持たなければ 0): 粗くした段の数・このティックに断った要求の数・
//          制御がしたこと(common/cell_coarsen.hlsli の CC_CHANGE_*)。書くのは gpu_world_cell_pages.hlsl の GwCellCoarsenControl(足し算でなく書く)
//   [8..] 状態の区画ごとの要約(区画 r は GW_SUMMARY_REGION_BASE + 2r から 2 語 = 2 つの道)。区画の並びは CPU の状態の区画の一覧
//         (sim/multires_state.h の VisitNestState)のうちハッシュに入るもの。区画の値は語(セルの区画はセル)ごとの混ぜた値の和
//         (足す順に依らない = 同じ機械で同じ値。D-709)。CPU が区画の一覧の順に混ぜて 1 つの状態のハッシュにする(GpuWorld::ReadFrame)
//   [32..33] エネルギーの余りの下位・上位・[34..35] 液体の量の余りの下位・上位(8^-GW_SUMMARY_REMAINDER_LEVEL の単位。細かくしない世界は 0。
//         CPU が GwJoinLevelAmount で整数部に足す = 本当の和の切り捨て。T-1582・ADR-0619)
//   [36..37] 押す物質の量の合計の下位・上位(表の押す物質〔パッケージの pushed。D-701〕の µmol の和。D-709 の帳簿の量。液体と同じ数え方)
//   [38..39] 押す物質の量の余りの下位・上位(8^-GW_SUMMARY_REMAINDER_LEVEL の単位。T-1596・ADR-0622)
//   [40..41] 体のエネルギーの合計の下位・上位(mJ。体ごとの帳簿の和。D-708 の土台なので D-709 で特に厳しく守る = CPU の参照と差 0)。
//         口だけ(T-1596・ADR-0622): 体の状態はまだ無い。体の段が入ったら、その段が体ごとの帳簿の合計を GwAddWide で足す
//         (セルではないのでレベルの余りは無い)。体を持たない世界は 0
//   [42..43] 物の状態のハッシュの下位・上位(T-1685・ADR-0659。物を持つ世界だけ。仮の世界と同じ式 = PxHashBody を物の番号の順に。
//         書くのは gpu_world_bodies.hlsl の SummarizeWorldBodies〔足し算でなく書く〕)。物を持たない世界は 0 = 世界のハッシュは前と同じ
// コマンドのリング(T-1436。GpuWorld が持つ UAV。仮の世界の commandQueue と同じ形。段は gpu_world.hlsl の EnqueueWorldCommands・ApplyWorldCommands):
//   見出し GW_RING_HEADER_WORDS 語([0] 先頭 = 次に当てるコマンドの通し番号・[1] 末尾 = 次に足す通し番号。通し番号は 2^32 で一周)
//   + GW_RING_CAPACITY 個 × GW_COMMAND_WORDS 語(sim::Command の 64 バイト。場所は通し番号 & (容量 - 1))。
//   並びは (targetTick, sequence) の昇順(足す CPU が守る)。足すのは CPU の頼みで Enqueue だけ・先頭を進めるのは Apply だけ。
//   保存点から戻す時は見出しを 0 にして(先頭 = 末尾)待っていたコマンドを捨てる(R-8a・T-1512。呼ぶ側が戻した刻みからのコマンドを足し直す)
// 保存点の置き場(T-1512・ADR-0583。段は shaders/sim/gpu_world_save.hlsl。全部で 1 つの UAV。語の数は GwSaveStoreWords):
//   世界の状態(GpuMultires::SaveSpans の置き場を順に並べた列)を GW_SAVE_CHUNK_WORDS 語のチャンクに切り、保存点ごとに「チャンク → プールのスロット」の表を持つ。
//   写す時は前の保存点(参照)の同じチャンクと比べ、同じならスロットを共有(参照の数 + 1)、違えば空きのスタックから新しいスロットを取って写す
//   = 変わったチャンクだけ VRAM を使う。保存点を捨てると参照の数を減らし、0 になったスロットを空きへ返す。スロットの場所は原子的な取り合いで
//   決まる(順は決まらない)が、戻す時は表を引くので世界の結果に効かない(D-709)。プールが尽きたら、その保存点は失敗の印を立てる(戻れない)。
//   [0, GW_SAVE_HEADER_WORDS) 見出し: [0] プールのスロットの数 [1] 状態のチャンクの数 [2] 保存点の数 [3] 空きのスタックの頂(int。写す段が負まで下げ、
//     締めの段が 0 に戻す)[4] 使っているスロットの数(締めの段が書く)[GW_SAVE_FAILED_BASE + 保存点] 失敗の印
//   → 表(保存点 × チャンク。スロット番号か GW_SAVE_NO_SLOT)→ スロットごとの参照の数 → 空きのスタック → プール(スロット × GW_SAVE_CHUNK_WORDS 語)
// 出来事のリスト(T-1435。フレームの枠ごと。当てる段 ApplyWorldCommands がコマンドの順に書く = 分け方に依らない):
//   見出し GW_EVENT_HEADER_WORDS 語([0] 書こうとした数。容量を超えた分は書かずに数えるだけ)+ GW_EVENT_CAPACITY 個 × GW_EVENT_WORDS 語
//   [0..1] 刻みの下位・上位 [2] 種類(GW_EVENT_*)[3] コマンドの種類 [4] コマンドの番号(sequence)[5..7] 場所 x・y・z(世界の mm。int32)
// 見る体積(描画の抽出の並び = common/view_volume.hlsli の並びを 1 辺 N で書いたもの。区画の先頭は ViewVolume*。T-1500・T-1572):
//   [0, N³ × 4) セルごと VIEW_VOLUME_CELL_WORDS 語(セルの番号 = x + N × (y + N × z)): [0] 温度(mK)[1..3] 見る物質 3 つの量(µmol。uint32 で飽和)。箱の外のセルは 0
//   → (N / 4)³ 語 ブロック(4³ セル)ごとの活性の印(箱に掛かるブロックは 1)→ 物の欄(物の数 0 だけ書く)
//   → 固い物の印(N³ / 32 語。GpuWorldOptions::viewSolidMark = エディタの時だけ持ち、WorldFrameInput::writeSolidMark のフレームだけ書く。
//     1 セル 1 ビット。物とみなすのは GwIsSolidCell。T-1441・D-733)
// 世界の長さのコマンド(sim/world_command.h)は、GpuWorld が CPU で箱のセルの形へ直してリングへ足す(T-1500。中身は仮の世界と同じ形 = 同じ筆の運びで同じセル):
//   GW_COMMAND_TYPE_POKE_CELL: payload [0..2] 箱のセル x・y・z(つつき = 約 2700 K 温める熱を足す。cell_edit.hlsli の CellEditPokeEnergy)
//   GW_COMMAND_TYPE_PLACE_CELLS: payload = common/cell_edit.hlsli の置く形(中心は箱のセル。量は 1 セルあたり)
#ifndef BICAMERAL_GPU_WORLD_HLSLI
#define BICAMERAL_GPU_WORLD_HLSLI

#include "reaction.hlsli"
#include "view_volume.hlsli"

#ifdef __cplusplus
namespace bicameral::gpuworld {
    using namespace ::bicameral::fx;
    using namespace ::bicameral::reaction;
#endif

    // --- 刻みの要約 ---
    FX_CONST uint32_t GW_SUMMARY_WORDS = 44;
    FX_CONST uint32_t GW_SUMMARY_ENERGY_LOW = 0;
    FX_CONST uint32_t GW_SUMMARY_ENERGY_HIGH = 1;
    FX_CONST uint32_t GW_SUMMARY_LIQUID_LOW = 2;
    FX_CONST uint32_t GW_SUMMARY_LIQUID_HIGH = 3;
    FX_CONST uint32_t GW_SUMMARY_BLOCKS = 4;
    FX_CONST uint32_t GW_SUMMARY_COARSEN_STEPS = 5;  // C-6 の計器(T-1565)
    FX_CONST uint32_t GW_SUMMARY_PAGE_SHORTAGE = 6;
    FX_CONST uint32_t GW_SUMMARY_COARSEN_CHANGE = 7;
    FX_CONST uint32_t GW_SUMMARY_REGION_BASE = 8;
    FX_CONST uint32_t GW_SUMMARY_REGION_END = 32;
    FX_CONST uint32_t GW_SUMMARY_MAX_REGIONS = (GW_SUMMARY_REGION_END - GW_SUMMARY_REGION_BASE) / 2;
    FX_CONST uint32_t GW_SUMMARY_ENERGY_REMAINDER_LOW = 32;  // 細かいレベルの余り(T-1582・ADR-0619)
    FX_CONST uint32_t GW_SUMMARY_ENERGY_REMAINDER_HIGH = 33;
    FX_CONST uint32_t GW_SUMMARY_LIQUID_REMAINDER_LOW = 34;
    FX_CONST uint32_t GW_SUMMARY_LIQUID_REMAINDER_HIGH = 35;
    FX_CONST uint32_t GW_SUMMARY_PUSHED_LOW = 36;  // 押す物質の量(T-1596・ADR-0622)
    FX_CONST uint32_t GW_SUMMARY_PUSHED_HIGH = 37;
    FX_CONST uint32_t GW_SUMMARY_PUSHED_REMAINDER_LOW = 38;
    FX_CONST uint32_t GW_SUMMARY_PUSHED_REMAINDER_HIGH = 39;
    FX_CONST uint32_t GW_SUMMARY_BODY_ENERGY_LOW = 40;  // 体のエネルギー(口だけ。T-1596・ADR-0622)
    FX_CONST uint32_t GW_SUMMARY_BODY_ENERGY_HIGH = 41;
    FX_CONST uint32_t GW_SUMMARY_BODY_HASH_LOW = 42;  // 物の状態のハッシュ(T-1685・ADR-0659)
    FX_CONST uint32_t GW_SUMMARY_BODY_HASH_HIGH = 43;

    // 区画の要約の段(SummarizeWorldRegion)の読み方: 語の並び(u5)か、セルの密な並び(u1。GPU と同じ並びの列 DenseCellImage)
    FX_CONST uint32_t GW_REGION_WORDS = 0;
    FX_CONST uint32_t GW_REGION_CELLS = 1;

    // 区画の要約の段の 1 スレッドが受け持つ語(セル)の数(原子的な足し算を波 × これの分だけ減らす。T-1435)
    FX_CONST uint32_t GW_REGION_ITEMS_PER_THREAD = 4;

    // 帳簿の物質の印(1 物質 1 ビット。要約の段が u5 で読む): [0, GW_LIQUID_MASK_WORDS) 液体・
    // [GW_PUSHED_MASK_BASE, + GW_LIQUID_MASK_WORDS) 押す物質(T-1596)。印 1 つの語の数 = 物質の数の上限 / 32
    FX_CONST uint32_t GW_LIQUID_MASK_WORDS = 64;
    FX_CONST uint32_t GW_PUSHED_MASK_BASE = GW_LIQUID_MASK_WORDS;
    FX_CONST uint32_t GW_LEDGER_MASK_WORDS = 2 * GW_LIQUID_MASK_WORDS;

    // 見る体積の並びは common/view_volume.hlsli(VIEW_VOLUME_*・ViewVolume*。T-1572 で GW_VIEW_* の写しを 1 つにした)
    FX_CONST uint32_t GW_VIEW_MAX_SIDE = 255;  // 見る体積の 1 辺(段の定数の 8 bit)

    // 世界の長さのコマンドを箱のセルへ直した型(sim::Command の type。仮の世界の型 1〜4・実験室の 0x4C01〜・世界の 16・17 と重ねない)
    FX_CONST uint32_t GW_COMMAND_TYPE_POKE_CELL = 0x4701;
    FX_CONST uint32_t GW_COMMAND_TYPE_PLACE_CELLS = 0x4702;
    // Pages の道の置く(T-1653): 形は GW_COMMAND_TYPE_PLACE_CELLS と同じ・量はレベル 0 のセルあたりの体積の単位(Q241 の仮。sim::GpuWorldPlaceUnits)
    FX_CONST uint32_t GW_COMMAND_TYPE_PLACE_PAGE_CELLS = 0x4703;
    FX_CONST uint32_t GW_CELL_SIZE_MM = 500;  // 箱のレベル 0 のセル(0.5 m)

    // 段の 1 グループのスレッドの数(shaders/sim/gpu_world.hlsl の numthreads と同じ)
    FX_CONST uint32_t GW_GROUP_THREADS = 64;

    FX_CONST uint32_t GW_RING_HEAD = 0;
    FX_CONST uint32_t GW_RING_TAIL = 1;
    FX_CONST uint32_t GW_RING_HEADER_WORDS = 16;
    FX_CONST uint32_t GW_RING_CAPACITY = 1024;  // 2 の冪
    FX_CONST uint32_t GW_COMMAND_WORDS = 16;
    FX_CONST uint32_t GW_RING_WORDS = GW_RING_HEADER_WORDS + (GW_RING_CAPACITY * GW_COMMAND_WORDS);

    // リングの position 番目(通し番号)のコマンドの最初の語
    FX_FN uint32_t GwRecordWord(uint32_t position) {
        return GW_RING_HEADER_WORDS + ((position & (GW_RING_CAPACITY - 1)) * GW_COMMAND_WORDS);
    }

    // 刻みの前後を 32bit の語で比べる(64bit の比べを並べない。CLAUDE.md §4)。-1 = a が前・0 = 同じ・1 = a が後
    FX_FN int32_t GwCompareTick(uint32_t aLow, uint32_t aHigh, uint32_t bLow, uint32_t bHigh) {
        if (aHigh != bHigh)
            return aHigh < bHigh ? -1 : 1;

        if (aLow != bLow)
            return aLow < bLow ? -1 : 1;

        return 0;
    }

    // コマンドを当てる段の 1 グループのスレッドの数(ApplyWorldCommands。仮の世界の PROBE_APPLY_GROUP_SIZE と同じ = ADR-0125)
    FX_CONST uint32_t GW_APPLY_GROUP_THREADS = 256;

    // --- 出来事のリスト(T-1435)---
    FX_CONST uint32_t GW_EVENT_HEADER_WORDS = 8;
    FX_CONST uint32_t GW_EVENT_COUNT = 0;
    FX_CONST uint32_t GW_EVENT_CAPACITY = 256;
    FX_CONST uint32_t GW_EVENT_WORDS = 8;
    FX_CONST uint32_t GW_EVENT_LIST_WORDS = GW_EVENT_HEADER_WORDS + (GW_EVENT_CAPACITY * GW_EVENT_WORDS);
    FX_CONST uint32_t GW_EVENT_PLACED = 1;  // 置くコマンドを当てた(場所 = 形の中心のセルの中心)
    FX_CONST uint32_t GW_EVENT_POKED = 2;   // 温度を決める(つつく)コマンドを当てた(場所 = 形の中心のセルの中心)

    // 筆の「面に沿って置く」が物とみなすセル(T-1441・D-733): 物質量の合計がしきい値以上。仮の世界と同じ見分け方・同じしきい値
    // (common/probe_surface.hlsli の ProbeIsSolidCell。空気のセル 0.125 m³ は約 5 mol なので空気の約 4 倍の 20 mol。仮)。
    // 1 つで超える量は足す前に見るので、足すのはしきい値未満の量だけ(64bit の和は溢れない・引き算を使わない)。
    // 決まった数の回し(書き換えた構造体の配列を動的な添字で読まない。T-0397)
    FX_CONST uint64_t GW_SOLID_THRESHOLD_MICROMOLES = 20000000;

    FX_FN bool GwIsSolidCell(RxCell cell) {
        uint64_t total = 0;
        bool solid = false;

        FX_UNROLL
        for (uint32_t i = 0; i < RX_MAX_CELL_SPECIES; ++i) {
            const bool present = i < cell.speciesCount;
            if (present && cell.amounts[i] >= GW_SOLID_THRESHOLD_MICROMOLES)
                solid = true;
            else if (present)
                total += cell.amounts[i];
        }

        return solid || total >= GW_SOLID_THRESHOLD_MICROMOLES;
    }

    // --- 区画の要約の混ぜ方(GPU の段と CPU の参照 sim::SummarizeGpuWorldNest が同じ関数を呼ぶ)---

    // 32bit の混ぜ(murmur3 の仕上げ)
    FX_FN uint32_t GwFinish(uint32_t value) {
        value ^= value >> 16;
        value *= 0x85EBCA6Bu;
        value ^= value >> 13;
        value *= 0xC2B2AE35u;
        value ^= value >> 16;

        return value;
    }

    FX_FN uint32_t GwMix(uint32_t state, uint32_t word) {
        return GwFinish(state ^ (word + 0x9E3779B9u));
    }

    // 道 lane(0・1)の種
    FX_FN uint32_t GwLaneSeed(uint32_t lane) {
        return lane == 0 ? 0x2545F491u : 0x9E3779B9u;
    }

    // 区画の position 番目の語の混ぜた値(区画の要約はこの和)
    FX_FN uint32_t GwRegionWordHash(uint32_t lane, uint32_t position, uint32_t word) {
        return GwMix(GwMix(GwLaneSeed(lane), position), word);
    }

    // セルの区画の position 番目のセルの混ぜた値。物質の枠は数の分だけ(空きの枠の残りの値を読まない)
    FX_FN uint32_t GwRegionCellHash(uint32_t lane, uint32_t position, RxCell cell) {
        uint32_t state = GwMix(GwLaneSeed(lane), position);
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

    // セルの印の付いた物質の量(µmol の和。液体・押す物質の帳簿)。mask = 帳簿の印の 1 つ(物質 s は印の語 s / 32 の s % 32 ビット)
    // を読む関数の約束: Marked(s)
    template <typename Mask>
    FX_FN uint64_t GwMarkedAmount(Mask mask, RxCell cell) {
        uint64_t total = 0;

        FX_UNROLL
        for (uint32_t i = 0; i < RX_MAX_CELL_SPECIES; ++i) {
            if (i < cell.speciesCount && mask.Marked(cell.species[i]))
                total += cell.amounts[i];
        }

        return total;
    }

    // --- 帳簿の量をレベル 0 の単位で数える(T-1582・ADR-0619)---
    // レベル k のセルの量は 8^-k µmol・エネルギーは 8^-k mJ(multires.hlsli)。セルの和を、レベル 0 の単位の整数部(whole)と
    // 8^-GW_SUMMARY_REMAINDER_LEVEL の単位の余り(remainder)に分けて足す。k ≤ GW_SUMMARY_REMAINDER_LEVEL なら、どの塊に分けて
    // 足しても GwJoinLevelAmount(整数部の和, 余りの和)が本当の和の切り捨てと同じ(塊の分け方・足す順に依らない)。
    // それより深いレベル(今の実験室は 2 段まで)は余りの下の桁を切り捨てる(足す塊 1 つで 8^-GW_SUMMARY_REMAINDER_LEVEL 未満)。
    // レベル 0 は余り 0 = 細かくしない世界は前と同じ値。レベルは GW_SUMMARY_MAX_LEVEL まで(3 · 21 = 63 bit のずらし)
    FX_CONST uint32_t GW_SUMMARY_LEVEL_SHIFT = 3;  // 1 レベルで単位が 1/8(multires.hlsli の MR_LEVEL_SHIFT と同じ)
    FX_CONST uint32_t GW_SUMMARY_REMAINDER_LEVEL = 7;
    FX_CONST uint32_t GW_SUMMARY_MAX_LEVEL = 21;

    struct GwLevelAmount {
        uint64_t whole;      // レベル 0 の単位(µmol・mJ)の整数部
        uint64_t remainder;  // 8^-GW_SUMMARY_REMAINDER_LEVEL の単位の余り
    };

    // whole = value を 8^level で割った切り捨て(呼ぶ側が符号に合わせて求める)。下の桁(0 以上 8^level 未満)を余りの単位へ。
    // 64bit の引き算・比べを使わない(CLAUDE.md §4。下の桁は排他的論理和で取り出す = whole << shift と上の桁が同じ)
    FX_FN GwLevelAmount GwLevelParts(uint64_t value, uint64_t whole, uint32_t level) {
        const uint32_t shift = GW_SUMMARY_LEVEL_SHIFT * level;
        GwLevelAmount result;
        result.whole = whole;

        const uint64_t lowBits = value ^ (whole << shift);
        if (level <= GW_SUMMARY_REMAINDER_LEVEL)
            result.remainder = lowBits << (GW_SUMMARY_LEVEL_SHIFT * (GW_SUMMARY_REMAINDER_LEVEL - level));
        else
            result.remainder = lowBits >> (GW_SUMMARY_LEVEL_SHIFT * (level - GW_SUMMARY_REMAINDER_LEVEL));

        return result;
    }

    // 量(µmol。負にならない)
    FX_FN GwLevelAmount GwSplitLevelAmount(uint64_t amount, uint32_t level) {
        return GwLevelParts(amount, amount >> (GW_SUMMARY_LEVEL_SHIFT * level), level);
    }

    // エネルギー(mJ。負になりうる = 化学のエネルギー): 算術シフトで -∞ 向きの切り捨て。整数部は 2 の補数のまま足す(mod 2^64)
    FX_FN GwLevelAmount GwSplitLevelEnergy(int64_t energy, uint32_t level) {
        return GwLevelParts((uint64_t)energy, (uint64_t)(energy >> (GW_SUMMARY_LEVEL_SHIFT * level)), level);
    }

    // 整数部の和と余りの和から、レベル 0 の単位の帳簿の量(切り捨て)
    FX_FN uint64_t GwJoinLevelAmount(uint64_t whole, uint64_t remainder) {
        return whole + (remainder >> (GW_SUMMARY_LEVEL_SHIFT * GW_SUMMARY_REMAINDER_LEVEL));
    }

    // --- 保存点の置き場(T-1512・ADR-0583。上の説明)---
    FX_CONST uint32_t GW_SAVE_CHUNK_WORDS = 256;  // 1 KiB
    FX_CONST uint32_t GW_SAVE_WORDS_PER_THREAD = GW_SAVE_CHUNK_WORDS / GW_GROUP_THREADS;
    FX_CONST uint32_t GW_SAVE_HEADER_WORDS = 256;
    FX_CONST uint32_t GW_SAVE_POOL_SLOTS = 0;
    FX_CONST uint32_t GW_SAVE_CHUNKS = 1;
    FX_CONST uint32_t GW_SAVE_ROWS = 2;
    FX_CONST uint32_t GW_SAVE_TOP = 3;
    FX_CONST uint32_t GW_SAVE_USED = 4;
    FX_CONST uint32_t GW_SAVE_FAILED_BASE = 16;
    FX_CONST uint32_t GW_SAVE_MAX_ROWS = GW_SAVE_HEADER_WORDS - GW_SAVE_FAILED_BASE;
    FX_CONST uint32_t GW_SAVE_NO_SLOT = 0xFFFFFFFFu;
    FX_CONST uint32_t GW_SAVE_NO_ROW = 0xFFFFu;    // 写す段の参照なし
    FX_CONST uint32_t GW_SAVE_MAX_GROUPS = 65535;  // 1 回の起動のグループの数の上限

    // 置き場の中の語の位置(rows = 保存点の数・chunks = 状態のチャンクの数・pool = スロットの数)
    FX_FN uint32_t GwSaveTableWord(uint32_t chunks, uint32_t row, uint32_t chunk) {
        return GW_SAVE_HEADER_WORDS + (row * chunks) + chunk;
    }

    FX_FN uint32_t GwSaveRefWord(uint32_t rows, uint32_t chunks, uint32_t slot) {
        return GW_SAVE_HEADER_WORDS + (rows * chunks) + slot;
    }

    FX_FN uint32_t GwSaveFreeWord(uint32_t rows, uint32_t chunks, uint32_t pool, uint32_t index) {
        return GW_SAVE_HEADER_WORDS + (rows * chunks) + pool + index;
    }

    FX_FN uint32_t GwSavePoolWord(uint32_t rows, uint32_t chunks, uint32_t pool, uint32_t slot, uint32_t word) {
        return GW_SAVE_HEADER_WORDS + (rows * chunks) + (2 * pool) + (slot * GW_SAVE_CHUNK_WORDS) + word;
    }

#ifdef __cplusplus
}  // namespace bicameral::gpuworld
#endif

#endif  // BICAMERAL_GPU_WORLD_HLSLI
