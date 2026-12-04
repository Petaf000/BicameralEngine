// probe_sim.h — 仮の刻み(shaders/common/probe_sim.hlsli)を「単位」の列として GPU で走らせる道具と、その CPU リファレンス
// (T-0004・T-0012・T-0086・T-0005)。
//
// 刻みのループの形(06 §4・ADR-0011)と、Work Graphs の伝播(T-0005)を確かめる。中身(64³ のセルの成分 + エネルギー、温度の差の伝導と
// 反応。T-0089。初めは空気の中の木箱)は段ごとに本物に置き換える:
//   - 伝導の単位は Work Graph(shaders/sim/probe_conduct.hlsl)。入力は GPU が作る活性の一覧(DispatchGraph の GPU の入力)なので、
//     どこが活性か・何ブロック計算するかを CPU は知らない(D-107)。熱が広がっている所だけが計算される。
//   - 1 刻み = 決まった数の単位(適用 → 伝導 → 重さ × k → ハッシュ)。フレームの切れ目はどの単位の間にも来てよい(刻みはフレームをまたぐ)。
//   - CPU は毎フレーム、そのフレームに投げる単位(何番目の刻みの何番目から何個)を、フレームの枠ごとのリストに記録して投げる。
//     同じリストは前の実行が終わるまで投げ直せない(debug layer [553])ので、使い回す記録済みのリストではなく毎フレーム記録する。
//     CPU が書くのはコマンドの並び・ルート定数・Dispatch だけ(世界の状態には触れない。D-107)。
//   - 単位ごとのタイムスタンプを取り、CPU は単位の GPU 時間から次のフレームに投げる数を決める(frame/sim_scheduler)。
//   - 刻みの最後の単位が状態のハッシュを GPU で取り、刻みの中のイベントを並べてリングへ写す(06 §2 段 9)。フレームの終わりに CPU へ読み戻す(待たない)。
//   - コマンドはフレームのリストの先頭で GPU のコマンドキューへ足す。コマンドは自分の刻みの適用の単位まで GPU で待つ(06 §3)。
//     CPU の約束: 足すコマンドは (targetTick, sequence) の昇順で、targetTick はまだ記録していない最初の適用の刻み(NextApplyTick)以上、
//     数は FreeCommandSlots() 以下(RecordFrame が確かめる)。
//   - 抽出(描画が読む)は、投げた単位の後ろで、刻みの境界の状態を写す(1 フレームに 1 回まで)。
//
// 使い方:
//   auto loaded = script::LoadReactionTable({});  // 試験の表(data/packages/combustion_test)。テストは tests/reaction_test_table.h
//   auto sim = ProbeSim::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, loaded->table, {.busyIterations = n, .busyPieces = k});
//   ID3D12CommandList* list = sim->RecordFrame(slot, {.firstTick = t, .firstUnit = u, .unitCount = c, .commands = 新しいコマンド, ...});
//   computeQueue.Submit(list) → フェンスが進んだら sim->ReadFrame(slot)
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/physics_heat.hlsli"
#include "common/probe_gas_gpu.hlsli"
#include "common/probe_liquid_gpu.hlsli"
#include "common/probe_place.hlsli"
#include "common/probe_sim.hlsli"
#include "common/probe_world.hlsli"
#include "gpu/com_ptr.h"
#include "gpu/debug_ring.h"
#include "gpu/graph_trace.h"
#include "gpu/readback_ring.h"
#include "gpu/stage_stamps.h"
#include "gpu/work_graph.h"
#include "gpu/work_graph_stats.h"
#include "sim/cascade_light.h"
#include "sim/command.h"
#include "sim/gpu_cascade_light.h"
#include "sim/gpu_gas.h"
#include "sim/gpu_physics.h"
#include "sim/physics_scene.h"
#include "sim/probe_gas.h"
#include "sim/probe_liquid.h"
#include "sim/reaction_table.h"
#include "sim/species_remap.h"

namespace bicameral::sim {

    // --- コマンド(06 §3 の 64 バイト。sim/command.h)---

    using ProbeCommand = Command;
    static_assert(sizeof(ProbeCommand) == PROBE_COMMAND_BYTES);

    // 反応表の差し替えの印(PROBE_COMMAND_TYPE_TABLE。T-0139・ADR-0047)。GPU の適用は何もせず、記録と再生に「刻み targetTick の始めに
    // 版 version の表に変わった」を残す。表そのものは同じ刻みの ProbeFrameInput::tableSwap で渡す
    [[nodiscard]] ProbeCommand MakeTableCommand(uint64_t targetTick, uint32_t sequence, uint64_t version);
    [[nodiscard]] inline uint64_t TableCommandVersion(const ProbeCommand& command) {
        return uint64_t{command.payload[0]} | (uint64_t{command.payload[1]} << 32);
    }

    // セル (x, y, z) を約 2700 K 温める熱を足す(PROBE_POKE_HEATING_MILLIKELVIN。明示的な湧き出し)
    [[nodiscard]] ProbeCommand MakePokeCommand(uint64_t targetTick, uint32_t sequence, uint32_t x, uint32_t y,
                                               uint32_t z);

    // 光線で物を押す(T-0098。PROBE_COMMAND_TYPE_PUSH)。origin は物理の座標(2^-20 m)、direction は長さ 1 の Q1.30、力積は mN·s
    [[nodiscard]] ProbeCommand MakePushCommand(uint64_t targetTick, uint32_t sequence,
                                               const std::array<int64_t, 3>& origin,
                                               const std::array<int32_t, 3>& direction,
                                               uint32_t impulseMillinewtonSeconds);

    // 物を置く筆(T-0222・D-449。PROBE_COMMAND_TYPE_PLACE。common/probe_place.hlsli)。中心 (x, y, z)・半径(セル)の球
    // (T-0245 から直方体・円柱も)の中のセルを、
    // contents(1 セルあたりの µmol。3 つまで)と温度で置き換える(replace)か、今の中身に足す。当てられない値(格子の外・半径や物質の数が
    // 上限を超える・表に無い物質)のコマンドは GPU も CPU リファレンスも何もしない
    struct ProbePlaceShape {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t z = 0;
        uint32_t radius = 0;  // セル。0 = 中心の 1 セル(上限 PROBE_PLACE_MAX_RADIUS)
        bool replace = true;  // false なら足す
        uint32_t temperatureMilliKelvin = 300000;

        // --- 球以外の形(T-0245・ADR-0089。common/probe_place.hlsli の語 [0]・[1] の約束)---
        uint32_t kind = PROBE_PLACE_SHAPE_SPHERE;
        uint32_t size2 = 0;  // 直方体: y の半幅・円柱: 軸の向きの半幅(球は 0)
        uint32_t size3 = 0;  // 直方体: z の半幅・円柱: 軸(0 = x・1 = y・2 = z)(球は 0)
    };

    [[nodiscard]] ProbeCommand MakePlaceCommand(uint64_t targetTick, uint32_t sequence, const ProbePlaceShape& shape,
                                                std::span<const SpeciesAmount> contents);

    // 置くコマンドの中身を読む(GPU の ApplyPlace と同じ ProbeDecodePlace。speciesCount はその刻みの表の物質の数。当てないコマンドは valid = 0)
    [[nodiscard]] ProbePlace DecodePlaceCommand(const ProbeCommand& command, uint32_t speciesCount);

    // 置くコマンドが触るブロック(形を囲む箱が重なるブロック全部。z, y, x の順。GPU の ApplyPlace と同じ)。
    // CPU リファレンスの適用と連鎖のトレースの予想(T-0246)が使う
    [[nodiscard]] std::vector<uint32_t> ProbePlaceBlocks(const ProbePlace& place);

    // 置くコマンドの物質 ID を、物質の一覧が変わる表への付け替え remap(sim/species_remap.h)で新しい表の ID にする(T-0242)。
    // 消えた物質の材料は落とす。
    // ほかの種類はそのまま。差し替えと同じフレームに前の表で作った筆のコマンドに使う
    [[nodiscard]] ProbeCommand RemapPlaceCommand(const ProbeCommand& command, const SpeciesRemap& remap);

    // --- GPU から戻ってくるもの ---

    struct ProbeEvent {
        uint64_t tick = 0;
        uint32_t type = 0;   // PROBE_EVENT_*
        uint32_t place = 0;  // つつき: x | y << 8 | z << 16(ProbePokePlace)。遅れたコマンド: コマンドの種類

        [[nodiscard]] uint32_t PokeX() const { return place & 0xFFu; }
        [[nodiscard]] uint32_t PokeY() const { return (place >> 8) & 0xFFu; }
        [[nodiscard]] uint32_t PokeZ() const { return (place >> 16) & 0xFFu; }
        friend bool operator==(const ProbeEvent&, const ProbeEvent&) = default;
    };

    // 刻み tick の始めの状態 S(tick) の要約(ハッシュの表の欄。probe_sim.hlsli)
    // 1 刻みに反応の上限に当たったセルの数(T-0177。多重解像度の世界の MR_COUNTER_LIMIT_* と同じ考え方。T-0163)
    struct ProbeLimitCounts {
        uint32_t productsHeld = 0;       // 9 種目の生成物を作る規則を待たせた(RX_LIMIT_PRODUCTS)
        uint32_t candidatesLimited = 0;  // 進む規則が多すぎて刻みごとに選んだ(RX_LIMIT_CANDIDATES)

        bool operator==(const ProbeLimitCounts&) const = default;
    };

    struct ProbeTickHash {
        uint64_t tick = 0;
        uint64_t hash = 0;    // ProbeStateHash
        uint64_t energy = 0;  // エネルギーの合計(ProbeEnergySum。mJ の和の mod 2^64)
        uint64_t sourceEnergy =
            0;  // S(tick) を作った刻み(tick − 1)のつつきが足したエネルギー(mJ)。energy(t) = energy(t − 1) + これ
        uint32_t scheduledBlocks = 0;  // S(tick) を作った刻み(tick − 1)で伝導と反応を計算したブロックの数
        uint64_t bodyHash = 0;         // 物の状態のハッシュ(PhysicsWorld::StateHash。物理なしなら 0。T-0098)
        ProbeLimitCounts limits;  // S(tick) を作った刻み(tick − 1)で反応の上限に当たったセルの数(計算したブロックだけ)
        int64_t physicsHeatEnergy =
            0;  // S(tick) を作った刻み(tick − 1)の初めに物理の熱としてセルへ足したエネルギー(mJ。T-0561)。
                // energy(t) = energy(t − 1) + sourceEnergy + これ

        // 世界全体の要約(セル + 物。再生ファイルに入れて突き合わせる値)
        [[nodiscard]] uint64_t WorldHash() const { return hash ^ bodyHash; }
    };

    struct ProbeFrameReadback {
        // --- 世界の結果 ---
        std::vector<ProbeEvent> events;     // (刻み, 種類, 場所) の順(刻みの最後に GPU が並べる。分け方に依存しない)
        uint32_t droppedEventCount = 0;     // 容量を超えて書けなかった数(刻みの一時置き場 + リング)
        std::vector<ProbeTickHash> hashes;  // このフレームで終えた刻みの状態(刻みの順)

        // --- GPU の時間 ---
        std::vector<uint64_t> unitGpuTicks;  // 投げた i 番目の単位の GPU 時間(タイムスタンプの刻み)
        uint32_t firstUnit = 0;              // unitGpuTicks[0] の単位の、刻みの中の番号
        uint64_t gpuBeginTimestamp = 0;      // リスト全体(抽出と読み戻しを含む)の始めと終わり
        uint64_t gpuEndTimestamp = 0;

        // --- デバッグ ---
        uint32_t debugAssertCount = 0;  // シェーダーの assert の数(中身はログに出る)

        // 熱の放射の段の置き場(T-1164。release でも見える。段が無ければ 0)。溢れた刻みからは結果が原子的な取り合いの順で変わる
        uint32_t radiationOverflow = 0;  // 溢れの印(側の OR。1 = 放つ面・2 = 袋・4 = 持ち越し。作ってからずっと残る)
        uint32_t radiationFaces = 0;     // 最後の刻みの放つ面の数(側の大きい方)
        uint32_t radiationBagPeak = 0;   // 段 1 つの袋の数の最大(作ってから。側の大きい方)
        uint64_t radiationRays = 0;      // 最後の刻みの光線の本数(側と段の和。測り用・T-1161)
        // 側が空で飛ばした刻みの数(作ってから。参照の温度の形だけ。正の側 T-1235・負の側 T-1229)
        uint64_t radiationSkippedPositive = 0;
        uint64_t radiationSkippedNegative = 0;

        // 伝導のグラフのノードごとのカウンタ(このフレームの全部の刻みの合計。T-0008)
        gpu::GraphStatsSnapshot graphStats;
        uint32_t graphFindingCount = 0;  // 上限に当たった・近づいたものの数(中身は Warning でログに出る)

        // 伝導の連鎖のトレース(範囲を有効にしたときだけ。atomic の順。T-0087。組み立ては sim/probe_trace.h)
        std::vector<gpu::GraphTraceRecord> trace;
        uint32_t droppedTraceCount = 0;  // 容量を越えて書けなかった数(> 0 ならトレースは欠けている)
    };

    // 抽出の後のフック(ProbeFrameInput::afterExtract)に渡すもの(T-0096)
    struct ProbeExtractContext {
        uint64_t tick = 0;  // 抽出した刻みの境界(S(tick)。セルの世代は tick & 1)
        uint32_t slot = 0;  // フレームの枠(RecordFrame の slot。読み戻しを枠ごとに持つもの〔sim/probe_surface〕が使う)
        ID3D12Resource* cells = nullptr;          // 世界のセル(UAV の状態。読むだけ)
        ID3D12Resource* extraction = nullptr;     // 書き終えた抽出(UAV の状態)
        D3D12_GPU_VIRTUAL_ADDRESS debugRing = 0;  // シミュのデバッグのリング(FX_ASSERT の出力。ReadFrame でログへ出る)
        // このリストを GPU が終えるまで持つもの(覗き窓が差し替えた前の反応表など。T-0194)。GPU のキューは順に終わるので、
        // 前のリストが読んだバッファもここへ入れてよい
        std::vector<ComPtr<ID3D12Resource>>* keepAlive = nullptr;
    };

    // 保存点を使わない(ProbeFrameInput::saveTo・restoreFrom の既定)
    inline constexpr uint32_t NO_SAVE_POINT = UINT32_MAX;

    // 反応表の差し替え(ホットリロード。T-0139・ADR-0047)。物質の一覧が違う表なら、先に 2 世代のセルの物質を名前で付け替える
    // (T-0223・ADR-0065。sim::BuildSpeciesRemap が通る表であること。抽出の物質もそのフレームから新しい表の ID)。
    // 刻み tick の適用の単位の前に table を写し(コマンドの適用から新しい表)、
    // 適用の後に熱のキャッシュを作り直して全部のブロックを起こす(RefreshTable)。呼ぶ側の約束: 今の表から付け替えられる表
    // (script::CheckHotReloadCompatible が SpeciesChangePolicy::Remap で通る)・(tick, 0) の単位がこのフレームにある・同じ刻みに
    // MakeTableCommand の印を足す(記録と再生のため)。table は RecordFrame の中で写し終わる(呼んだ後は持たなくてよい)。
    // 表の環境の値(重力)が今の表と違えば、同じ刻みの物理の単位から新しい重力で刻む(T-0444・ADR-0194)。
    // 1 フレームに幾つあってもよい(刻みの順でなくてよい。同じ刻みに 2 つは不可)
    struct ProbeTableSwap {
        uint64_t tick = 0;
        const BakedReactionTable* table = nullptr;  // nullptr なら差し替えない
    };

    class ProbeSim;

    struct ProbeFrameInput {
        uint64_t firstTick = 0;  // 最初の単位の刻み
        uint32_t firstUnit = 0;  // 最初の単位の、刻みの中の番号(0〜UnitsPerTick()-1)
        uint32_t unitCount = 0;  // 投げる単位の数(0〜MAX_UNITS_PER_FRAME。0 なら抽出だけ)

        bool extract = false;           // 単位の後ろで、刻みの境界の状態を抽出へ写すか
        uint32_t extractionTarget = 0;  // 抽出の書き先(0〜PROBE_EXTRACTION_COUNT-1)
        // 抽出の固い物の印の区画も書くか(ProbeSimOptions::viewSolidMark で作った時だけ効く。T-1441・D-733)
        bool writeSolidMark = false;

        // GPU のキューへ足す新しいコマンド(最大 PROBE_MAX_COMMANDS。約束はファイルの先頭)
        std::span<const ProbeCommand> commands;

        // 物理の物と統計を、フレームの終わりに読み戻す(テスト用。T-0098)。読み戻しの置き場は 1 つなので、そのリストが終わってから
        // 次に読み戻すリストを投げるまでに Physics()->ReadBodies() / ReadStats() を呼ぶ。このフレームに単位があること
        bool readPhysics = false;

        // 抽出の後に同じリストへ記録するもの(覗き窓 sim/probe_peek。T-0096)。抽出するフレームだけ呼ぶ。
        // 約束: 世界のバッファは読むだけ、抽出は覗きの欄だけに書く(世界の結果を変えない。D-403)
        std::function<void(ID3D12GraphicsCommandList10* list, const ProbeExtractContext& context)> afterExtract;

        // --- 巻き戻し(T-0143。sim/probe_save_point.cpp)。どちらも刻みの境界から始まるフレーム(firstUnit == 0)だけ・同時には使えない ---
        // 単位の前に、S(firstTick) をこの番号の保存点へ写す(GPU → GPU。CreateSavePoints の後)
        uint32_t saveTo = NO_SAVE_POINT;
        // 単位の前に、世界をこの番号の保存点の状態へ戻す(firstTick は保存点の刻み)。GPU のキューで待っていたコマンドは捨てる
        // (呼ぶ側が firstTick 以降のコマンドを、このフレームの commands から足し直す)
        uint32_t restoreFrom = NO_SAVE_POINT;

        // 写しの早送り(T-0412・ADR-0198。sim/world_copy): 単位の前に、別の ProbeSim(本物の世界)の刻みの境界の状態 S(firstTick) を
        // この世界へ写す(保存点から戻すのと同じく 2 世代に写し、GPU のキューで待っていたコマンドは捨てる)。約束: firstUnit == 0・
        // この世界も写す元も初期化のリストを投げた後・同じ形(物理の有無と物の数)・保存点と同時には使えない。
        // 呼ぶ側の約束: 写す元と同じキューに投げ、写す元が最後に記録したリストが刻み firstTick の境界で終わっていて、写す元の次のリストより前。
        // 写す元は読むだけ(世界を変えない。D-403)。表は写さない(この世界を作った表のまま。写す元の Table() で作る)
        const ProbeSim* adoptFrom = nullptr;

        // --- 反応表の差し替え(T-0139)。保存点はその境界の表も持つので、差し替えより前の保存点へも戻れる(戻すと表も戻る。T-0548・ADR-0246)---
        std::span<const ProbeTableSwap> tableSwaps;
    };

    // 重さの試験(R-LOOP-2)。世界の結果には入らない
    // 熱の放射の段の既定(T-1113・D-646・D-658・D-670): 世界の中の光の距離ごとの段(RC。sim/cascade_light)で、熱の放射と照り返しを運び、
    // 吸った・放った量をセルのエネルギーへ当てる。段は 気体 → 液体 → **放射** → 伝導と反応 の位置(23 §3.5)。
    // **いつも流す**(D-670): 光の値を書かない固体・液体は D-610 の灰色、気体は透明(ベイクが相の既定にする)。
    // CPU(ProbeReference::SetCascadeRadiation)と GPU(ProbeSimOptions::cascadeRadiation。T-1154)に同じ値を渡すと毎刻みビット一致する。
    // 世界の外(D-671・ADR-0478・T-1164): 既定は「周りの環境の温度の物」= 参照の温度との差だけを運ぶ形(ADR-0461。StepCascadeLightRelative)。
    // 参照の温度は作った時の表の基準の大気の高さ 0 の温度(ProbeCascadeReferenceMk)。同じ温度の所は何も放たないので、環境の温度で
    // 釣り合った世界は眠る。基準の大気を書かない表は 0 = 外は 0 K の空(ADR-0478 の決定 3)。
    // 上の外は空との交換の口(ADR-0474)だが、空の値(天候の層)を書く口がまだ無いので空 = 参照の温度 = 口は何もしない(仮の世界にはつないでいない)
    struct ProbeCascadeOptions {
        bool enabled = true;
        CascadeParams params;  // 既定は D-658 の形(15 組・熱も待つ)
        // true(既定): params.referenceMk を表の基準の大気の温度で置き換える。false: params.referenceMk のまま(0 = 0 K の空。試験・測り用)
        bool environmentReference = true;
    };

    // 放射の段の段ごとの GPU 時間の印の番号(ProbeSimOptions::radiationStageTiming。測り用・T-1161)。
    // 側ごとの距離ごとの段は PositiveFirst / NegativeFirst + GpuCascadeLight のパイプラインの番号(GpuCascadeLight::StageName)
    enum class ProbeRadiationStage : uint8_t {
        Start,         // 測りの始め(差を取らない)
        Grid,          // RadiationGrid(セル → 両側の作業の光の値・温度)
        Apply,         // RadiationApply(正 − 負をセルへ)
        HashPositive,  // RadiationHash(正の側の持ち越し)
        HashNegative,  // RadiationHash(負の側の持ち越し)
        PositiveFirst,
        NegativeFirst = PositiveFirst + GpuCascadeLight::STAGE_COUNT,
        Count = NegativeFirst + GpuCascadeLight::STAGE_COUNT,
    };

    // 表のどれかの物質が光の値を書いたか(書かない値はベイクが相の既定〔D-610〕にするので、既定と違えば書いた)。
    // 段を流す条件ではない(D-670)。書き忘れの警告・試験が使う
    [[nodiscard]] bool ProbeTableWritesLight(const BakedReactionTable& table);

    // 放射の段の参照の温度(mK): environmentReference なら表の基準の大気の高さ 0 の温度(書かない表は 0)、でなければ params.referenceMk
    [[nodiscard]] uint32_t ProbeCascadeReferenceMk(const ProbeCascadeOptions& options, const BakedReactionTable& table);

    struct ProbeSimOptions {
        // 1 刻みに足す繰り返しの合計(0 なら重さの単位は無し。上限 PROBE_BUSY_ITERATIONS_LIMIT)
        uint32_t busyIterations = 0;
        uint32_t busyPieces = 1;  // それを何個の単位に分けるか(1〜PROBE_MAX_BUSY_PIECES)

        // 伝導の連鎖のトレースの最初の範囲(既定は無効。場所の箱はブロックの座標。セルからは ProbeTraceFilterForCells。T-0087)
        gpu::GraphTraceFilter trace;

        // トレースの容量(1 フレームに書ける記録の上限)。実行中に SetTraceFilter で範囲を変えるなら上限ぶんを渡す(T-0088)。
        // 0 なら trace.capacity だけ
        uint32_t traceCapacity = 0;

        // 物理の場面(T-0098。nullptr なら物理の単位は無い)。物の 1 刻みを伝導の後ろの単位に入れ、押すコマンドを受け付ける。
        // 呼んだ後は持たなくてよい
        const PhysicsScene* physicsScene = nullptr;
        GpuPhysicsOptions
            physicsOptions;  // 物理の解き方(既定は T-0092 で測った形: 広域と接触は Work Graph・色ごとの解は Compute)
        // 物理の値(解き方 + 世界の重力)。既定は重力 0(ブランクの世界。D-480)。積み木の場面は sim::PhysicsParametersFor(世界の値) で渡す
        physics::PxParameters physicsParameters = physics::PxDefaultParameters();

        // 初めの世界(PROBE_CELL_COUNT 個。空なら MakeProbeInitialWorld。試験用。T-0122)。作る時だけ読む(呼んだ後は持たなくてよい)
        std::span<const reaction::RxCell> initialWorld;

        // 気体の区画(T-0592・ADR-0256。既定は無い = 今までと同じ)。CPU の ProbeReference::EnableGas と同じ値を渡すと毎刻みビット一致する。
        // GPU は陽解法だけ・区画の気体の物質は 4 つまで(超えた刻みは流さずに数える。T-0598)。
        // 区画のある世界では、まだ表の差し替え・保存点・写しの早送りを断る(T-0620)
        ProbeGasOptions gas;

        // 液体の区画(T-0613・ADR-0266。既定は無い = 今までと同じ)。CPU の ProbeReference::EnableLiquid と同じ値を渡すと毎刻みビット一致する
        // (段の順も CPU と同じ: 気体 → 液体)。区画のある世界では、気体と同じく表の差し替え・保存点・写しの早送りを断る(T-0620)
        ProbeLiquidOptions liquid;

        // 熱の放射の段(T-1154・D-670。既定は入れる)。段の順は CPU と同じ: 気体 → 液体 → 放射。
        // 参照の温度は作った時の表で決まる(表の差し替えで光の値は新しい表のものにするが、参照の温度は変えない)
        ProbeCascadeOptions cascadeRadiation;
        // 放射の段の段ごとの GPU 時間を測る(T-1161。RadiationStageStamps で読む)。結果は変わらない(印とハッシュの段の間のバリアだけ)
        bool radiationStageTiming = false;
        // 参照の温度の形で、側が空の刻みにその側の段とハッシュを GPU が起動の予告で飛ばす(負の側 T-1229・正の側 T-1235)。
        // 結果は変わらない(切るのは比べる試験だけ)
        bool radiationSkipIdle = true;
        // 放射の段の段 1 からを袋の数で間接に起動する(T-1235)。結果は変わらない。64³ では直の起動と ±8 µs で差がほぼ無く
        // 両側とも空の刻みは +14 µs だったので既定は切る(D-546「測って速い所だけ」・ADR-0495)。大きい世界で測り直す時に入れる
        bool radiationIndirectLevels = false;
        // 放射の写しの段(RadiationGrid)が毎刻み全部のセルを写す(T-1228 段 1。比べる試験だけ。既定は前の刻みの写しの後で変わった印の
        // ブロックだけ写す = 結果は同じ。ProbeRadiationBlockStale)
        bool radiationCopyAll = false;
        // 放射の段の RcSources が毎刻み全部のセルを回す(T-1228 段 1。比べる試験だけ。既定は参照の温度の形で、写しの段が持つ
        // 放つセルの一覧のセルだけ回す = 結果は同じ。1 側の形〔0 K の空〕はいつも全部)
        bool radiationSourcesAll = false;

        // 抽出(見る体積)に固い物の印の区画を持つ(T-1441・D-733。エディタの時だけ。並びは probe_sim.hlsli の ProbeViewSolidMarkOffset)。
        // 偽なら抽出は前と同じ大きさで、印の段も作らない
        bool viewSolidMark = false;
    };

    // --- GPU で走らせる ---

    class ProbeSim {
    public:
        static constexpr uint32_t FRAME_SLOT_COUNT = 4;  // 同時に GPU にあってよいフレームのリストの数
        static constexpr uint32_t MAX_UNITS_PER_FRAME = 256;

        // listType: フレームのリストを投げるキューの種類(シミュは compute。06 §4)
        // table: 反応の表(ベイクしたもの)。GPU に写し、初めの世界(MakeProbeInitialWorld)も作る。呼んだ後は持たなくてよい
        [[nodiscard]] static std::expected<ProbeSim, std::string> Create(ID3D12Device5* device,
                                                                         D3D12_COMMAND_LIST_TYPE listType,
                                                                         const BakedReactionTable& table,
                                                                         const ProbeSimOptions& options = {});

        // 1 刻みの単位の数(適用・伝導・ハッシュ + 重さの単位)
        // 放射の段の段ごとの GPU 時間(ProbeSimOptions::radiationStageTiming の時だけ。番号は ProbeRadiationStage)
        [[nodiscard]] const gpu::StageStamps* RadiationStageStamps() const {
            return m_radiationStamps ? &*m_radiationStamps : nullptr;
        }

        [[nodiscard]] uint32_t UnitsPerTick() const {
            return PROBE_FIXED_UNITS_PER_TICK + PhysicsUnitCount() + BusyUnitCount();
        }

        [[nodiscard]] uint32_t HashUnit() const { return UnitsPerTick() - 1; }

        // 次に記録する単位が (tick, unit) のとき、まだ記録していない最初の適用の単位の刻み。
        // そのフレームに足すコマンドの targetTick はこれ以上でなければならない(でなければ適用に間に合わない)
        [[nodiscard]] static uint64_t NextApplyTick(uint64_t tick, uint32_t unit) {
            return unit == 0 ? tick : tick + 1;
        }

        // GPU のコマンドキューの空き(記録した適用の単位で取り出される分を引いた、次のフレームに足せる数)
        [[nodiscard]] uint32_t FreeCommandSlots() const { return PROBE_COMMAND_QUEUE_CAPACITY - m_queuedCommandCount; }

        // slot のアップロードのバッファに入力を書き、slot のリストに単位を記録して返す。
        // 呼ぶ側の約束: slot の前のリストを GPU が終えている。入力が範囲外・記録の失敗なら nullptr(理由はログ)
        [[nodiscard]] ID3D12CommandList* RecordFrame(uint32_t slot, const ProbeFrameInput& input);

        // slot のリストを GPU が終えた後に呼ぶ(待たない。終わったかどうかは呼ぶ側がフェンスで見る)。
        // ノードのカウンタの要約と上限の Warning もここでログへ出す(同じ Warning を繰り返しすぎないように状態を持つので const でない)
        [[nodiscard]] ProbeFrameReadback ReadFrame(uint32_t slot);

        // 伝導の連鎖のトレースの範囲を変える。次に記録するフレームから効く(容量は作った時の容量までに切り詰める。T-0088)
        void SetTraceFilter(const gpu::GraphTraceFilter& filter) { m_graphTrace.SetFilter(filter); }
        [[nodiscard]] const gpu::GraphTraceFilter& TraceFilter() const { return m_graphTrace.Filter(); }

        // 伝導のグラフのカウンタの名前と上限(フレームのループが要約をまとめて出すときに使う)
        [[nodiscard]] const gpu::GraphStatsLayout& ConductStatsLayout() const { return m_graphStats.Layout(); }

        // 描画用の抽出(0〜PROBE_EXTRACTION_COUNT-1。全部のセルの温度と見る物質 3 つの量 + ブロックの活性の印、PROBE_EXTRACTION_WORDS 個。
        // 並びは probe_sim.hlsli)。描画は読むだけ
        [[nodiscard]] ID3D12Resource* Extraction(uint32_t target) const { return m_extractions[target].Get(); }
        // 抽出が固い物の印の区画を持つか(ProbeSimOptions::viewSolidMark)
        [[nodiscard]] bool ViewSolidMark() const { return m_options.viewSolidMark; }

        // 世界のセル(2 世代 × PROBE_CELL_COUNT × RxCell。S(t) は世代 t & 1)。テストが読み戻すだけ(フレームの間は COMMON)
        [[nodiscard]] ID3D12Resource* Cells() const { return m_cells.Get(); }

        // 熱のキャッシュ(2 世代 × PROBE_CELL_COUNT × HcThermalCache。S(t) は世代 t & 1)。読み戻すだけ(フレームの間は COMMON。T-0412)
        [[nodiscard]] ID3D12Resource* Thermal() const { return m_thermal.Get(); }

        // GPU が今使っている反応表(最後の差し替えの後。写しの早送りの世界を同じ表で作る。T-0412)
        [[nodiscard]] const BakedReactionTable& Table() const { return m_tableCopy; }

        // 保存点 index へ戻すと表も替わるか(その境界の表が今の表と違う)と、その表(T-0548。覗き窓へ知らせる)
        [[nodiscard]] bool SavePointChangesTable(uint32_t index) const {
            return index < m_savePoints.size() && m_savePoints[index].tableSerial != m_tableSerial;
        }
        [[nodiscard]] const BakedReactionTable& SavePointTable(uint32_t index) const {
            return m_savePoints[index].table;
        }

        // 伝導の Work Graph の裏のメモリ(ドライバが決める。docs/perf.md に残す)
        [[nodiscard]] uint64_t ConductBackingMemoryBytes() const { return m_conductGraph->BackingMemoryBytes(); }

        // 既定のヒープに置いた主なバッファの大きさの和(世界・表・抽出・伝導の Work Graph の裏のメモリ・物理の状態。保存点は除く。
        // 写しの早送りの VRAM の目安。T-0412)
        [[nodiscard]] uint64_t DefaultHeapBytes() const;

        // 気体の区画(T-0592。無ければ HasGas() が false)。テストが読み戻すだけ(フレームの間は COMMON)。
        // GasState = 区画のセルごとの ProbeGasCellState、GasWork = 制御・帳簿など(並びは common/probe_gas_gpu.hlsli と GasHeader)
        [[nodiscard]] bool HasGas() const { return m_gas != nullptr; }
        [[nodiscard]] ID3D12Resource* GasState() const { return m_gasState.Get(); }
        [[nodiscard]] ID3D12Resource* GasWork() const { return m_gasWork.Get(); }
        [[nodiscard]] const ProbeGasHeader& GasHeader() const { return m_gasHeader; }

        // 液体の区画(T-0613。無ければ HasLiquid() が false)。テストが読み戻すだけ(フレームの間は COMMON)。
        // LiquidWork = 制御・帳簿・見出し・面の運動量などの状態(並びは common/probe_liquid_gpu.hlsli と LiquidHeader)
        [[nodiscard]] bool HasLiquid() const { return m_liquidWork != nullptr; }
        [[nodiscard]] ID3D12Resource* LiquidWork() const { return m_liquidWork.Get(); }
        [[nodiscard]] const ProbeLiquidHeader& LiquidHeader() const { return m_liquidHeader; }

        // 区画(気体・液体)のある世界で、表 table へ差し替えられるか(T-0620・T-0670)。区画の作業場は新しい表で作り直し、持ち越す欄は
        // 物質の名前で付け替えるので、物質を足す・消す・物質の値・環境の値・基準の大気が変わる表も通る。断るのは新しい表で区画を
        // 作れない時だけ(気体: 基準の大気が無い・音速の基準が 0 か上限を超える / 液体: 重力が 0 など。理由を返す)。
        // 区画の無い世界はいつも通る。RecordFrame の表の差し替えもこれで検査する
        [[nodiscard]] std::expected<void, std::string> CheckRegionTableSwap(const BakedReactionTable& table) const;

        // 物理(物理なしなら nullptr。T-0098)。テストが読み戻しを読むだけ(記録はフレームのリストの中で ProbeSim がする)
        [[nodiscard]] const GpuPhysics* Physics() const { return m_physics.get(); }

        // --- 巻き戻し(保存点 + 再生。T-0143・ADR-0036。sim/probe_save_point.cpp)---
        // 保存点(刻みの境界の状態の写し。VRAM に置く)を count 個作る。作り直すと前の保存点は消える
        [[nodiscard]] bool CreateSavePoints(ID3D12Device5* device, uint32_t count);
        [[nodiscard]] uint32_t SavePointCount() const { return static_cast<uint32_t>(m_savePoints.size()); }
        // その保存点が持つ状態の刻み(まだ写していなければ UINT64_MAX)。写すリストを記録した時に決まる(GPU が終えたかは呼ぶ側がフェンスで見る)
        [[nodiscard]] uint64_t SavePointTick(uint32_t index) const {
            return index < m_savePoints.size() ? m_savePoints[index].tick : UINT64_MAX;
        }
        // tick より後の刻みの保存点を空にする(巻き戻した後、その先の流れが変わりうるので)
        void DiscardSavePointsAfter(uint64_t tick) {
            for (SavePoint& savePoint : m_savePoints) {
                if (savePoint.tick != UINT64_MAX && savePoint.tick > tick)
                    savePoint.tick = UINT64_MAX;
            }
        }
        // 保存点 1 つの大きさ(docs/perf.md)
        [[nodiscard]] uint64_t SavePointBytes() const;

    private:
        struct FrameSlot {
            // --- 記録 ---
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList10> list;  // 毎フレーム記録し直す

            // --- 入力 ---
            ComPtr<ID3D12Resource> input;      // アップロード(PROBE_INPUT_BYTES)
            std::byte* mappedInput = nullptr;  // Map したまま

            // --- 読み戻し ---
            ComPtr<ID3D12Resource> timestampReadback;  // (MAX_UNITS_PER_FRAME + 2) × 8 バイト
            ComPtr<ID3D12Resource> hashReadback;       // PROBE_HASH_BYTES
            ComPtr<ID3D12Resource>
                radiationHeaderReadback;  // 放射の段の状態の頭(側ごとに RC_GPU_HEADER_WORDS 語。T-1164)

            // 反応表を差し替えたフレームの、表のアップロードと差し替える前の表(このリストを GPU が終えるまで持つ。T-0139)
            std::vector<ComPtr<ID3D12Resource>> keepAlive;
            // 表の差し替えで作り直す前の気体の箱(同じく、このリストを GPU が終えるまで持つ。T-0670)
            std::vector<std::unique_ptr<GpuGas>> retiredGas;

            // 最後に記録した範囲(ReadFrame が、どの刻みのハッシュとどの単位の時間かを知るため)
            uint64_t firstTick = 0;
            uint32_t firstUnit = 0;
            uint32_t unitCount = 0;
        };

        ProbeSim(const ProbeSimOptions& options, gpu::ReadbackRing&& events, gpu::DebugRing&& debugRing,
                 gpu::WorkGraphStats&& graphStats, gpu::GraphTrace&& graphTrace)
            : m_options(options),
              m_events(std::move(events)),
              m_debugRing(std::move(debugRing)),
              m_graphStats(std::move(graphStats)),
              m_graphTrace(std::move(graphTrace)) {}

        [[nodiscard]] uint32_t BusyUnitCount() const { return m_options.busyIterations > 0 ? m_options.busyPieces : 0; }
        [[nodiscard]] uint32_t PhysicsUnitCount() const { return m_physics ? 1 : 0; }

        // --- 作る ---
        [[nodiscard]] bool CreatePipelines(ID3D12Device5* device);
        [[nodiscard]] bool CreateConductGraph(ID3D12Device5* device);
        [[nodiscard]] bool CreateBuffers(ID3D12Device5* device);
        [[nodiscard]] bool CreateWorld(ID3D12Device5* device, const BakedReactionTable& table,
                                       std::span<const reaction::RxCell> initialWorld);
        void RecordInitialization(ID3D12GraphicsCommandList10* list);
        [[nodiscard]] bool CreateFrameSlots(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE listType);
        [[nodiscard]] std::expected<void, std::string> CreatePhysics(ID3D12Device5* device);
        [[nodiscard]] std::expected<void, std::string> CreateGas(ID3D12Device5* device,
                                                                 const BakedReactionTable& table);
        [[nodiscard]] std::expected<void, std::string> BuildGasWork(ID3D12Device5* device,
                                                                    const BakedReactionTable& table);
        [[nodiscard]] std::expected<void, std::string> CreateLiquid(ID3D12Device5* device,
                                                                    const BakedReactionTable& table);
        [[nodiscard]] std::expected<void, std::string> UploadLiquidHeader(ID3D12Device5* device,
                                                                          const BakedReactionTable& table);
        // 熱の放射の段(T-1154。sim/probe_sim_radiation.cpp)
        [[nodiscard]] std::expected<void, std::string> CreateRadiation(ID3D12Device5* device,
                                                                       const BakedReactionTable& table);
        [[nodiscard]] bool MakeRadiationLights(ID3D12Device5* device, const BakedReactionTable& table);

        // --- 入力とコマンド ---
        [[nodiscard]] bool ValidateInput(uint32_t slot, const ProbeFrameInput& input) const;
        [[nodiscard]] bool ValidateCommands(const ProbeFrameInput& input) const;
        void WriteInput(FrameSlot& frame, const ProbeFrameInput& input) const;
        void RecordEnqueue(ID3D12GraphicsCommandList10* list, uint32_t commandCount) const;
        void TrackCommands(std::span<const ProbeCommand> commands, uint64_t nextApplyTick);

        // --- 単位の記録 ---
        void BindRootArguments(ID3D12GraphicsCommandList10* list, ID3D12Resource* input) const;
        void BindRootViews(ID3D12GraphicsCommandList10* list, ID3D12Resource* input) const;
        void RecordUnit(ID3D12GraphicsCommandList10* list, ID3D12Resource* input, uint64_t tick, uint32_t unit,
                        bool tableSwapped);
        [[nodiscard]] bool ValidateTableSwap(const ProbeFrameInput& input) const;
        [[nodiscard]] bool RecordTableSwap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                           const BakedReactionTable& table, uint64_t tick);
        [[nodiscard]] bool RecordTableBuffers(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                              const BakedReactionTable& table, uint64_t tick);
        void ApplyEnvironment(const WorldPhysics& environment, uint64_t tick);
        [[nodiscard]] bool RecordSpeciesRemap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                              const SpeciesRemap& remap, uint64_t tick);
        void RecordConduct(ID3D12GraphicsCommandList10* list, ID3D12Resource* input, uint64_t tick);
        void RecordPhysics(ID3D12GraphicsCommandList10* list, ID3D12Resource* input, uint64_t tick);
        void RecordPhysicsHeat(ID3D12GraphicsCommandList10* list, uint64_t tick) const;
        // 気体の段(sim/probe_sim_gas.cpp。適用の単位の中、物理の熱・表の作り直しの後・起こす刻みの来たブロックの前)。
        // 区画 → 気体の箱(ProbeSim のルート署名)→ 箱の 1 刻み(GpuGas のルート署名)→ 結び直し(RecordUnit)→ 箱 → 区画
        void RecordGasGather(ID3D12GraphicsCommandList10* list) const;
        void RecordGasStep(ID3D12GraphicsCommandList10* list, uint64_t tick) const;
        void RecordGasScatter(ID3D12GraphicsCommandList10* list) const;
        void RecordGasInitialization(ID3D12GraphicsCommandList10* list) const;
        // 状態のハッシュの単位(HashCells の後)で、気体の欄と帳簿の寄与を足す(T-0620)
        void RecordGasHash(ID3D12GraphicsCommandList10* list) const;
        // 区画のある世界の表の差し替え(CheckRegionTableSwap の気体・液体の分。新しい表で区画を作れるか)
        [[nodiscard]] std::expected<void, std::string> CheckGasTableSwap(const BakedReactionTable& table) const;
        // 液体の段(sim/probe_sim_liquid.cpp。気体の段の後・起こす刻みの来たブロックの前。CPU の (1c))
        void RecordLiquid(ID3D12GraphicsCommandList10* list) const;
        void RecordLiquidInitialization(ID3D12GraphicsCommandList10* list) const;
        void RecordLiquidHash(ID3D12GraphicsCommandList10* list) const;
        // 熱の放射の段(液体の段の後・起こす刻みの来たブロックの前。CPU の (1d)。T-1154)
        void RecordRadiationInitialization(ID3D12GraphicsCommandList10* list);
        void RecordRadiationLights(ID3D12GraphicsCommandList10* list) const;
        [[nodiscard]] bool RecordRadiationTableSwap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                                    const BakedReactionTable& table);
        // 段の間だけ u15〜u17 を借りる(段ごとに結ぶものが違う: probe_radiation.hlsl の頭)
        void BindRadiationViews(ID3D12GraphicsCommandList10* list, ID3D12Resource* first, ID3D12Resource* second,
                                ID3D12Resource* third) const;
        void RecordRadiation(ID3D12GraphicsCommandList10* list, ID3D12Resource* input, uint64_t tick);
        void RecordRadiationHash(ID3D12GraphicsCommandList10* list, ID3D12Resource* input, uint64_t tick);
        void MarkRadiation(ID3D12GraphicsCommandList10* list, ProbeRadiationStage stage);
        void RecordRadiationSide(ID3D12GraphicsCommandList10* list, GpuCascadeLight& side, uint64_t tick,
                                 gpu::StageStamps* stamps, ProbeRadiationStage first);
        [[nodiscard]] bool RadiationSkips() const;
        [[nodiscard]] std::expected<void, std::string> CheckLiquidTableSwap(const BakedReactionTable& table) const;
        // 表の差し替えで区画の作業場を作り直す(T-0670。sim/probe_sim_gas.cpp・probe_sim_liquid.cpp)。差し替えは持ち越す欄を写し、
        // 表の違う保存点へ戻す時は作り直すだけ(中身は保存点が写す)。どれも m_tableCopy が今の表のうちに呼ぶ
        [[nodiscard]] bool RecordRegionTableSwap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                                 const BakedReactionTable& table, const SpeciesRemap& remap);
        [[nodiscard]] bool RecordRegionsForRestore(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                                   const BakedReactionTable& table);
        void RecordRegionWorkStates(ID3D12GraphicsCommandList10* list, D3D12_RESOURCE_STATES before,
                                    D3D12_RESOURCE_STATES after) const;
        [[nodiscard]] bool GasWorkChanges(const BakedReactionTable& table, const SpeciesRemap& remap) const;
        [[nodiscard]] bool RecordGasTableSwap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                              const BakedReactionTable& table, const SpeciesRemap& remap);
        [[nodiscard]] bool RecordGasForRestore(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                               const BakedReactionTable& table, const SpeciesRemap& remap);
        void RetireGas(FrameSlot& frame);
        [[nodiscard]] bool LiquidWorkChanges(const BakedReactionTable& table, const SpeciesRemap& remap) const;
        [[nodiscard]] std::expected<ComPtr<ID3D12Resource>, std::string> RebuildLiquidWork(
            ID3D12Device5* device, FrameSlot& frame, const BakedReactionTable& table);
        [[nodiscard]] bool RecordLiquidTableSwap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                                 const BakedReactionTable& table, const SpeciesRemap& remap);
        [[nodiscard]] bool RecordLiquidForRestore(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                                  const BakedReactionTable& table, const SpeciesRemap& remap);
        // 区画のある世界の表の差し替え(CheckRegionTableSwap)と写しの早送り(写す元が同じ区画)の約束
        [[nodiscard]] bool ValidateRegions(const ProbeFrameInput& input) const;
        void RecordPhysicsInitialization(ID3D12GraphicsCommandList10* list, ID3D12Resource* input);
        void RecordActiveListStates(ID3D12GraphicsCommandList10* list, D3D12_RESOURCE_STATES before,
                                    D3D12_RESOURCE_STATES after) const;
        void RecordExtract(ID3D12GraphicsCommandList10* list, uint64_t tick, uint32_t target) const;
        void RecordSolidMark(ID3D12GraphicsCommandList10* list, uint64_t tick, uint32_t target) const;
        [[nodiscard]] bool CreateSolidMarkPipeline(ID3D12Device5* device);
        void RecordExtractAndHook(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick,
                                  const ProbeFrameInput& input);

        // --- 読み戻し ---
        void RecordReadbacks(ID3D12GraphicsCommandList10* list, uint32_t slot, bool hasHash) const;
        void RecordRadiationHeaderReadback(ID3D12GraphicsCommandList10* list, uint32_t slot) const;
        void ReadRadiationHeader(const FrameSlot& frame, ProbeFrameReadback& result);

        // --- 巻き戻し(sim/probe_save_point.cpp)---
        // 保存点に写す世界の部分。generationBytes > 0 のもの(セル・熱)は S(tick) の世代だけを写し、戻すときは 2 世代に写す
        // (予定していないブロックは 2 世代とも S(t) と同じ値。予定したブロックは刻み t がもう一方の世代を全部書き直す。probe_sim.hlsli)
        struct StateRegion {
            ID3D12Resource* resource = nullptr;
            uint64_t offset = 0;
            uint64_t bytes = 0;
            uint64_t generationBytes = 0;
        };

        struct SavePoint {
            uint64_t tick = UINT64_MAX;                   // UINT64_MAX = 空
            std::vector<ComPtr<ID3D12Resource>> buffers;  // StateRegions の順
            GpuPhysicsCursor physics;

            // --- その境界で世界が使っていた表(戻す時に表も戻す。差し替えをまたいで戻れる。T-0548・ADR-0246)---
            BakedReactionTable table;
            uint64_t tableSerial = UINT64_MAX;  // m_tableSerial の写し(同じなら表を写し直さない)
        };

        [[nodiscard]] std::vector<StateRegion> StateRegions(uint64_t tick) const;
        [[nodiscard]] bool ValidateSavePoints(const ProbeFrameInput& input) const;
        [[nodiscard]] bool RecordSave(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t index,
                                      uint64_t tick);
        [[nodiscard]] bool RecordRestore(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t index);
        [[nodiscard]] bool ValidateAdopt(const ProbeFrameInput& input) const;
        void RecordAdopt(ID3D12GraphicsCommandList10* list, const ProbeSim& source, uint64_t tick);
        void RecordOverwriteState(ID3D12GraphicsCommandList10* list, std::span<const StateRegion> from);
        void ResetCommandMirror();
        [[nodiscard]] std::vector<ProbeTickHash> ReadHashes(const FrameSlot& frame) const;

        ProbeSimOptions m_options;

        // --- パイプライン ---
        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12PipelineState> m_enqueuePipeline;
        ComPtr<ID3D12PipelineState> m_applyPipeline;
        ComPtr<ID3D12PipelineState> m_wakeDuePipeline;         // 起こす刻みの来たブロックを一覧へ(待ちの丸め。T-0122)
        ComPtr<ID3D12PipelineState> m_addPhysicsHeatPipeline;  // 物理の熱をセルへ足す(T-0561)
        ComPtr<ID3D12PipelineState> m_finishPhysicsHeatPipeline;  // 足したセルのキャッシュとブロックの印(T-0561)
        ComPtr<ID3D12PipelineState>
            m_refreshTablePipeline;  // 表を差し替えた刻み: 熱のキャッシュと全部のブロックを起こす(T-0139)
        ComPtr<ID3D12PipelineState>
            m_remapSpeciesPipeline;  // 物質の一覧が変わる差し替え: セルの物質を付け替える(T-0223)
        ComPtr<ID3D12PipelineState> m_busyPipeline;
        ComPtr<ID3D12PipelineState> m_hashCellsPipeline;
        ComPtr<ID3D12PipelineState> m_flushEventsPipeline;
        ComPtr<ID3D12PipelineState> m_extractPipeline;
        // 抽出の固い物の印(viewSolidMark の時だけ。shaders/sim/probe_surface.hlsl。T-1441)
        ComPtr<ID3D12RootSignature> m_solidMarkRootSignature;
        ComPtr<ID3D12PipelineState> m_solidMarkPipeline;

        // --- 伝導の Work Graph ---
        std::unique_ptr<gpu::WorkGraph> m_conductGraph;  // 伝導(shaders/sim/probe_conduct.hlsl)
        uint32_t m_conductEntrypoint = 0;                // WakeBlocks の入口の番号
        bool m_conductInitialized = false;               // 裏のメモリを初期化するリストを記録したか(最初の 1 回だけ)

        // --- 世界と抽出 ---
        ComPtr<ID3D12Resource> m_cells;    // 2 世代 × PROBE_CELL_COUNT × RxCell
        ComPtr<ID3D12Resource> m_thermal;  // 2 世代 × PROBE_CELL_COUNT × HcThermalCache
        // 反応の表(物質・規則・索引・速度。既定のヒープ)と、初めの世界・表のアップロード(最初のフレームで写す。以後は使わない)
        std::array<ComPtr<ID3D12Resource>, 4> m_reactionTable;
        ComPtr<ID3D12Resource> m_speciesRemap;  // 最後に使った付け替えの表(t5。無ければ入力を仮に結ぶ。T-0223)
        BakedReactionTable m_tableCopy;         // GPU が使っている表の写し(付け替えの表を作る。T-0223)
        uint64_t m_tableSerial = 0;             // 今の表の通し番号(保存点が同じ表かを見る。T-0548)
        uint64_t m_lastTableSerial = 0;         // 配った通し番号の最後(結び直すたびに新しい番号。戻しても使い回さない)
        // 表 4 つ・セル・キャッシュ(1 世代ぶん。2 世代に写す)・予定の印(初めの起こす刻みの印。ProbeInitialScheduleWords)
        std::array<ComPtr<ID3D12Resource>, 7> m_initialUploads;
        bool m_initialized = false;
        std::array<uint32_t, PROBE_VIEW_SPECIES_COUNT> m_viewSpecies{};  // 抽出に写す物質(ProbeViewSpecies)
        uint32_t m_speciesCount = 0;  // 今の表の物質の数(適用の単位の引数。置くコマンドの検査。T-0222)
        std::array<ComPtr<ID3D12Resource>, PROBE_EXTRACTION_COUNT> m_extractions;
        ComPtr<ID3D12Resource> m_busySink;

        // --- 物理(T-0098)---
        std::unique_ptr<GpuPhysics> m_physics;
        int64_t m_physicsRate = 0;  // 物理の 1 秒あたりの小刻みの数(押す力積の計算。フレームの入力の見出しで渡す)
        bool m_physicsInitialized = false;

        // --- 気体の区画(T-0592。shaders/sim/probe_gas_tick.hlsl。区画が無ければ m_gas は nullptr)---
        std::unique_ptr<GpuGas> m_gas;       // 気体の箱の 1 刻み(gas_step.hlsl)
        ComPtr<ID3D12Resource> m_gasState;   // 区画のセルごとの ProbeGasCellState(作った時は 0 = 静止)
        ComPtr<ID3D12Resource> m_gasWork;    // 制御・設定・見出し・帳簿など(probe_gas_gpu.hlsli)
        ComPtr<ID3D12Resource> m_gasUpload;  // gasWork の初めの中身(最初のフレームで写す)
        ProbeGasHeader m_gasHeader{};
        bool m_gasViscous = false;  // 気体の粘りの段を投げるか(表の環境の値と気体の物質の粘りから。T-0775)
        std::array<ComPtr<ID3D12PipelineState>, 8> m_gasPipelines;  // GasBegin〜GasFinish(呼ぶ順)・GasHash

        // --- 液体の区画(T-0613。shaders/sim/probe_liquid_tick.hlsl。区画が無ければ m_liquidWork は nullptr)---
        ComPtr<ID3D12Resource> m_liquidWork;    // 制御・帳簿・見出し・状態・作業の値(probe_liquid_gpu.hlsli)
        ComPtr<ID3D12Resource> m_liquidUpload;  // liquidWork の見出しと物質ごとの値(最初のフレームで写す)
        ProbeLiquidHeader m_liquidHeader{};
        std::array<ComPtr<ID3D12PipelineState>, 11>
            m_liquidPipelines;  // LiquidRead〜LiquidSettleCells(呼ぶ順)・LiquidHash

        // --- 熱の放射の段(T-1154・D-670。shaders/sim/probe_radiation.hlsl + cascade_light.hlsl。切った時・物質の無い表では無い)---
        std::optional<GpuCascadeLight>
            m_cascade;  // 距離ごとの段(自分のルート署名。作業と状態のバッファ)。参照の温度の形では正の側
        // 参照の温度の形(D-671・T-1164)の負の側(参照 − 自分。作業と状態の並びは正の側と同じ。0 K の空の世界では無い)
        std::optional<GpuCascadeLight> m_cascadeNegative;
        bool m_radiationOverflowLogged = false;             // 溢れを 1 度だけ Error に出す
        std::optional<gpu::StageStamps> m_radiationStamps;  // 段ごとの GPU 時間(測りの時だけ。T-1161)
        // 放射の写しの段を最後に記録した刻み(T-1228。無い = 次は全部写す。保存点へ戻す・写しの早送りで無くす)
        std::optional<uint64_t> m_radiationGridTick;
        ComPtr<ID3D12Resource> m_radiationLights;        // 物質の光の値(表ごと。段の間は u17 に結ぶ)
        ComPtr<ID3D12Resource> m_radiationLightsUpload;  // その写しの元
        std::array<ComPtr<ID3D12PipelineState>, 3>
            m_radiationPipelines;  // RadiationGrid・RadiationApply・RadiationHash

        // --- 刻みの道具(表・キュー・イベント・活性)---
        ComPtr<ID3D12Resource> m_hashes;        // ハッシュの表(PROBE_HASH_BYTES)
        ComPtr<ID3D12Resource> m_commandQueue;  // GPU のコマンドキュー(PROBE_COMMAND_QUEUE_BYTES)
        ComPtr<ID3D12Resource> m_tickEvents;    // 刻みの中のイベントの一時置き場(PROBE_TICK_EVENT_BYTES)

        // 活性の一覧(刻みの偶奇で 2 組。PROBE_ACTIVE_LIST_BYTES)。フレームの中では UAV、伝導の間だけ入力の組を GPU の入力の状態にする
        std::array<ComPtr<ID3D12Resource>, 2> m_activeLists;
        ComPtr<ID3D12Resource> m_blockSchedule;  // 予定の印(PROBE_SCHEDULE_BYTES)

        // --- 読み戻しとフレームの枠 ---
        gpu::ReadbackRing m_events;
        gpu::DebugRing m_debugRing;
        gpu::WorkGraphStats m_graphStats;      // 伝導のグラフのノードのカウンタ(T-0008)
        gpu::GraphTrace m_graphTrace;          // 伝導の連鎖のトレース(T-0087)
        ComPtr<ID3D12QueryHeap> m_timestamps;  // slot ごとに MAX_UNITS_PER_FRAME + 2
        std::array<FrameSlot, FRAME_SLOT_COUNT> m_slots;

        // --- 巻き戻し(T-0143)---
        std::vector<SavePoint> m_savePoints;
        ComPtr<ID3D12Resource> m_zeroQueueHeader;  // 0 の 16 バイト(戻すときにコマンドキューを空にする)

        // --- GPU のコマンドキューの CPU 側の控え(足すのは CPU だけなので、末尾と待っている数を CPU が知っている)---
        struct QueuedTick {
            uint64_t targetTick = 0;
            uint32_t count = 0;
        };

        uint32_t m_commandTail = 0;             // 足した総数(GPU の末尾と同じ。2^32 で一周)
        uint32_t m_queuedCommandCount = 0;      // まだ適用の単位を記録していないコマンドの数
        std::vector<QueuedTick> m_queuedTicks;  // その内訳(targetTick の昇順)
        bool m_hasEnqueued = false;
        ProbeCommand m_lastEnqueued;  // 最後に足したコマンド(並びの確認)
    };

    // --- 初めの世界(T-0089)---

    // 表の世界の組み立て(パッケージの world_cells。T-0398・ADR-0172)から 1 世代ぶんのセル(PROBE_CELL_COUNT 個)を作る。
    // 領域を層の順に重ね書きし、格子の外は捨てる。組み立てが無い表(ブランク)なら MakeBlankProbeWorld と同じ全部空のセル。
    // サンプルの世界(D-456。data/packages/combustion_test/world_cells.luau)は 300 K の空気の中に木箱(8³ セル・壁の厚さ 1)
    [[nodiscard]] std::vector<reaction::RxCell> MakeProbeInitialWorld(const BakedReactionTable& table);

    // ブランクの世界(D-455・T-0371): 1 世代ぶんのセルが全部空(物質なし・エネルギー 0)。どの表でも何も起きない
    [[nodiscard]] std::vector<reaction::RxCell> MakeBlankProbeWorld();

    // 表の世界の組み立ての流れる所(D-510・T-0724: 基準の大気があれば気体・重力があれば液体が世界いっぱい)を options の gas・liquid に書く。
    // 流れない(基準の大気・重力が無い)なら gas・liquid を空にする。アプリの世界・写しの世界・指標の写しが同じ区画で作るように、作る所は全部これを通す。
    // 気体の乱数の丸めの種は 0(アプリにはまだ世界のシードが無い。同じ表なら同じ世界)
    void SetLayoutRegions(const WorldLayout& layout, ProbeSimOptions& options);

    // 抽出に写す物質(パッケージの view_quantities の slot_1〜3。描画の色分け。書いていない枠は 0。T-0399)
    [[nodiscard]] std::array<uint32_t, PROBE_VIEW_SPECIES_COUNT> ProbeViewSpecies(const BakedReactionTable& table);

    // --- CPU リファレンス(GPU とビット一致するはずのもの。D-307・CLAUDE.md 原則 4)---

    // 全部のセルを毎刻み計算する(活性を使わない)。GPU は活性のブロックだけを計算するので、一致すれば活性の取り方も正しい
    // (眠っているブロックは、計算しても変わらないことが規則で決まっている。probe_sim.hlsli の「活性」)。
    // 予定のブロックの数は、変わった・まだ進めるブロックの記録から GPU と同じ規則で予想する
    // 放射の段(T-0585・ADR-0263。CPU だけ。GPU は T-0586)。物質の radiation_absorption_mm2_per_mol を書いた表でだけ動く
    struct ProbeRadiationOptions {
        uint64_t seed = 0;  // 向きの組と線の格子のずれを決める世界の種(R6。sim/radiation_lines)
    };

    // 最後の Advance の放射の段(RC)で起きたこと。量は 2^−16 mJ(RC_ENERGY_SHIFT)
    struct ProbeCascadeReport {
        bool ran = false;                // 段を流した(表に物質がある。D-670)
        uint64_t emitted = 0;            // セルから引いた(熱で放った。待たせた分も含む)
        uint64_t absorbed = 0;           // セルへ足した
        uint64_t escaped = 0;            // 世界の外へ出た(帳簿の出。参照の温度の形では 正 − 負 の mod 2^64)
        int64_t rounding = 0;            // mJ に丸めた端数(セルへ当てなかった分。帳簿の「丸め」。正 = 世界から消えた)
        int64_t appliedMilliJoules = 0;  // セルのエネルギーの変化の和(mJ)
        uint32_t changedCells = 0;       // エネルギーが変わったセル
        uint32_t negativeCells = 0;      // 当てた後に温度が 0 K 以下になったセル(陽の段の安定の見張り。0 であること)
        uint64_t rays = 0;               // 歩いた光線の数(費用の目安)

        // --- 写しの印の確かめ(T-1228 段 1。ProbeReference::CheckCascadeGridMarks を入れた時だけ)---
        uint32_t copiedBlocks = 0;  // 変わった印で写し直したブロック(全部写した刻みは PROBE_BLOCK_COUNT)
        uint32_t staleCells = 0;    // 印で写した格子が、刻みの初めのセルから作った格子と違ったセル(0 であること)
    };

    // 熱の放射の写しの段が、前に写した刻み lastGridTick の後でブロックを写し直すか(T-1228 段 1・ADR-0500 決定 4。GPU の RadiationGrid と同じ)。
    // 刻み t の写しより前の変化の印は ≤ t(t − 1 の伝導 = ProbeChangeMark(t − 1)・t の適用 = ProbeChangeMark(t) − 1)、写しの後
    // (当てる段・伝導・次の刻みの適用)の印は ≥ t なので、印 ≥ 前に写した刻み のブロックを写せば落とさない(t のものを 2 回写すのは多めに拾うだけ)
    [[nodiscard]] constexpr bool ProbeRadiationBlockStale(uint64_t changedMark, uint64_t lastGridTick) {
        return changedMark >= lastGridTick;
    }

    // 最後の Advance の放射の段で起きたこと
    struct ProbeRadiationReport {
        uint64_t pairs = 0;             // 線が見つけた対の数
        uint32_t absorbingCells = 0;    // 吸収率が 0 でないセル
        uint32_t changedCells = 0;      // エネルギーが変わったセル
        uint64_t movedMilliJoules = 0;  // 動いたエネルギー(減ったセルの和)
    };

    class ProbeReference {
    public:
        // initialWorld が空なら MakeProbeInitialWorld(ProbeSimOptions::initialWorld と同じ)
        explicit ProbeReference(const BakedReactionTable& table, std::span<const reaction::RxCell> initialWorld = {});

        // 刻み tick を 1 つ進める(targetTick == tick のコマンドを並びの順に適用 → 伝導と反応)。
        // newTable があれば、刻みの始めに表をそれに差し替える(GPU の ProbeFrameInput::tableSwap と同じ。呼ぶ側が持ち続ける。T-0139)。
        // 物質の一覧が違う表なら、先に 2 世代のセルの物質を名前で付け替える(T-0223・ADR-0065。BuildSpeciesRemap が通る表であること)
        // heat は物理の熱の入口(前の刻みの PhysicsWorld::HeatEntries。T-0542): コマンドの後に、入口の位置のセルへ milliJoules を足す
        void Advance(uint64_t tick, std::span<const ProbeCommand> commands,
                     const BakedReactionTable* newTable = nullptr, std::span<const physics::PxHeatEntry> heat = {});

        // 刻み tick の始めの状態 S(tick)(= tick 回進めた後)
        [[nodiscard]] std::span<const reaction::RxCell> State(uint64_t tick) const;

        // 同じく、熱のキャッシュ(抽出の温度を作るのに使う)
        [[nodiscard]] std::span<const reaction::HcThermalCache> Caches(uint64_t tick) const;

        // 最後に物質を付け替えた差し替えで起きたこと(刻みの始めの世代の分。付け替えていなければ 0。T-0223)
        [[nodiscard]] const SpeciesRemapReport& LastRemapReport() const { return m_remapReport; }

        // S(tick) の要約(GPU のハッシュの表の hash と同じ値 = セルの和 + 区画の気体・液体の欄と帳簿の寄与〔T-0620〕)。
        // tick は最後の Advance の次の刻み
        [[nodiscard]] uint64_t StateHash(uint64_t tick) const;

        // 最後の Advance のつつきが足したエネルギー(mJ。GPU の表の sourceEnergy と同じ)
        [[nodiscard]] uint64_t SourceEnergy() const { return m_sourceEnergy; }

        // 気体の区画を載せる(T-0590・ADR-0256。CPU だけ。GPU は T-0592)。次の Advance から、コマンドと物理の熱の入口の後・
        // 伝導と反応の前に気体の 1 刻みを入れる。区画が空・基準の大気が無い表などは断る(呼ばなければ今までと同じ)
        [[nodiscard]] std::expected<void, std::string> EnableGas(const ProbeGasOptions& options);
        [[nodiscard]] const ProbeGasField* GasField() const { return m_gas ? &*m_gas : nullptr; }
        [[nodiscard]] const ProbeGasStepReport& LastGasReport() const { return m_gasReport; }

        // 放射の段を入れる(T-0585・ADR-0263。CPU だけ)。次の Advance から、気体の段の後・伝導と反応の前に放射の 1 刻みを入れる。
        // 表の物質がどれも a を書いていなければ何もしない(呼ばなければ今までと同じ)
        // 対の形(ADR-0262。退く道・比べる参照)。入れると既定の RC の段は流さない(1 つの世界に放射の段は 1 つ)
        void EnableRadiation(const ProbeRadiationOptions& options) { m_radiation = options; }
        [[nodiscard]] const ProbeRadiationReport& LastRadiationReport() const { return m_radiationReport; }

        // 熱の放射の既定の段(RC。T-1113)。既定で入っている。持ち越し(照り返し・組を待つ光)はハッシュに入る(D-619)。
        // 参照の温度は作った時の表で決める(GPU と同じ。ProbeCascadeReferenceMk)
        void SetCascadeRadiation(const ProbeCascadeOptions& options) { m_cascade = options; }
        // 今の参照の温度(mK。0 = 外は 0 K の空)
        [[nodiscard]] uint32_t CascadeReferenceMk() const;
        [[nodiscard]] const ProbeCascadeOptions& CascadeRadiation() const { return m_cascade; }
        // 写しの印の確かめ(T-1228 段 1。試験用。結果は変わらない): 刻みの初めの格子とは別に、前に写した刻みの後で変わった印の
        // ブロックだけを写し直す格子を持ち、毎刻み比べて違ったセルを LastCascadeReport().staleCells に数える(GPU の RadiationGrid の約束)
        void CheckCascadeGridMarks(bool enabled) { m_cascadeMarkCheck = enabled; }
        // セルごとの当てた量を残す(T-1156。測り用。結果は変わらない): 最後の Advance の放射の段がセルへ当てた mJ(PROBE_CELL_COUNT 個。
        // 入れていない時・段を流さなかった刻みは空)。燃え広がりの熱の内訳(放射の分 = これ、残り = 伝導と反応と流れ)を測る
        void KeepCascadeCellNet(bool enabled) { m_cascadeKeepNet = enabled; }
        [[nodiscard]] std::span<const int64_t> LastCascadeCellNet() const { return m_cascadeCellNet; }
        [[nodiscard]] const ProbeCascadeReport& LastCascadeReport() const { return m_cascadeReport; }
        [[nodiscard]] const CascadeCarry& CascadeRadiationCarry() const { return m_cascadeCarry; }
        // 参照の温度との差の負の側の持ち越し(referenceMk が 0 なら空。量はセルから借りた分 = 保存の和では引く)
        [[nodiscard]] const CascadeCarry& CascadeRadiationCarryNegative() const { return m_cascadeCarryNegative; }
        // セルの外にある放射のエネルギー(2^−16 mJ の mod 2^64)= 持ち越しの和 + これまでに世界の外へ出た分 + 丸めの端数。
        // 保存: ProbeEnergySum × 2^16 + これ − Σ つつき × 2^16 が刻みによらず一定(放射の段の無い世界では 0)
        [[nodiscard]] uint64_t CascadeRadiationUnits() const;
        // 液体の区画を載せる(T-0609・ADR-0266。CPU だけ)。次の Advance から、気体の後・伝導と反応の前に液体の 1 刻みを入れる。
        // 区画が空・重力が 0 の表などは断る(呼ばなければ今までと同じ)
        [[nodiscard]] std::expected<void, std::string> EnableLiquid(const ProbeLiquidOptions& options);
        [[nodiscard]] const ProbeLiquidField* LiquidField() const { return m_liquid ? &*m_liquid : nullptr; }
        [[nodiscard]] const ProbeLiquidStepReport& LastLiquidReport() const { return m_liquidReport; }

        // 最後の Advance で物理の熱の入口が足したエネルギー(mJ。T-0542)
        [[nodiscard]] int64_t PhysicsHeatEnergy() const { return m_physicsHeatEnergy; }

        // 最後の Advance で GPU が伝導と反応を計算するはずのブロックの数
        [[nodiscard]] uint32_t ScheduledBlocks() const { return m_scheduledBlocks; }

        // 最後の Advance で、待ちが来て起きたブロック(前の刻みに計算しなかったのに評価が要る。GPU の WakeDueBlocks が一覧に足す数)
        [[nodiscard]] uint32_t WokenBlocks() const { return m_wokenBlocks; }

        // 最後の Advance で反応の上限に当たったセルの数(GPU が計算するブロックのセルだけ。GPU の表の limits と同じ。T-0177)
        [[nodiscard]] ProbeLimitCounts Limits() const { return m_limits; }

        // 最後の Advance の、ブロックごとの結果(PROBE_BLOCK_COUNT 個の PROBE_BLOCK_FLAG_* の組み合わせ。0 でなければ次の刻みの予定の種。
        // トレースの予想に使う。sim/probe_trace.h)
        [[nodiscard]] std::span<const uint8_t> BlockFlags() const { return m_blockFlags; }

        // ブロックごとの最後に変わった刻みの印(tc。PROBE_BLOCK_COUNT 個。次の Advance の評価が使う値。成分と候補の数の分布を
        // 測る時に読む。T-0163)
        [[nodiscard]] std::span<const uint64_t> ChangedMarks() const { return m_changedMarks; }

    private:
        const BakedReactionTable* m_table;
        std::vector<reaction::RxCell> m_cells;           // 2 世代 × PROBE_CELL_COUNT(GPU と同じ並び)
        std::vector<reaction::HcThermalCache> m_caches;  // 同じ並びの熱のキャッシュ
        std::vector<uint8_t> m_blockFlags;               // 前の刻みのブロックごとの結果(PROBE_BLOCK_COUNT)
        std::vector<uint64_t> m_changedMarks;  // ブロックが最後に変わった刻みの印(tc。待ちの丸め。PROBE_BLOCK_COUNT)
        std::vector<uint8_t> m_scheduled;      // 最後の Advance で予定したブロック(PROBE_BLOCK_COUNT)
        uint64_t m_sourceEnergy = 0;
        int64_t m_physicsHeatEnergy = 0;
        uint32_t m_scheduledBlocks = 0;
        uint32_t m_wokenBlocks = 0;
        ProbeLimitCounts m_limits;
        SpeciesRemapReport m_remapReport;
        std::optional<ProbeGasField> m_gas;  // 気体の区画(T-0590。無ければ流さない)
        ProbeGasStepReport m_gasReport;
        std::optional<ProbeRadiationOptions> m_radiation;  // 放射の段(T-0585。無ければ流さない)
        ProbeRadiationReport m_radiationReport;
        ProbeCascadeOptions m_cascade;  // 熱の放射の既定の段(T-1113)
        uint32_t m_environmentMk = 0;   // 作った時の表の基準の大気の高さ 0 の温度(書かない表は 0。D-671)
        ProbeCascadeReport m_cascadeReport;
        CascadeCarry m_cascadeCarry;               // 次の刻みへの持ち越し(照り返し・組を待つ光)
        CascadeCarry m_cascadeCarryNegative;       // 参照の温度との差の負の側の持ち越し(T-1164)
        uint64_t m_cascadeOutside = 0;             // これまでに世界の外へ出た分 + 丸めの端数(2^−16 mJ の mod 2^64)
        bool m_cascadeMarkCheck = false;           // 写しの印の確かめ(T-1228)
        bool m_cascadeKeepNet = false;             // セルごとの当てた量を残す(T-1156。測り用)
        std::vector<int64_t> m_cascadeCellNet;     // 最後の放射の段がセルへ当てた mJ(残す時だけ)
        CascadeGrid m_markedGrid;                  // 印で写し直す格子(確かめの時だけ)
        std::optional<uint64_t> m_markedGridTick;  // 最後に写した刻み(無い = 次は全部)
        std::optional<ProbeLiquidField> m_liquid;  // 液体の区画(T-0609。無ければ流さない)
        ProbeLiquidStepReport m_liquidReport;

        void RemapSpecies(uint64_t tick, const BakedReactionTable& newTable);
        // 放射の 1 刻み(刻みの初めの温度で対を交換し、current の世代のエネルギーに足す)。変わったブロックを予定の種にする
        void StepRadiation(uint64_t tick, size_t currentBase, std::vector<uint8_t>& seeds);
        // 熱の放射の既定の段(RC。sim/probe_reference_radiation.cpp)。刻みの初めの温度で放ち、current の世代のエネルギーへ当てる
        void StepCascadeRadiation(uint64_t tick, size_t currentBase, std::vector<uint8_t>& seeds);
        // 写しの印の確かめ(T-1228): 印のブロックだけ grid から写し、写した格子が grid と同じか数える
        void CheckMarkedGrid(uint64_t tick, const CascadeGrid& grid);
    };

    // ブロックごとの初めの起こす刻みの印(待ちの丸め。ADR-0018・T-0122): 刻み 0 を tc = 0 で計算してみて、変わるブロックは刻み 0 の印、
    // 変わらないブロックはセルの次に評価の要る刻みの最小(刻み 0 を計算しなくても同じ結果になる)
    [[nodiscard]] std::vector<uint64_t> ProbeInitialBlockWakes(const BakedReactionTable& table,
                                                               std::span<const reaction::RxCell> cells);

    // 予定の印のバッファ(PROBE_SCHEDULE_BYTES)の初めの中身: 予定と tc は 0、起こす刻みは ProbeInitialBlockWakes
    [[nodiscard]] std::vector<uint32_t> ProbeInitialScheduleWords(const BakedReactionTable& table,
                                                                  std::span<const reaction::RxCell> cells);

    // 状態のハッシュ = Σ ProbeCellHash(セルの番号, セル)(mod 2^64)。GPU のハッシュの単位と同じ値になる
    [[nodiscard]] uint64_t ProbeStateHash(std::span<const reaction::RxCell> cells);

    // エネルギーの合計(Σ mJ の mod 2^64。GPU の表のエネルギーの合計と同じ値になる)
    [[nodiscard]] uint64_t ProbeEnergySum(std::span<const reaction::RxCell> cells);

    // 抽出のセルの部分(PROBE_CELL_COUNT × PROBE_EXTRACTION_CELL_WORDS 語: 温度と見る物質 3 つ)を CPU で作る。GPU の Extract と同じ値
    [[nodiscard]] std::vector<uint32_t> MakeProbeExtractionCells(
        std::span<const reaction::RxCell> cells, std::span<const reaction::HcThermalCache> caches,
        const std::array<uint32_t, PROBE_VIEW_SPECIES_COUNT>& viewSpecies);

    // 抽出の語の要約(比べるため。順番に依存する FNV 風の混ぜ方)
    [[nodiscard]] uint64_t ProbeExtractionHash(std::span<const uint32_t> words);

}  // namespace bicameral::sim
