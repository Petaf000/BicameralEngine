// gpu_probe_sim_test.cpp — 仮の刻み(sim/probe_sim)を単位の列として GPU で走らせ、CPU リファレンスとビット一致するかを確かめる
// (T-0004・T-0012・T-0086・T-0005・T-0089)。
//
// 確かめること:
//   - (T-0005・T-0089)伝導と反応は Work Graph が活性のブロックだけを計算し、CPU は全部のセルを計算する。それでも刻みごとのハッシュ・
//     エネルギーの合計が一致し、GPU が計算したブロックの数が CPU の予想(変わった・まだ進めるブロック + つついたブロック + その 6 面の隣)と同じ。
//     エネルギーはつつき(湧き出し)の分だけ変わる。木箱の壁をつついて、反応が起きる場面を入れる
//   - (06「テスト」の 1 つ目)同じ刻みの数とコマンドなら、フレームへの単位の分け方(1 刻みずつ / 8 刻みずつ / 1 単位ずつ /
//     刻みの途中で切るばらばら / 重さの単位を足して分ける)を変えても、GPU が刻みごとに取った状態のハッシュ列が CPU リファレンスと一致する。
//     コマンドは数刻み先まで先に GPU のキューへ足す(キューの中で自分の刻みまで待つ。フレームの切れ目と関係なく適用される)
//   - 最後の抽出(描画が読むもの。温度と見る物質 3 つ)が、最後の刻みの状態から CPU で作ったものと一致する
//   - (T-0008)伝導のグラフのノードのカウンタ: ConductBlock の起動の数 = WakeBlocks の出力の数 = CPU が予想した計算するブロックの数の合計。
//     分け方を変えてもカウンタは同じ(決定的)。上限に当たったもの・近づいたものは無い
//   - イベントが (刻み, 種類, 場所) の順に並んで戻る(足した順と違う刻みも入れる)。一時置き場が溢れたら落とした数が合う
//   - (06「テスト」の 2 つ目・15 §2)窓の操作のようにフレームの途中で届くコマンドを記録し、再生ファイルに書いて読み、
//     別の分け方で再生して同じハッシュ列になる
//   - (T-0139)反応表を刻みの途中で差し替えても(速度と熱容量を変えた表)、差し替えた刻みから CPU リファレンスと毎刻みビット一致する
//     (分け方を変えても。差し替えの印のコマンドは GPU の適用では何もしない)
//   - (T-0223)物質を足す・消す表(水素を足し、セルロースを消す)に差し替えても、セルの物質の付け替え(RxRemapCell)を含めて毎刻みビット一致する
//   - (T-0177)反応の上限に当たったセルの数(9 種目を待たせた・規則を選んだ)が刻みごとに CPU と同じ。燃える木箱では 0、上限の試験の表
//     (reaction_limits_table.h)のセルを置いた世界では両方とも 0 でない
//   - debug layer のエラーが 0 件
// 引数: gpu_test_options.h(--warp)。キューは compute だけ(シミュは compute キュー。06 §4)。
//   --part all|framings|tables: 流す組(既定 all)。framings = 分け方・イベントの溢れ・記録と再生・遅い起こし、
//     tables = 表の差し替え・物質の付け替え・反応の上限。ctest は GPU の順番待ち(D-460)に合わせて 2 本に分ける(T-0426。比べ方は同じ)。
//     組ごとの秒をログに出す
#include <algorithm>
#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "reaction_limits_table.h"
#include "reaction_test_table.h"
#include "save/replay_session.h"
#include "sim/probe_sim.h"
#include "sim/species_remap.h"

using namespace bicameral;
using namespace bicameral::sim;  // probe_sim.hlsli の定数(PROBE_*)

namespace {

    constexpr uint64_t TOTAL_TICKS = 40;
    constexpr uint32_t TEST_BUSY_ITERATIONS = 64;  // 重さの単位を入れる分け方で(結果に入らないことを確かめる)
    constexpr uint32_t TEST_BUSY_PIECES = 3;
    constexpr uint32_t OVERFLOW_POKES = 300;  // 刻みの一時置き場(PROBE_TICK_EVENT_CAPACITY)を溢れさせる数
    constexpr uint64_t OVERFLOW_TICK = 3;

    // 刻み・場所。同じ刻みの同じセル(順番に依存しないか)と、格子の端・角、ブロックの境目(3 と 4)、
    // 場所の大きい順に足す刻み(21)も入れる。木箱の壁(x = 28)をつついて燃やす(反応と、反応が隣を起こす場面)
    struct PokeSpec {
        uint64_t tick;
        uint32_t x;
        uint32_t y;
        uint32_t z;
    };

    constexpr uint32_t LAST = PROBE_GRID_SIZE - 1;
    constexpr std::array<PokeSpec, 9> POKES = {{
        {.tick = 0, .x = 28, .y = 32, .z = 32},
        {.tick = 0, .x = 10, .y = 10, .z = 10},
        {.tick = 0, .x = 10, .y = 10, .z = 10},
        {.tick = 5, .x = 0, .y = 0, .z = 0},
        {.tick = 5, .x = LAST, .y = 32, .z = LAST},
        {.tick = 13, .x = 32, .y = 32, .z = PROBE_VIEW_Z},
        {.tick = 21, .x = 33, .y = 32, .z = PROBE_VIEW_Z},
        {.tick = 21, .x = 3, .y = 4, .z = 3},
        {.tick = 39, .x = 50, .y = 3, .z = 60},
    }};

    // 記録の試験: 窓のクリックのように、フレーム frame に届いて「その時の次の適用の刻み」が付くコマンド(z = PROBE_VIEW_Z の面)
    struct ClickSpec {
        size_t frame;
        uint32_t x;
        uint32_t y;
    };

    constexpr std::array<ClickSpec, 8> CLICKS = {{
        {.frame = 0, .x = 10, .y = 10},
        {.frame = 0, .x = 10, .y = 10},
        {.frame = 3, .x = 0, .y = 0},
        {.frame = 3, .x = LAST, .y = 32},
        {.frame = 9, .x = 32, .y = 32},
        {.frame = 15, .x = 33, .y = 32},
        {.frame = 15, .x = 3, .y = 4},
        {.frame = 22, .x = 50, .y = 3},
    }};

    struct Failures {
        int count = 0;

        void Check(bool condition, std::string_view what) {
            if (condition)
                return;

            Log(Channel::Sim, Level::Error, "失敗: {}", what);
            ++count;
        }
    };

    std::vector<ProbeCommand> MakeCommands() {
        std::vector<ProbeCommand> commands;
        commands.reserve(POKES.size());
        uint32_t sequence = 0;
        for (const PokeSpec& poke : POKES)
            commands.push_back(MakePokeCommand(poke.tick, sequence++, poke.x, poke.y, poke.z));

        return commands;
    }

    // 一時置き場を溢れさせる: 同じ刻みに違うセルを OVERFLOW_POKES 個
    std::vector<ProbeCommand> MakeOverflowCommands() {
        std::vector<ProbeCommand> commands;
        commands.reserve(OVERFLOW_POKES);
        for (uint32_t index = 0; index < OVERFLOW_POKES; ++index) {
            commands.push_back(
                MakePokeCommand(OVERFLOW_TICK, index, index % PROBE_GRID_SIZE, 20 + index / PROBE_GRID_SIZE, 5));
        }

        return commands;
    }

    // CPU リファレンスの S(0)〜S(TOTAL_TICKS) の要約([t] が S(t))
    struct Reference {
        std::vector<ProbeTickHash> ticks;
        uint64_t extractionHash = 0;    // S(TOTAL_TICKS) の抽出のセルの部分(ProbeExtractionHash)
        bool energyConserved = true;    // エネルギーの合計が、つつきで足した分だけ変わった(伝導と反応では変わらない)
        bool elementsConserved = true;  // 元素ごとの数が S(0) と同じ
        bool reacted = false;           // 反応が起きた(炭ができた)
        uint64_t wokenBlocks = 0;       // 待ちが来て起きたブロックの合計(GPU の WakeDueBlocks。待ちの丸め。T-0122)
    };

    // 全部のセルの元素ごとの数
    std::vector<uint64_t> CountAllElements(const BakedReactionTable& table, std::span<const reaction::RxCell> cells) {
        std::vector<uint64_t> total(table.elementNames.size(), 0);
        for (const reaction::RxCell& cell : cells) {
            const std::vector<uint64_t> counts = CountElements(table, cell);
            for (size_t element = 0; element < total.size(); ++element)
                total[element] += counts[element];
        }

        return total;
    }

    // 反応表の差し替え(T-0139): 刻み tick の始めに table へ
    struct TableSwapPlan {
        uint64_t tick = 0;
        const BakedReactionTable* table = nullptr;
    };

    Reference RunReference(const BakedReactionTable& table, std::span<const ProbeCommand> commands,
                           std::span<const reaction::RxCell> world = {}, TableSwapPlan swap = {}) {
        ProbeReference reference(table, world);
        Reference result;
        result.ticks.push_back(
            {.tick = 0, .hash = ProbeStateHash(reference.State(0)), .energy = ProbeEnergySum(reference.State(0))});

        const std::vector<uint64_t> initialElements = CountAllElements(table, reference.State(0));
        // 保存: セルのエネルギー × 2^16 + 熱の放射の段がセルの外に持つ分(持ち越し・外へ・丸め。2^−16 mJ。T-1113)
        const auto units = [&reference](std::span<const reaction::RxCell> cells) {
            return (ProbeEnergySum(cells) << reaction::RC_ENERGY_SHIFT) + reference.CascadeRadiationUnits();
        };
        uint64_t previousUnits = units(reference.State(0));
        for (uint64_t tick = 0; tick < TOTAL_TICKS; ++tick) {
            reference.Advance(tick, commands, tick == swap.tick ? swap.table : nullptr);
            const std::span<const reaction::RxCell> state = reference.State(tick + 1);
            result.ticks.push_back({.tick = tick + 1,
                                    .hash = reference.StateHash(tick + 1),
                                    .energy = ProbeEnergySum(state),
                                    .sourceEnergy = reference.SourceEnergy(),
                                    .scheduledBlocks = reference.ScheduledBlocks(),
                                    .limits = reference.Limits()});

            result.wokenBlocks += reference.WokenBlocks();
            const uint64_t nowUnits = units(state);
            result.energyConserved = result.energyConserved &&
                                     nowUnits ==
                                         previousUnits + (reference.SourceEnergy() << reaction::RC_ENERGY_SHIFT);
            previousUnits = nowUnits;
        }

        // 差し替えた後のセルは新しい表の ID(物質の一覧が変わる差し替え。T-0223)
        const BakedReactionTable& lastTable = swap.table != nullptr && swap.tick < TOTAL_TICKS ? *swap.table : table;
        const std::span<const reaction::RxCell> last = reference.State(TOTAL_TICKS);
        result.elementsConserved = CountAllElements(lastTable, last) == initialElements;
        result.reacted = rng::any_of(last, [&](const reaction::RxCell& cell) {
            return ProbeViewAmount(cell, lastTable.SpeciesId("carbon")) > 0;
        });
        result.extractionHash = ProbeExtractionHash(
            MakeProbeExtractionCells(last, reference.Caches(TOTAL_TICKS), ProbeViewSpecies(lastTable)));

        return result;
    }

    // GPU が返すはずのイベント: つつきごとに 1 つを (刻み, 種類, 場所) の順に
    std::vector<ProbeEvent> ExpectedEvents(std::span<const ProbeCommand> commands) {
        std::vector<ProbeEvent> events;
        for (const ProbeCommand& command : commands) {
            if (command.type != WORLD_COMMAND_TYPE_CELL_POKE)
                continue;  // 表の差し替えの印はイベントを出さない(T-0139)

            events.push_back({.tick = command.targetTick,
                              .type = PROBE_EVENT_POKE_APPLIED,
                              .place = ProbePokePlace(command.payload[0], command.payload[1], command.payload[2])});
        }

        rng::sort(events, [](const ProbeEvent& a, const ProbeEvent& b) {
            if (a.tick != b.tick)
                return a.tick < b.tick;
            return ProbeEventKey(a.type, a.place) < ProbeEventKey(b.type, b.place);
        });

        return events;
    }

    // 分け方: 1 フレームに投げる単位の数の列。pattern を繰り返して合計 total にする(最後は切る)
    std::vector<uint32_t> RepeatPattern(std::span<const uint32_t> pattern, uint32_t total) {
        std::vector<uint32_t> sizes;
        uint32_t sum = 0;
        for (size_t index = 0; sum < total; ++index) {
            const uint32_t size = std::min(pattern[index % pattern.size()], total - sum);
            sizes.push_back(size);
            sum += size;
        }

        return sizes;
    }

    struct Plan {
        const char* name;
        ProbeSimOptions options;
        std::vector<uint32_t> unitsPerFrame;
    };

    // フレーム frame(まだ記録していない最初の適用の刻み applyTick、足せる数 limit)に GPU のキューへ足すコマンド
    using CommandSource = std::function<std::vector<ProbeCommand>(size_t frame, uint64_t applyTick, uint32_t limit)>;

    struct RunResult {
        bool ok = false;

        // --- 世界の結果 ---
        std::vector<ProbeTickHash> hashes;
        uint64_t extractionHash = 0;          // 抽出のセルの部分のハッシュ
        uint32_t extractionActiveBlocks = 0;  // 抽出の活性の印の数

        // --- イベントとコマンド ---
        std::vector<ProbeEvent> events;
        uint32_t droppedEventCount = 0;
        std::vector<ProbeCommand> enqueued;  // 足したコマンド(足した順)

        // --- 伝導のグラフのカウンタ ---
        gpu::GraphStatsSnapshot graphStats;  // ノードのカウンタ(全部のフレームの合計)
        uint32_t graphFindingCount = 0;
        std::string graphSummary;  // その 1 行の要約
    };

    // 抽出(COMMON。全部のセル + ブロックの活性の印)を読み戻す
    std::vector<uint32_t> ReadExtraction(ID3D12Device5* device, ID3D12Resource* extraction) {
        std::vector<uint32_t> cells(PROBE_EXTRACTION_WORDS);
        auto queue = gpu::ImmediateQueue::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        const ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(device, uint64_t{PROBE_EXTRACTION_WORDS} * 4,
                                                                  gpu::BufferKind::Readback);
        if (!queue || !readback)
            return {};

        ID3D12GraphicsCommandList10* list = queue->Begin();
        if (list == nullptr)
            return {};

        list->CopyBufferRegion(readback.Get(), 0, extraction, 0, uint64_t{PROBE_EXTRACTION_WORDS} * 4);
        if (!queue->ExecuteAndWait() || !gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(cells))))
            return {};

        return cells;
    }

    // 単位を plan の分け方でフレームにして走らせる(フレームの枠を順に使い回す。毎フレーム抽出する)。
    // コマンドは source がフレームごとに渡す
    RunResult RunPlan(ID3D12Device5* device, const BakedReactionTable& table, const Plan& plan,
                      const CommandSource& source, TableSwapPlan swap = {}) {
        RunResult result;
        auto queue = gpu::Queue::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, L"TestSim");
        auto simulation = ProbeSim::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, table, plan.options);

        if (!queue || !simulation) {
            Log(Channel::Sim, Level::Error, "作れない: {}{}", queue ? "" : queue.error(),
                simulation ? "" : simulation.error());
            return result;
        }

        const uint32_t unitsPerTick = simulation->UnitsPerTick();
        uint64_t unitPosition = 0;  // 通しの単位の番号(刻み × 1 刻みの単位の数 + 刻みの中の番号)
        uint32_t extractionTarget = 0;

        for (size_t frame = 0; frame < plan.unitsPerFrame.size(); ++frame) {
            const uint64_t firstTick = unitPosition / unitsPerTick;
            const auto firstUnit = static_cast<uint32_t>(unitPosition % unitsPerTick);
            const auto slot = static_cast<uint32_t>(frame % ProbeSim::FRAME_SLOT_COUNT);
            extractionTarget = static_cast<uint32_t>(frame % PROBE_EXTRACTION_COUNT);

            const std::vector<ProbeCommand> commands = source(
                frame, ProbeSim::NextApplyTick(firstTick, firstUnit),
                std::min(simulation->FreeCommandSlots(), PROBE_MAX_COMMANDS));

            // 差し替える刻みの適用の単位がこのフレームにあれば、表を渡す(T-0139)
            const uint64_t swapUnit = swap.tick * unitsPerTick;
            const bool swapHere = swap.table != nullptr && swapUnit >= unitPosition &&
                                  swapUnit < unitPosition + plan.unitsPerFrame[frame];
            const ProbeTableSwap swapInput{.tick = swap.tick, .table = swap.table};

            ID3D12CommandList* list = simulation->RecordFrame(
                slot, {.firstTick = firstTick,
                       .firstUnit = firstUnit,
                       .unitCount = plan.unitsPerFrame[frame],
                       .extract = true,
                       .extractionTarget = extractionTarget,
                       .commands = commands,
                       .tableSwaps = swapHere ? std::span(&swapInput, 1) : std::span<const ProbeTableSwap>()});

            if (list == nullptr)
                return result;

            // テストは 1 つずつ終わりを待つ(フレームのループは待たない。frame/frame_loop.cpp)
            if (!queue->WaitCpu(queue->Submit(list)))
                return result;
            const ProbeFrameReadback readback = simulation->ReadFrame(slot);
            result.hashes.insert(result.hashes.end(), readback.hashes.begin(), readback.hashes.end());
            result.events.insert(result.events.end(), readback.events.begin(), readback.events.end());
            result.droppedEventCount += readback.droppedEventCount;
            gpu::AccumulateGraphStats(result.graphStats, readback.graphStats);
            result.graphFindingCount += readback.graphFindingCount;
            result.enqueued.insert(result.enqueued.end(), commands.begin(), commands.end());
            unitPosition += plan.unitsPerFrame[frame];
        }

        const std::vector<uint32_t> cells = ReadExtraction(device, simulation->Extraction(extractionTarget));
        if (cells.size() != PROBE_EXTRACTION_WORDS)
            return result;

        const std::span<const uint32_t> extracted(cells);
        result.extractionHash = ProbeExtractionHash(extracted.first(PROBE_EXTRACTION_BLOCK_OFFSET));
        result.extractionActiveBlocks = static_cast<uint32_t>(
            rng::count(extracted.subspan(PROBE_EXTRACTION_BLOCK_OFFSET, PROBE_BLOCK_COUNT), 1u));
        result.graphSummary = gpu::FormatGraphStats(simulation->ConductStatsLayout(), result.graphStats);
        result.ok = unitPosition == TOTAL_TICKS * unitsPerTick;

        return result;
    }

    // 決まったコマンドの列を、数刻み先まで先に足す(再生と同じ。save::ReplayPlayer::TakeCommands)
    CommandSource ScheduledSource(save::ReplayPlayer& player) {
        return [&player](size_t, uint64_t applyTick, uint32_t limit) {
            return player.TakeCommands(applyTick, limit);
        };
    }

    save::ReplayPlayer MakePlayer(std::span<const ProbeCommand> commands) {
        save::ReplayFile replay;
        replay.commands.assign(commands.begin(), commands.end());

        return save::ReplayPlayer(std::move(replay));
    }

    // GPU の要約の列が S(1)〜S(TOTAL_TICKS) の順に並び、CPU と一致するか(ハッシュ・エネルギーの合計・つつきの分・計算したブロックの数・
    // 上限に当たったセルの数)
    bool HashesMatch(std::span<const ProbeTickHash> hashes, const Reference& expected) {
        if (hashes.size() != TOTAL_TICKS)
            return false;

        for (size_t index = 0; index < hashes.size(); ++index) {
            const ProbeTickHash& gpu = hashes[index];
            const ProbeTickHash& cpu = expected.ticks[index + 1];
            if (gpu.tick != cpu.tick || gpu.hash != cpu.hash || gpu.energy != cpu.energy ||
                gpu.sourceEnergy != cpu.sourceEnergy || gpu.scheduledBlocks != cpu.scheduledBlocks ||
                gpu.limits != cpu.limits) {
                Log(Channel::Sim, Level::Error,
                    "  S({}) = {:016x} エネルギー {} つつき {} ブロック {} 上限 {}/{}(CPU S({}) = {:016x} エネルギー "
                    "{} "
                    "つつき {} ブロック {} 上限 {}/{})",
                    gpu.tick, gpu.hash, gpu.energy, gpu.sourceEnergy, gpu.scheduledBlocks, gpu.limits.productsHeld,
                    gpu.limits.candidatesLimited, cpu.tick, cpu.hash, cpu.energy, cpu.sourceEnergy, cpu.scheduledBlocks,
                    cpu.limits.productsHeld, cpu.limits.candidatesLimited);

                return false;
            }
        }

        return true;
    }

    // 伝導のグラフのカウンタが CPU の予想と合うか(T-0008)。ConductBlock は 1 レコード = 1 グループ = 計算した 1 ブロック
    bool GraphStatsMatch(const RunResult& result, const Reference& expected) {
        if (result.graphStats.nodes.size() != 2 || result.graphStats.gaugePeaks.size() != 2)
            return false;

        const gpu::GraphNodeCounters& wake = result.graphStats.nodes[PROBE_STATS_NODE_WAKE];
        const gpu::GraphNodeCounters& conduct = result.graphStats.nodes[PROBE_STATS_NODE_CONDUCT];
        uint64_t scheduled = 0;
        for (size_t index = 1; index < expected.ticks.size(); ++index)
            scheduled += expected.ticks[index].scheduledBlocks;

        const uint32_t activeListPeak = result.graphStats.gaugePeaks[PROBE_STATS_GAUGE_ACTIVE_LIST];

        const bool match = conduct.launches == scheduled && conduct.inputRecords == scheduled &&
                           wake.outputRecords == scheduled && wake.launches == wake.inputRecords &&
                           wake.launches >= TOTAL_TICKS && wake.refusedOutputs == 0 &&
                           wake.peakRequestedOutputs <= PROBE_WAKE_MAX_RECORDS && conduct.outputRecords == 0 &&
                           activeListPeak > 1 && activeListPeak <= PROBE_ACTIVE_LIST_CAPACITY &&
                           result.graphFindingCount == 0;

        if (!match) {
            Log(Channel::Sim, Level::Error,
                "  WakeBlocks 起動 {} 入力 {} 出力 {} 止めた {} 最大 {} / ConductBlock 起動 {} 入力 {} 出力 {}"
                "(CPU の予想 {})/ 一覧 最大 {} / 見つかった上限 {}",
                wake.launches, wake.inputRecords, wake.outputRecords, wake.refusedOutputs, wake.peakRequestedOutputs,
                conduct.launches, conduct.inputRecords, conduct.outputRecords, scheduled, activeListPeak,
                result.graphFindingCount);
        }

        return match;
    }

    // --- 分け方 ---

    const std::array<uint32_t, 7> MIXED_PATTERN = {1, 2, 5, 4, 7, 11, 3};  // 刻みの途中で切れる
    const std::array<uint32_t, 4> MIXED_BUSY_PATTERN = {5, 7, 2, 13};
    ProbeSimOptions BusyOptions() {
        return {.busyIterations = TEST_BUSY_ITERATIONS, .busyPieces = TEST_BUSY_PIECES};
    }

    Plan MixedPlan() {
        return {.name = "ばらばら",
                .options = {},
                .unitsPerFrame = RepeatPattern(MIXED_PATTERN,
                                               static_cast<uint32_t>(TOTAL_TICKS * PROBE_FIXED_UNITS_PER_TICK))};
    }

    Plan MixedBusyPlan() {
        return {.name = "重さを分けてばらばら",
                .options = BusyOptions(),
                .unitsPerFrame = RepeatPattern(
                    MIXED_BUSY_PATTERN,
                    static_cast<uint32_t>(TOTAL_TICKS * (PROBE_FIXED_UNITS_PER_TICK + TEST_BUSY_PIECES)))};
    }

    std::vector<Plan> MakePlans() {
        const uint32_t plainUnits = PROBE_FIXED_UNITS_PER_TICK;
        const auto plainTotal = static_cast<uint32_t>(TOTAL_TICKS * plainUnits);

        return {
            {.name = "1 刻みずつ", .options = {}, .unitsPerFrame = std::vector<uint32_t>(TOTAL_TICKS, plainUnits)},
            {.name = "8 刻みずつ",
             .options = {},
             .unitsPerFrame = std::vector<uint32_t>(TOTAL_TICKS / 8, plainUnits * 8)},
            {.name = "1 単位ずつ", .options = {}, .unitsPerFrame = std::vector<uint32_t>(plainTotal, 1)},
            MixedPlan(),
            MixedBusyPlan(),
        };
    }

    // --- 試験 ---

    // 分け方を変えても、ハッシュ列・抽出・イベントの並びが同じ(CPU リファレンスと一致)
    void TestFramings(ID3D12Device5* device, const BakedReactionTable& table, Failures& failures) {
        const std::vector<ProbeCommand> commands = MakeCommands();
        const Reference expected = RunReference(table, commands);
        const std::vector<ProbeEvent> expectedEvents = ExpectedEvents(commands);
        const auto scheduled = expected.ticks | views::drop(1) |
                               views::transform([](const ProbeTickHash& tick) { return tick.scheduledBlocks; });

        Log(Channel::Sim, Level::Info,
            "CPU リファレンス: S({}) = {:016x}  エネルギー {} mJ  計算したブロック 最大 {} / {}  待ちが来て起きた {}",
            TOTAL_TICKS, expected.ticks.back().hash, static_cast<int64_t>(expected.ticks.back().energy),
            rng::max(scheduled), PROBE_BLOCK_COUNT, expected.wokenBlocks);

        failures.Check(expected.energyConserved,
                       "CPU リファレンス: エネルギーの合計はつつきの分だけ変わる(伝導と反応で保存)");
        failures.Check(expected.elementsConserved, "CPU リファレンス: 元素ごとの数が変わらない");
        failures.Check(expected.reacted, "CPU リファレンス: 木箱の壁が反応した(炭ができた)");
        failures.Check(rng::max(scheduled) < PROBE_BLOCK_COUNT / 2 && rng::min(scheduled) > 0,
                       "CPU リファレンス: 伝導するのは一部のブロックだけ(活性が効く試験になっている)");

        std::optional<gpu::GraphStatsSnapshot> firstGraphStats;
        for (const Plan& plan : MakePlans()) {
            save::ReplayPlayer player = MakePlayer(commands);
            const RunResult result = RunPlan(device, table, plan, ScheduledSource(player));

            Log(Channel::Sim, Level::Info, "GPU({}、{} フレーム): S({}) = {:016x}  抽出 {:016x}  イベント {}",
                plan.name, plan.unitsPerFrame.size(), result.hashes.empty() ? 0 : result.hashes.back().tick,
                result.hashes.empty() ? 0 : result.hashes.back().hash, result.extractionHash, result.events.size());

            failures.Check(result.ok, std::format("{}: 走らせられた", plan.name));
            failures.Check(player.LateCommands() == 0 && result.enqueued.size() == commands.size(),
                           std::format("{}: コマンドを全部、刻みに間に合うように足した", plan.name));
            failures.Check(HashesMatch(result.hashes, expected),
                           std::format("{}: 刻みごとのハッシュが CPU と一致", plan.name));
            failures.Check(result.extractionHash == expected.extractionHash,
                           std::format("{}: 最後の抽出(全部のセル)が CPU と一致", plan.name));
            failures.Check(result.extractionActiveBlocks == expected.ticks.back().scheduledBlocks,
                           std::format("{}: 抽出の活性の印の数が、最後の刻みで計算したブロックの数と一致", plan.name));
            failures.Check(result.events == expectedEvents && result.droppedEventCount == 0,
                           std::format("{}: イベントが (刻み, 種類, 場所) の順に全部戻る", plan.name));
            failures.Check(GraphStatsMatch(result, expected),
                           std::format("{}: 伝導のグラフのカウンタが CPU の予想と合う", plan.name));

            if (!firstGraphStats) {
                firstGraphStats = result.graphStats;
                Log(Channel::Sim, Level::Info, "  {}", result.graphSummary);
            }

            // ノードのカウンタは分け方によらない(計器のコマンドキューは、先に足す数が分け方で変わるので比べない)
            failures.Check(result.graphStats.nodes == firstGraphStats->nodes,
                           std::format("{}: 伝導のノードのカウンタが分け方によらず同じ", plan.name));
        }
    }

    // 刻みの一時置き場が溢れたら、容量ぶんを並べて返し、残りを落とした数に数える(世界の結果は変わらない)
    void TestEventOverflow(ID3D12Device5* device, const BakedReactionTable& table, Failures& failures) {
        const std::vector<ProbeCommand> commands = MakeOverflowCommands();
        const Reference expected = RunReference(table, commands);
        save::ReplayPlayer player = MakePlayer(commands);

        const Plan plan{.name = "溢れ",
                        .options = {},
                        .unitsPerFrame = std::vector<uint32_t>(TOTAL_TICKS, PROBE_FIXED_UNITS_PER_TICK)};

        const RunResult result = RunPlan(device, table, plan, ScheduledSource(player));
        const bool sorted = rng::is_sorted(
            result.events, {}, [](const ProbeEvent& event) { return ProbeEventKey(event.type, event.place); });
        const bool allInTick = rng::all_of(result.events, [](const ProbeEvent& event) {
            return event.tick == OVERFLOW_TICK && event.type == PROBE_EVENT_POKE_APPLIED;
        });

        Log(Channel::Sim, Level::Info, "GPU(溢れ): イベント {} 落とした {}", result.events.size(),
            result.droppedEventCount);
        failures.Check(result.ok && player.LateCommands() == 0, "溢れ: 走らせられた");
        failures.Check(HashesMatch(result.hashes, expected), "溢れ: 刻みごとのハッシュが CPU と一致");
        failures.Check(result.events.size() == PROBE_TICK_EVENT_CAPACITY && sorted && allInTick,
                       "溢れ: 一時置き場の容量ぶんが並んで戻る");
        failures.Check(result.droppedEventCount == OVERFLOW_POKES - PROBE_TICK_EVENT_CAPACITY, "溢れ: 落とした数");
    }

    // 窓のクリックのように途中で届くコマンドを記録 → 再生ファイルに書いて読む → 別の分け方で再生して同じハッシュ列になる
    CommandSource ClickSource(uint32_t& sequence) {
        return [&sequence](size_t frame, uint64_t applyTick, uint32_t) {
            std::vector<ProbeCommand> commands;
            for (const ClickSpec& click : CLICKS | views::filter([&](const ClickSpec& c) { return c.frame == frame; }))
                commands.push_back(MakePokeCommand(applyTick, sequence++, click.x, click.y, PROBE_VIEW_Z));

            return commands;
        };
    }

    void TestRecordAndReplay(ID3D12Device5* device, const BakedReactionTable& table, Failures& failures) {
        uint32_t sequence = 0;
        const RunResult recorded = RunPlan(device, table, MixedPlan(), ClickSource(sequence));
        save::ReplayRecorder recorder;
        recorder.AddCommands(recorded.enqueued);
        for (const ProbeTickHash& tickHash : recorded.hashes)
            recorder.AddHash(tickHash.tick, tickHash.hash);

        const fs::path path = fs::temp_directory_path() / "bicameral_gpu_probe_sim.bcreplay";
        const auto written = recorder.Write(path);
        auto player = save::ReplayPlayer::Load(path);
        std::error_code ignored;
        fs::remove(path, ignored);
        failures.Check(recorded.ok && written.has_value() && player.has_value(),
                       "記録: 走らせて再生ファイルに書いて読めた");
        if (!player)
            return;

        const RunResult replayed = RunPlan(device, table, MixedBusyPlan(), ScheduledSource(*player));
        for (const ProbeTickHash& tickHash : replayed.hashes)
            player->CheckHash(tickHash.tick, tickHash.hash);

        Log(Channel::Sim, Level::Info, "再生(重さを分けてばらばら): 一致 {} / 不一致 {} / 全部 {}  間に合わなかった {}",
            player->Matches(), player->Mismatches(), player->HashCount(), player->LateCommands());
        failures.Check(replayed.ok && player->Passed() && player->HashCount() == TOTAL_TICKS,
                       "再生: 別の分け方で刻みごとのハッシュが記録と全部一致");
        failures.Check(HashesMatch(replayed.hashes, RunReference(table, recorder.Build().commands)),
                       "再生: 記録したコマンドの CPU リファレンスとも一致");
        failures.Check(replayed.events == recorded.events, "再生: イベントの列も記録と同じ");
    }

    // --- 待ちの丸め(T-0122): 眠っているブロックが、遅い反応の待ちが来た刻みに起きる ---

    // 一様な木の壁のセル(木・O2・N2)の世界。全部同じセルなので熱は流れない
    std::vector<reaction::RxCell> MakeUniformWallWorld(const BakedReactionTable& table,
                                                       int32_t temperatureMillikelvin) {
        const std::array<SpeciesAmount, 3> wall = {
            SpeciesAmount{.species = table.SpeciesId("cellulose"), .amount = 38600000},
            SpeciesAmount{.species = table.SpeciesId("oxygen"), .amount = 983000},
            SpeciesAmount{.species = table.SpeciesId("nitrogen"), .amount = 3697000}};

        return std::vector<reaction::RxCell>(PROBE_CELL_COUNT, MakeReactionCell(table, wall, temperatureMillikelvin));
    }

    // 刻み 2〜TOTAL_TICKS − 1 に待ちが来て起きるブロックが SLOW_WAKE_MIN_BLOCKS 個以上ある、最も低い温度(300 K から 10 K ずつ)
    constexpr int64_t SLOW_WAKE_MIN_BLOCKS = 4;

    std::optional<int32_t> FindSlowWakeTemperature(const BakedReactionTable& table) {
        for (int32_t kelvin = 300; kelvin <= 1500; kelvin += 10) {
            const int32_t millikelvin = kelvin * 1000;
            const std::vector<uint64_t> wakes = ProbeInitialBlockWakes(table, MakeUniformWallWorld(table, millikelvin));
            const auto due = rng::count_if(wakes, [](uint64_t wake) {
                return wake >= ProbeChangeMark(2) && wake <= ProbeChangeMark(TOTAL_TICKS - 1);
            });
            if (due >= SLOW_WAKE_MIN_BLOCKS)
                return millikelvin;
        }

        return std::nullopt;
    }

    // 遅い反応だけが起きる世界を GPU で 1 刻みずつ走らせ、毎刻み CPU と一致する(待ちが来て起きたブロックが 1 つ以上ある)
    void TestSlowWake(ID3D12Device5* device, const BakedReactionTable& table, Failures& failures) {
        const std::optional<int32_t> temperature = FindSlowWakeTemperature(table);
        failures.Check(temperature.has_value(), "待ちの丸め: 遅い反応が数十刻みで起きる温度がある");
        if (!temperature)
            return;

        const std::vector<reaction::RxCell> world = MakeUniformWallWorld(table, *temperature);
        const Reference expected = RunReference(table, {}, world);
        const Plan plan{.name = "遅い反応",
                        .options = {.initialWorld = world},
                        .unitsPerFrame = std::vector<uint32_t>(TOTAL_TICKS, PROBE_FIXED_UNITS_PER_TICK)};
        const RunResult result = RunPlan(device, table, plan,
                                         [](size_t, uint64_t, uint32_t) { return std::vector<ProbeCommand>{}; });

        Log(Channel::Sim, Level::Info, "遅い反応({} K): S({}) = {:016x}  待ちが来て起きた {}  GPU S({}) = {:016x}",
            *temperature / 1000, TOTAL_TICKS, expected.ticks.back().hash, expected.wokenBlocks,
            result.hashes.empty() ? 0 : result.hashes.back().tick,
            result.hashes.empty() ? 0 : result.hashes.back().hash);

        failures.Check(expected.wokenBlocks > 0, "待ちの丸め: 眠っていたブロックが待ちの来た刻みに起きた(CPU)");
        failures.Check(expected.energyConserved && expected.elementsConserved,
                       "待ちの丸め: エネルギーと元素の数が保存される(CPU)");
        failures.Check(result.ok && HashesMatch(result.hashes, expected),
                       "待ちの丸め: 刻みごとのハッシュと計算したブロックの数が CPU と一致");
        failures.Check(result.extractionHash == expected.extractionHash, "待ちの丸め: 最後の抽出が CPU と一致");
    }

    // --- 反応の上限の印を数える(T-0177): 上限の試験の表のセルを中央の 8³ に置き、残りは規則の無い物質で埋める ---

    constexpr uint32_t LIMITS_REGION_BEGIN = 28;  // ブロックの境(4 の倍数)から 8 セル = 2³ ブロック
    constexpr uint32_t LIMITS_REGION_END = 36;

    std::vector<reaction::RxCell> MakeLimitsWorld(const BakedReactionTable& table) {
        // q09 は反応物に載らない(規則の無い)物質。上限の試験のセルと同じ 300 K なので、反応の熱が出るまで伝導も無い
        const std::array<SpeciesAmount, 1> filler = {SpeciesAmount{
            .species = table.SpeciesId(test::LimitsHeldName(test::LIMITS_HELD_SPECIES)), .amount = 1000000}};
        std::vector<reaction::RxCell> world(PROBE_CELL_COUNT,
                                            MakeReactionCell(table, filler, test::LIMITS_TEMPERATURE_MILLIKELVIN));
        const auto inside = [](uint32_t value) {
            return value >= LIMITS_REGION_BEGIN && value < LIMITS_REGION_END;
        };
        for (uint32_t z = 0; z < PROBE_GRID_SIZE; ++z) {
            for (uint32_t y = 0; y < PROBE_GRID_SIZE; ++y) {
                for (uint32_t x = 0; x < PROBE_GRID_SIZE; ++x) {
                    if (!inside(x) || !inside(y) || !inside(z))
                        continue;

                    const uint32_t index = ProbeCellIndex(x, y, z);
                    world[index] = test::MakeLimitsCell(table, index);
                }
            }
        }

        return world;
    }

    // 上限に当たる世界を GPU で 1 刻みずつ走らせ、上限に当たったセルの数が毎刻み CPU と同じ(両方の印が立つ)。
    // 燃える木箱の場面(TestFramings など)は同じ比べ方で 0 のまま
    void TestLimits(ID3D12Device5* device, Failures& failures) {
        const auto table = BakeReactionTable(test::MakeLimitsTestTable());
        failures.Check(table.has_value(), "上限の印: 試験の表をベイクできる");
        if (!table)
            return;

        const std::vector<reaction::RxCell> world = MakeLimitsWorld(*table);
        const Reference expected = RunReference(*table, {}, world);
        const Plan plan{.name = "上限の印",
                        .options = {.initialWorld = world},
                        .unitsPerFrame = std::vector<uint32_t>(TOTAL_TICKS, PROBE_FIXED_UNITS_PER_TICK)};
        const RunResult result = RunPlan(device, *table, plan,
                                         [](size_t, uint64_t, uint32_t) { return std::vector<ProbeCommand>{}; });

        ProbeLimitCounts total;
        for (const ProbeTickHash& tick : expected.ticks) {
            total.productsHeld += tick.limits.productsHeld;
            total.candidatesLimited += tick.limits.candidatesLimited;
        }

        Log(Channel::Sim, Level::Info, "上限の印: {} 刻みで待たせた {}・選んだ {} (セル, 刻み)(CPU)  S({}) = {:016x}",
            TOTAL_TICKS, total.productsHeld, total.candidatesLimited, TOTAL_TICKS, expected.ticks.back().hash);

        failures.Check(total.productsHeld > 0 && total.candidatesLimited > 0,
                       "上限の印: 9 種目を待たせた・規則を選んだ、の両方が立つ(CPU)");
        failures.Check(expected.energyConserved && expected.elementsConserved,
                       "上限の印: エネルギーと元素の数が保存される(CPU)");
        failures.Check(result.ok && HashesMatch(result.hashes, expected),
                       "上限の印: 刻みごとのハッシュと上限に当たったセルの数が CPU と一致");
    }

    // --- 反応表の差し替え(T-0139): 速度と熱容量を変えた表に、刻みの途中で替える ---

    constexpr uint64_t SWAP_TICK = 17;

    // 木の燃焼を 100 倍速く、窒素の熱容量を 1 割大きくした表(物質の一覧は同じ。熱容量が変わるので全部のセルの温度が変わる)
    std::optional<BakedReactionTable> MakeSwappedTable() {
        ReactionTableDefinition definition = MakeCombustionTestTable();
        for (RuleDefinition& rule : definition.rules) {
            if (rule.name == "cellulose_combustion")
                rule.rate.preExponentialMantissa *= 100;
        }

        for (SpeciesDefinition& species : definition.species) {
            if (species.name == "nitrogen")
                species.heatCapacity += species.heatCapacity / 10;
        }

        auto baked = BakeReactionTable(definition);
        if (!baked)
            return std::nullopt;

        return std::move(*baked);
    }

    void TestTableSwap(ID3D12Device5* device, const BakedReactionTable& table, Failures& failures) {
        const std::optional<BakedReactionTable> swapped = MakeSwappedTable();
        failures.Check(
            swapped.has_value() && swapped->speciesNames == table.speciesNames && swapped->rates != table.rates,
            "表の差し替え: 差し替える表をベイクできた(物質の一覧は同じ・速度が違う)");
        if (!swapped)
            return;

        std::vector<ProbeCommand> commands = MakeCommands();
        commands.push_back(MakeTableCommand(SWAP_TICK, static_cast<uint32_t>(commands.size()), 0x5157A9ULL));
        rng::sort(commands, CommandPrecedes);

        const TableSwapPlan swap{.tick = SWAP_TICK, .table = &*swapped};
        const Reference expected = RunReference(table, commands, {}, swap);
        const Reference unswapped = RunReference(table, commands);
        Log(Channel::Sim, Level::Info, "表の差し替え(刻み {}): CPU S({}) = {:016x}(差し替えなし {:016x})", SWAP_TICK,
            TOTAL_TICKS, expected.ticks.back().hash, unswapped.ticks.back().hash);

        failures.Check(expected.ticks[SWAP_TICK].hash == unswapped.ticks[SWAP_TICK].hash &&
                           expected.ticks.back().hash != unswapped.ticks.back().hash,
                       "表の差し替え: 差し替える前は同じ・後は違う世界になる(CPU)");
        failures.Check(expected.ticks[SWAP_TICK + 1].scheduledBlocks == PROBE_BLOCK_COUNT,
                       "表の差し替え: 差し替えた刻みに全部のブロックを計算する(CPU)");
        failures.Check(expected.energyConserved && expected.elementsConserved,
                       "表の差し替え: エネルギーと元素の数が保存される(CPU)");

        for (const Plan& plan : {MakePlans()[0], MixedPlan()}) {
            save::ReplayPlayer player = MakePlayer(commands);
            const RunResult result = RunPlan(device, table, plan, ScheduledSource(player), swap);

            Log(Channel::Sim, Level::Info, "表の差し替え GPU({}): S({}) = {:016x}", plan.name,
                result.hashes.empty() ? 0 : result.hashes.back().tick,
                result.hashes.empty() ? 0 : result.hashes.back().hash);

            failures.Check(
                result.ok && HashesMatch(result.hashes, expected),
                std::format("表の差し替え {}: 刻みごとのハッシュと計算したブロックの数が CPU と一致", plan.name));
            failures.Check(result.extractionHash == expected.extractionHash,
                           std::format("表の差し替え {}: 最後の抽出(温度は新しい表)が CPU と一致", plan.name));
            failures.Check(result.events == ExpectedEvents(commands) && result.droppedEventCount == 0,
                           std::format("表の差し替え {}: イベントはつつきの分だけ", plan.name));
            failures.Check(GraphStatsMatch(result, expected),
                           std::format("表の差し替え {}: 伝導のグラフのカウンタが CPU の予想と合う", plan.name));
        }
    }

    // --- 物質を足す・消す差し替え(T-0223・ADR-0065): 水素(H2)を足してセルロースと木の規則を消した表に、刻みの途中で替える ---
    // 水素の後ろの物質の ID がずれ、木の壁のセルロースは炭・水素・酸素の単体に分かれる。GPU の付け替えの段が CPU と毎刻みビット一致。
    // 水素を足さない版(D-484・T-0436)は、単体の無い H の原子を捨てて当てる

    std::optional<BakedReactionTable> MakeSpeciesChangedTable(bool withHydrogen) {
        ReactionTableDefinition definition = MakeCombustionTestTable();
        if (withHydrogen) {
            definition.species.push_back({.name = "hydrogen",
                                          .composition = {{.element = "H", .count = 2}},
                                          .formationEnthalpy = 0,
                                          .heatCapacity = 28836,
                                          .thermalConductivity = 18 * 5000});
        }
        std::erase_if(definition.species, [](const SpeciesDefinition& species) { return species.name == "cellulose"; });
        std::erase_if(definition.rules, [](const RuleDefinition& rule) {
            return rng::any_of(rule.reactants, [](const RuleTerm& term) { return term.species == "cellulose"; });
        });
        definition.worldLayout =
            {};  // 世界の組み立て(T-0398)は木箱のセルロースを指すので空にする(この表で初めの世界は作らない)
        PruneMaterialTemplates(definition);

        auto baked = BakeReactionTable(definition);
        if (!baked)
            return std::nullopt;

        return std::move(*baked);
    }

    void TestSpeciesSwap(ID3D12Device5* device, const BakedReactionTable& table, bool withHydrogen,
                         Failures& failures) {
        const std::string_view variant = withHydrogen ? "水素あり" : "水素なし(H を捨てる)";
        const std::optional<BakedReactionTable> swapped = MakeSpeciesChangedTable(withHydrogen);
        failures.Check(swapped.has_value(), std::format("物質の付け替え {}: 差し替える表をベイクできる", variant));
        if (!swapped)
            return;

        // 物質の一覧が違い、付け替えられる。水素なしの版だけ H を捨てる
        const auto remap = BuildSpeciesRemap(table, *swapped);
        failures.Check(
            swapped->speciesNames != table.speciesNames && remap.has_value() && remap->dropped.empty() == withHydrogen,
            std::format("物質の付け替え {}: 付け替えられる・捨てる元素の有無が合う", variant));

        std::vector<ProbeCommand> commands = MakeCommands();
        commands.push_back(MakeTableCommand(SWAP_TICK, static_cast<uint32_t>(commands.size()), 0x5BEC1E5ULL));
        rng::sort(commands, CommandPrecedes);

        const TableSwapPlan swap{.tick = SWAP_TICK, .table = &*swapped};
        const Reference expected = RunReference(table, commands, {}, swap);
        failures.Check(expected.ticks[SWAP_TICK + 1].scheduledBlocks == PROBE_BLOCK_COUNT,
                       std::format("物質の付け替え {}: 差し替えた刻みに全部のブロックを計算する(CPU)", variant));

        const std::vector<Plan> plans = withHydrogen ? std::vector<Plan>{MakePlans()[0], MixedPlan()}
                                                     : std::vector<Plan>{MakePlans()[0]};
        for (const Plan& plan : plans) {
            save::ReplayPlayer player = MakePlayer(commands);
            const RunResult result = RunPlan(device, table, plan, ScheduledSource(player), swap);

            Log(Channel::Sim, Level::Info, "物質の付け替え {} GPU({}): S({}) = {:016x}", variant, plan.name,
                result.hashes.empty() ? 0 : result.hashes.back().tick,
                result.hashes.empty() ? 0 : result.hashes.back().hash);

            failures.Check(result.ok && HashesMatch(result.hashes, expected),
                           std::format("物質の付け替え {} {}: 刻みごとのハッシュと計算したブロックの数が CPU と一致",
                                       variant, plan.name));
            failures.Check(
                result.extractionHash == expected.extractionHash,
                std::format("物質の付け替え {} {}: 最後の抽出(新しい表の ID の物質)が CPU と一致", variant, plan.name));
        }
    }

}  // namespace

namespace {

    // 1 つの確かめを流し、かかった秒をログに出す(組の分け方を決める目安。T-0426)
    void Timed(std::string_view name, const std::function<void()>& test) {
        const auto started = chr::steady_clock::now();
        test();
        Log(Channel::Sim, Level::Info, "gpu_probe_sim_test: {} {:.1f} s", name,
            chr::duration<double>(chr::steady_clock::now() - started).count());
    }

    // --part を取り除いて返す(残りは gpu_test_options.h へ)。知らない組なら std::nullopt
    std::optional<std::string> TakePart(std::vector<char*>& arguments) {
        std::string part = "all";
        std::vector<char*> rest;
        for (size_t index = 0; index < arguments.size(); ++index) {
            if (index > 0 && std::string_view(arguments[index]) == "--part" && index + 1 < arguments.size()) {
                part = arguments[++index];
                continue;
            }

            rest.push_back(arguments[index]);
        }

        arguments = rest;
        if (part != "all" && part != "framings" && part != "tables")
            return std::nullopt;

        return part;
    }

}  // namespace

int main(int argc, char** argv) {
    std::vector<char*> arguments(argv, argv + argc);
    const std::optional<std::string> part = TakePart(arguments);
    const auto options = test::ParseGpuTestOptions(std::span(arguments));
    if (!options || !part) {
        Log(Channel::Sim, Level::Error, "使い方: gpu_probe_sim_test [--warp] [--part all|framings|tables]");
        bicameral::SingletonFinalizer::Finalize();

        return 2;
    }

    auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
    if (!device) {
        Log(Channel::Gpu, Level::Error, "{}", device.error());
        bicameral::SingletonFinalizer::Finalize();

        return 1;
    }

    const auto table = BakeReactionTable(MakeCombustionTestTable());
    if (!table) {
        Log(Channel::Sim, Level::Error, "試験の反応の表をベイクできない: {}", table.error());
        bicameral::SingletonFinalizer::Finalize();

        return 1;
    }

    Failures failures;
    ID3D12Device5* const raw = device->Get();
    if (*part != "tables") {
        Timed("分け方", [&] { TestFramings(raw, *table, failures); });
        Timed("イベントの溢れ", [&] { TestEventOverflow(raw, *table, failures); });
        Timed("記録と再生", [&] { TestRecordAndReplay(raw, *table, failures); });
        Timed("遅い起こし", [&] { TestSlowWake(raw, *table, failures); });
    }

    if (*part != "framings") {
        Timed("表の差し替え", [&] { TestTableSwap(raw, *table, failures); });
        Timed("物質の付け替え", [&] { TestSpeciesSwap(raw, *table, true, failures); });
        Timed("物質の付け替え(H を捨てる)", [&] { TestSpeciesSwap(raw, *table, false, failures); });
        Timed("反応の上限", [&] { TestLimits(raw, failures); });
    }

    const bool passesValidation = test::PassesValidation(*device, "gpu_probe_sim_test");
    const bool passed = failures.count == 0 && passesValidation;
    Log(Channel::Sim, passed ? Level::Info : Level::Error, "gpu_probe_sim_test({}・{}): {}",
        gpu::AdapterKindName(options->adapter), *part, passed ? "OK" : "FAILED");
    bicameral::SingletonFinalizer::Finalize();

    return passed ? 0 : 1;
}
