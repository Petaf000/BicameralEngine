// world_port.h — 世界の口(sim::World)が受け渡す値の型(R-1・T-1405・ADR-0547。設計 docs/design/25-reset/design-rehome.md §2)。
//
// 窓・エディタ・再生・写し・指標は、世界の作り(仮の世界 64³ / 新しい世界)を知らずにこの型だけを見る。
//   - 書く = コマンドの列(sim::Command。CPU は世界のバッファへ書く手段を持たない。D-107)
//   - 読む = 刻みの要約・出来事・見る体積・問い合わせ
//   - 場所は世界の座標の整数(mm・y が上。D-518)。セルの番号は口の外へ出さない(輪でセルの大きさが変わるため。D-706・D-721)
// ここは GPU を知らない(save・editor・試験からも使う)。GPU を使う口そのものは sim/world.h。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace bicameral::sim {

    struct BakedReactionTable;

    // 世界の座標の点(mm。y が上)
    struct WorldPointMm {
        int64_t x = 0;
        int64_t y = 0;
        int64_t z = 0;

        friend bool operator==(const WorldPointMm&, const WorldPointMm&) = default;
    };

    // --- 問い合わせ(design-rehome §2.1 の読む口 4。T-1529。エディタの写しの条件・計器・遊びの指標が使う。頼んだフレームだけ)---
    // 答えは整数(保存量の台帳の量・温度・体積)。セルの大きさが違っても同じ意味になる量だけ(体積で重みを付けた和・最高値)

    enum class WorldQueryKind : uint8_t {
        MaxTemperature,   // 箱の中の最高温度(mK。箱にセルが無ければ 0)
        VolumeAtOrAbove,  // 箱の中で temperatureMilliKelvin 以上のセルの体積の和(mm³)
        SpeciesAmount,    // 箱の中の物質 species の量の和(µmol)
    };

    // 問う範囲: 世界全体か、世界の mm の箱 [minMm, maxMm)(セルの中心が入るセルを数える)
    struct WorldQueryBox {
        bool wholeWorld = true;
        WorldPointMm minMm;
        WorldPointMm maxMm;

        friend bool operator==(const WorldQueryBox&, const WorldQueryBox&) = default;
    };

    struct WorldQuery {
        WorldQueryKind kind = WorldQueryKind::MaxTemperature;
        WorldQueryBox box;
        uint32_t species = 0;                 // SpeciesAmount の物質 ID(世界が今使っている表)
        uint32_t temperatureMilliKelvin = 0;  // VolumeAtOrAbove のしきい値

        friend bool operator==(const WorldQuery&, const WorldQuery&) = default;
    };

    // --- 刻みの要約(刻みごと。今の ProbeTickHash の一般の形)---

    // 刻み tick の始めの状態 S(tick) の要約。「S(tick) を作った刻み」= tick − 1
    struct WorldTickSummary {
        uint64_t tick = 0;
        uint64_t cellHash = 0;  // セルの状態のハッシュ
        uint64_t bodyHash = 0;  // 物の状態のハッシュ(物が無ければ 0)

        // --- 帳簿(D-709 で守る量。世界が持たない量は 0)---
        uint64_t energy = 0;         // エネルギーの合計(mJ の和の mod 2^64)
        uint64_t sourceEnergy = 0;   // S(tick) を作った刻みに、つつきが足したエネルギー(mJ)
        int64_t bodyHeatEnergy = 0;  // S(tick) を作った刻みに、物の熱としてセルへ足したエネルギー(mJ)
        // 液体の量の合計(µmol。表の相が液体の物質。T-1435)。GpuWorld の Pages の道はレベル 0 のセルの体積の 1/60000 の単位
        // (Q241 の仮 = 体積。T-1653・ADR-0654)
        uint64_t liquidAmount = 0;
        uint64_t pushedAmount = 0;  // 押す物質の量の合計(µmol。表の押す物質。T-1596。Pages の道は液体と同じ体積の単位)
        uint64_t bodyEnergy = 0;    // 体のエネルギーの合計(mJ。D-708 で特に厳しく守る。体を持たない世界は 0。T-1596)

        // --- 費用と上限(S(tick) を作った刻み)---
        uint32_t scheduledBlocks = 0;    // 計算したブロックの数
        uint32_t productsHeld = 0;       // 9 種目の生成物を作る規則を待たせたセルの数
        uint32_t candidatesLimited = 0;  // 進む規則が多すぎて選んだセルの数

        // --- C-6 の計器(器が尽きたらその場所のセルを粗くする。D-725・T-1565。セルのページの器を持たない世界は 0)---
        uint32_t coarsenSteps = 0;   // S(tick) を作った刻みの初めの後の、粗くした段の数
        uint32_t pageShortage = 0;   // その刻みに断ったページの要求の数(疎なフィールド + セルのページ)
        uint32_t coarsenChange = 0;  // その刻みに制御がしたこと(0 なし・1 粗くした・2 戻した・3 もう粗くできない)

        // 世界全体の要約(セル + 物。再生ファイルに入れて突き合わせる値)
        [[nodiscard]] uint64_t WorldHash() const { return cellHash ^ bodyHash; }

        friend bool operator==(const WorldTickSummary&, const WorldTickSummary&) = default;
    };

    // --- 出来事(刻みの最後に GPU が並べる。分け方に依存しない)---

    enum class WorldEventType : uint32_t {
        Unknown = 0,
        PokeApplied,   // つつきを当てた(place = 当てたセルの中心)
        CommandLate,   // 刻みを過ぎて届いたコマンドを捨てた(CPU の約束違反。detail = コマンドの種類)
        BodyPushed,    // 押すコマンドを当てた(detail = 押した物の番号。何も押さなかった = WORLD_PUSHED_NOTHING)
        PlaceApplied,  // 置くコマンドを当てた(place = 形の中心のセルの中心)
    };

    // 押すコマンドが何も押さなかった(WorldEventType::BodyPushed の detail)
    inline constexpr uint32_t WORLD_PUSHED_NOTHING = UINT32_MAX;

    struct WorldEvent {
        uint64_t tick = 0;
        WorldEventType type = WorldEventType::Unknown;
        uint32_t rawType = 0;               // 世界の作りの中の種類の番号(ログと移る間の突き合わせ用)
        uint32_t detail = 0;                // 種類ごと(上の enum)。場所の種類は世界の作りの中の場所の語(移る間のログ用)
        std::optional<WorldPointMm> place;  // 場所のある出来事だけ

        friend bool operator==(const WorldEvent&, const WorldEvent&) = default;
    };

    // --- 1 フレームの読み戻し ---

    struct WorldFrameReadback {
        // --- 世界の結果 ---
        std::vector<WorldEvent> events;           // (刻み, 種類, 場所) の順
        uint32_t droppedEventCount = 0;           // 容量を超えて書けなかった数
        std::vector<WorldTickSummary> summaries;  // このフレームで終えた刻みの要約(刻みの順)

        // --- 問い合わせの答え(WorldFrameInput::queries の順。単位の後ろの刻みの境界の状態に問うた値)---
        std::vector<uint64_t> queryAnswers;

        // --- GPU の時間 ---
        std::vector<uint64_t> unitGpuTicks;  // 投げた i 番目の単位の GPU 時間(タイムスタンプの刻み)
        uint32_t firstUnit = 0;              // unitGpuTicks[0] の単位の、刻みの中の番号
        uint64_t gpuBeginTimestamp = 0;      // リスト全体の始めと終わり
        uint64_t gpuEndTimestamp = 0;

        // --- デバッグ ---
        uint32_t debugAssertCount = 0;  // シェーダーの assert の数(中身はログに出る)
    };

    // --- 反応表の差し替え(刻み tick の適用の単位の前。今の ProbeTableSwap と同じ約束)---
    struct WorldTableSwap {
        uint64_t tick = 0;
        const BakedReactionTable* table = nullptr;  // nullptr なら差し替えない
    };

    // --- 見る体積(描画が読む N³ の密なセル)---
    // 最初は 1 つ(一様なレベル)。輪ごとの入れ子は R-11。中身の並びは世界の作りの抽出の並び(今は probe_sim.hlsli)
    struct WorldViewVolume {
        WorldPointMm originMm;      // セル (0, 0, 0) の最小の角
        uint32_t cellSizeMm = 0;    // セル 1 辺(mm)
        uint32_t cellsPerSide = 0;  // N(N³ のセル)
        uint32_t targetCount = 0;   // 書き先の数(描画と書く側が別の書き先を使う)
        // 書き先が固い物の印の区画(1 セル 1 ビット。並びは view_volume.hlsli の ViewVolumeSolidMarkOffset)を持つか。
        // エディタの時だけ持つ(筆の「面に沿って置く」。ゲームの実行では持たない = VRAM も段も増えない。T-1441・D-733)
        bool solidMark = false;

        // 世界の点が入るセル(体積の外なら無し)
        [[nodiscard]] std::optional<std::array<uint32_t, 3>> CellOf(const WorldPointMm& point) const;
        // セルの中心(mm)
        [[nodiscard]] WorldPointMm CellCenter(uint32_t x, uint32_t y, uint32_t z) const;

        friend bool operator==(const WorldViewVolume&, const WorldViewVolume&) = default;
    };

    // --- 問い合わせ(エディタ・計器・指標用。頼んだ時だけ。答えは整数の帳簿の量。R-8b・R-9 で中身を作る)---
    // 箱の中の量は、セルの大きさが違っても体積で重みを付けた和(輪の中でも意味が変わらない)
    struct WorldBoxQuery {
        WorldPointMm minMm;            // 含む
        WorldPointMm maxMm;            // 含まない
        uint32_t species = 0;          // 量を足す物質(表の ID)
        uint64_t thresholdAmount = 0;  // この量以上のセルを数える(0 なら数えない)
    };

    struct WorldBoxAnswer {
        uint64_t amount = 0;            // 物質の量の和(体積の重み付き)
        uint64_t maxTemperatureMk = 0;  // 最高温度(mK)
        uint64_t cellsOverThreshold = 0;
    };

}  // namespace bicameral::sim
