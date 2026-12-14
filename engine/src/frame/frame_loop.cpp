// frame_loop.cpp — 窓・2 つのキュー・予算ぶんのシミュ・待たない読み戻しでフレームを回す(T-0004・T-0012)。考え方は frame_loop.h。
//
// 1 フレームの流れ(CPU):
//   窓のメッセージ → スワップチェインの待ち(歩調)→ 経過時間を SimScheduler へ
//   → 終わったシミュのリストの読み戻し(フェンスが進んだ分だけ。待たない。単位の GPU 時間・ハッシュ・イベント)
//   → 窓の入力をカメラ・表示とクリックに分け(render/debug_view_controller。--editor なら ImGui が使っている入力は渡さない)、クリック(再生なら再生ファイル)をコマンドに → 予算ぶんの単位と、GPU のキューへ足すコマンドを記録して compute キューへ(ADR-0011)
//     (T が押されていたら、そのフレームから連鎖のトレースの範囲を変える。frame/trace_capture.h。T-0088)
//   → 描画を direct キューへ(終わっている最新の抽出を見せる。シミュを待たない)
//   → --editor ならパネル(editor/editor_overlay)を作って重ね、押された時間の操作を TimeControl へ(次のフレームから効く)→ Present
// 時間の操作(止める・1 刻み・速さ。editor/time_control)は「現実の時間から始めてよい刻みの数」だけを変え、世界には入らない(ADR-0035)。
//
// 抽出の 7 組の約束(06 §4・T-1575・T-1593・ADR-0621・ADR-0623): 抽出は 1 フレームに 2 回まで = 投げた単位の後ろのカーソルの刻み E の
//   境界の状態と、1 フレームで 2 ティック以上進んだ時(追いつく・早送り・30 fps)はその前の境界 S(E − 1) も(作れる世界だけ。
//   World::ExtractsPreviousTick)。描画が補間する 2 組が隣り合うティックになるように。
//   抽出 n は組 n % 7 に書き、CPU から見て終わっていない抽出が n を足して 4 つ以下のときだけ投げる(でなければ前の境界を諦め、
//   それも入らなければそのフレームは写さない)= 書いている(GPU にある)組は 4 つまで(1 フレーム 2 組 × GPU にある 2 フレーム)。
//   描画は終わっている組(最新を含む残りの 3 組以上)から「表示する時刻」(現実の時間のティック − 1)を挟む 2 組を選んで補間する
//   (ChooseViewBlend)ので、書いている組と重ならない。時間が止まっている時は最新を見せる(今までどおり)。
//   さらに抽出 n の前に、組 n % 7 を最後に読んだ描画のフェンスを compute キューに GPU の上で待たせる(m_lastRenderReading)。
//   描画がシミュを待つことは無い(D-201)。シミュは静かなフレームに最大 2 ティック先まで進める(SimScheduler::SetLeadTicks・D-745)。
#include "frame/frame_loop.h"
#include "frame/auto_reload.h"

#include <chrono>
#include <cmath>
#include <deque>
#include <expected>
#include <set>
#include <thread>

#include "core/aliases.h"
#include "core/log.h"
#include "core/unicode.h"
#include "editor/brush_undo.h"
#include "editor/edit_table.h"
#include "editor/editor_overlay.h"
#include "editor/surface_pick.h"
#include "editor/time_control.h"
#include "frame/auto_play.h"
#include "frame/play_metric_runner.h"
#include "frame/queue_overlap.h"
#include "frame/render_quality.h"
#include "frame/replay_machine.h"
#include "frame/sim_scheduler.h"
#include "frame/table_hot_reload.h"
#include "frame/trace_capture.h"
#include "frame/weight_check.h"
#include "frame/world_copy_runner.h"
#include "frame/world_speed.h"
#include "gpu/com_ptr.h"
#include "gpu/queue.h"
#include "gpu/resources.h"
#include "gpu/swap_chain.h"
#include "gpu/video_memory.h"
#include "platform/window.h"
#include "render/debug_view.h"
#include "render/debug_view_controller.h"
#include "render/screenshot.h"
#include "save/replay_session.h"
#include "script/reaction_table_loader.h"
#include "script/standard_packages.h"
#include "sim/gpu_world.h"
#include "sim/physics_world.h"
#include "sim/probe_sim.h"
#include "sim/probe_trace.h"
#include "sim/probe_world.h"
#include "sim/reaction_table.h"
#include "sim/tick_cost.h"
#include "sim/view_solid_mark.h"
#include "sim/world.h"
#include "sim/world_command.h"
#include "sim/world_physics.h"

namespace bicameral::frame {
    namespace {

        using Clock = chr::steady_clock;

        constexpr uint32_t FRAME_SLOT_COUNT = gpu::SwapChain::BUFFER_COUNT;
        // 同時に GPU にあってよいシミュのリストの数の上限(世界の FrameSlotCount() はこれ以下。CreateWorldParts が確かめる)
        constexpr uint32_t MAX_SIM_SLOT_COUNT = 4;
        // 見る体積の書き先の数 = 抽出の 7 組の約束(ファイルの先頭。世界の ViewVolume().targetCount と同じ。CreateWorldParts が確かめる)
        constexpr uint32_t VIEW_TARGET_COUNT = render::DEBUG_VIEW_EXTRACTION_COUNT;
        // GPU にあってよい(CPU から見て終わっていない)抽出の数(ファイルの先頭。描画が読む組が 3 つ以上残るように。T-1593)
        constexpr uint64_t EXTRACTIONS_IN_FLIGHT = 4;
        static_assert(VIEW_TARGET_COUNT >= EXTRACTIONS_IN_FLIGHT + 3, "描画が補間に選べる組を 3 つ以上残す");
        // 表示する時刻 = 現実の時間のティック − これ(補間する 2 組が終わっているように、1 ティック遅らせて見せる。T-1575)
        constexpr double DISPLAY_DELAY_TICKS = 1.0;
        // 画質優先のモードの 1 フレーム(描画 30 fps。D-745・T-1576)
        constexpr auto QUALITY_MODE_FRAME = chr::duration_cast<Clock::duration>(chr::duration<double>(1.0 / 30.0));
        // 新しい世界(--new-world。T-1500): 箱 32³ セル(16 m 角。今の箱の上限 = 1 軸 4 根)を、世界のセル 16〜47(仮の世界の 64³ の
        // 真ん中と同じ世界の場所)に置く。見る体積は箱そのもの(N = 32・原点は箱の角。T-1501・ADR-0579。描画は N を定数から読む = T-1441)。
        // サンプルの世界の木箱(中央 8³)は箱に入る
        constexpr uint32_t NEW_WORLD_ROOTS_PER_AXIS = 4;
        constexpr uint32_t NEW_WORLD_VIEW_CELLS = 0;  // 0 = 箱と同じ
        constexpr uint32_t NEW_WORLD_BOX_ORIGIN_CELLS = 16;
        constexpr uint32_t INITIAL_CLIENT_WIDTH = 1280;
        constexpr uint32_t INITIAL_CLIENT_HEIGHT = 720;
        constexpr uint32_t FRAME_WAIT_TIMEOUT_MS = 100;
        constexpr uint32_t CONSTANTS_BYTES = 256;
        constexpr uint32_t TIMESTAMPS_PER_FRAME = 2;
        constexpr uint32_t AUTO_CLICK_INTERVAL_FRAMES = 20;
        constexpr auto STATS_INTERVAL = chr::seconds(1);
        constexpr auto MINIMIZED_SLEEP = chr::milliseconds(16);

        // 表の抽出の物質の枠(パッケージの view_quantities)→ 描画の名前と色の幅(T-0399。描画だけ浮動小数点)
        std::array<render::DebugViewSpeciesScale, 3> SpeciesScales(const sim::BakedReactionTable& table) {
            std::array<render::DebugViewSpeciesScale, 3> scales;
            for (size_t slot = 0; slot < scales.size(); ++slot) {
                const sim::ViewQuantityTemplate& quantity = table.templates.viewQuantities[slot];
                scales[slot] = {.label = quantity.label,
                                .spanMicromoles = static_cast<float>(quantity.spanMicromoles),
                                .depletion = quantity.depletion};
            }

            return scales;
        }

        // --- 窓の T で始める連鎖のトレース(T-0088)---
        constexpr uint64_t TRACE_KEY_TICKS = 60;        // 次の刻みから何刻み
        constexpr uint32_t TRACE_KEY_RADIUS_CELLS = 8;  // 最後につついたセルの周り ±何セル
        constexpr uint64_t AUTO_TRACE_FRAME = 30;       // --auto-trace が T を押すフレーム
        constexpr uint64_t AUTO_PUSH_FRAME = 60;        // --auto-push が押すフレーム(T-0098)
        // 自動の操作の場所は世界の mm(T-1501。見る体積が変わっても同じ場所に当たる。括弧は仮の世界 64³・セル 0.5 m・原点 0 のセル)
        // --auto-ignite・--auto-click の最初の 1 回: サンプルの世界の木箱の壁(セル (28, 32, 32)。初めの世界は world_cells.luau)
        constexpr sim::WorldPointMm AUTO_IGNITE_POINT = {.x = 14250, .y = 16250, .z = 16250};
        // --auto-push: 積み木の 5 段目(x = 10 m・y = 5.5 m・z = 16.25 m)を z = 0 から +z へ
        constexpr sim::WorldPointMm AUTO_PUSH_ORIGIN = {.x = 10000, .y = 5500, .z = 0};
        constexpr uint64_t
            AUTO_REBUILD_TICKS = 60;  // --auto-rebuild: 作り直した世界をこの刻みまで流してから確かめる(T-0453)

        // --auto-time(T-0023): 止める → 止まったかを確かめる → 1 刻みを 3 回 → 3 刻みだけ進んだかを確かめる → 速さを変えて動かす
        constexpr uint64_t AUTO_TIME_PAUSE_FRAME = 20;
        constexpr uint64_t AUTO_TIME_HOLD_FRAME = 36;  // 止まった刻みを控える(始めていた刻みが終わるのを待ってから)
        constexpr uint64_t AUTO_TIME_HOLD_CHECK_FRAME = 44;
        constexpr std::array<uint64_t, 3> AUTO_TIME_STEP_FRAMES = {45, 50, 55};
        constexpr uint64_t AUTO_TIME_STEP_CHECK_FRAME = 64;
        constexpr uint64_t AUTO_TIME_FASTER_FRAME = 65;
        constexpr uint64_t AUTO_TIME_RESUME_FRAME = 70;
        constexpr uint64_t AUTO_TIME_SLOWER_FRAME = 100;
        constexpr uint64_t AUTO_TIME_NORMAL_FRAME = 130;

        // --auto-world-speed(T-1578・D-754): 作り手の速さを 0(止める)→ 止まったかを確かめる → 0.25 → 2 → 1。
        // 止めた後、始めていた刻みが終わるのを待ってから(HOLD)止まった刻みを控え、CHECK まで動かないかを見る
        constexpr uint64_t AUTO_WORLD_SPEED_HOLD_FRAME = 36;
        constexpr uint64_t AUTO_WORLD_SPEED_HOLD_CHECK_FRAME = 80;

        struct AutoWorldSpeedStep {
            uint64_t frame = 0;
            double speed = 1.0;
        };

        constexpr std::array<AutoWorldSpeedStep, 4> AUTO_WORLD_SPEEDS = {{
            {.frame = 20, .speed = WORLD_SPEED_PAUSED},
            {.frame = AUTO_WORLD_SPEED_HOLD_CHECK_FRAME + 1, .speed = 0.25},
            {.frame = 140, .speed = 2.0},
            {.frame = 200, .speed = WORLD_SPEED_NORMAL},
        }};

        editor::TimeRequest AutoTimeRequest(uint64_t frame) {
            if (frame == AUTO_TIME_PAUSE_FRAME || frame == AUTO_TIME_RESUME_FRAME)
                return {.togglePause = true};

            if (rng::contains(AUTO_TIME_STEP_FRAMES, frame))
                return {.stepTicks = 1};

            if (frame == AUTO_TIME_FASTER_FRAME)
                return {.speedSteps = 1};

            if (frame == AUTO_TIME_SLOWER_FRAME)
                return {.speedSteps = -2};

            if (frame == AUTO_TIME_NORMAL_FRAME)
                return {.resetSpeed = true};

            return {};
        }

        // 押す力積(T-0098): 5000 N·s(積み木の 500 kg の箱に 10 m/s)。押された箱はその上の段の摩擦に抗って抜ける
        constexpr uint32_t PUSH_IMPULSE_MILLINEWTON_SECONDS = 5'000'000;

        // エディタのツールが別の世界(スナップショットの早送り・遊びの指標)を作る時に、VRAM の budget のこの割合を空けたままにする(T-1479)。
        // VRAM が足りなくなると本物の世界のティックが桁で遅くなる(D-468)。budget の手前でも起きる: RTX 3070 Ti(8 GB)で使用 5951 MiB /
        // budget 6745 MiB(88 %)でティックが 63 ms → 0.9 s になり、3950 MiB では起きなかった(2026-12-02)ので 20 % 空ける
        constexpr uint32_t VRAM_HEADROOM_PERCENT = 20;
        constexpr uint64_t MIB = 1024 * 1024;

        // 作った後の確かめ(T-1479): このプロセスの VRAM の使用量が budget の (100 − VRAM_HEADROOM_PERCENT)% を超えていたら理由。
        // 前もっての見積もり(FrameLoop::VramShortage)は本物の世界から測った量なので、作った物の実際の量はこちらでも見る
        std::optional<std::string> VramOverBudget(ID3D12Device* device, std::string_view what) {
            const std::optional<gpu::VideoMemoryInfo> memory = gpu::QueryLocalVideoMemory(device);
            if (!memory)
                return std::nullopt;

            Log(Channel::Gpu, Level::Info, "VRAM: 使用 {} MiB / budget {} MiB({}を作った後)", memory->usageBytes / MIB,
                memory->budgetBytes / MIB, what);
            if (memory->AvailableBytes(VRAM_HEADROOM_PERCENT) > 0)
                return std::nullopt;

            return std::format(
                "VRAM が budget を超えるので{}を捨てた(作った後の使用 {} MiB / budget {} MiB。"
                "セーブポイントを減らすか、ほかのアプリを閉じる)",
                what, memory->usageBytes / MIB, memory->budgetBytes / MIB);
        }

        // 見る体積のセルの座標 cells(1 軸)→ 物理の座標(2^-20 m)。世界の mm = 原点 + cells × セルの大きさ に 2^20 / 1000 を掛けて
        // 近い整数へ(セル 0.5 m・原点 0 なら cells × 2^19 で、前の固定の式〔PROBE_PHYSICS_CELL_SHIFT〕と同じ値)
        int64_t PhysicsUnitsOf(int64_t originMm, float cells, double cellMm) {
            constexpr auto PHYSICS_UNITS_PER_METER = static_cast<double>(1u << 20);
            const double mm = static_cast<double>(originMm) + (static_cast<double>(cells) * cellMm);
            return std::llround(mm * PHYSICS_UNITS_PER_METER / 1000.0);
        }

        // 見る体積の形と抽出の区画の先頭を描画の定数へ(T-1441。描画は格子の大きさを焼き込まない)。区画の並びは見る体積の並び
        // (common/view_volume.hlsli の ViewVolume*Offset)。物理の座標 → セル = (物理 × 1000 / 2^20 − 原点の mm)÷ セルの大きさ
        // (セル 0.5 m・原点 0 なら 2^-19 倍で、前の固定の式〔PROBE_PHYSICS_CELL_SHIFT〕と同じ値)
        void SetViewVolume(render::DebugViewConstants& constants, const sim::WorldViewVolume& volume) {
            constexpr double PHYSICS_UNITS_PER_METER = 1048576.0;
            const auto cellMm = static_cast<double>(volume.cellSizeMm);
            const uint32_t cellsPerSide = volume.cellsPerSide;

            constants.cellsPerSide = cellsPerSide;
            constants.blockFlagsOffset = sim::ViewVolumeBlockFlagsOffset(cellsPerSide);
            constants.bodyOffset = sim::ViewVolumeBodyOffset(cellsPerSide);
            constants.physicsOriginCells = {static_cast<float>(static_cast<double>(volume.originMm.x) / cellMm),
                                            static_cast<float>(static_cast<double>(volume.originMm.y) / cellMm),
                                            static_cast<float>(static_cast<double>(volume.originMm.z) / cellMm)};
            constants.cellsPerPhysicsUnit = static_cast<float>(1000.0 / PHYSICS_UNITS_PER_METER / cellMm);
        }

        double Milliseconds(Clock::duration duration) {
            return chr::duration<double, std::milli>(duration).count();
        }

        double TimestampMilliseconds(uint64_t ticks, uint64_t frequency) {
            if (frequency == 0)
                return 0.0;
            return static_cast<double>(ticks) * 1000.0 / static_cast<double>(frequency);
        }

        double TimestampMilliseconds(uint64_t begin, uint64_t end, uint64_t frequency) {
            return end < begin ? 0.0 : TimestampMilliseconds(end - begin, frequency);
        }

        // 描画のフレームごとに持つもの(バックバッファの番号 = スワップチェインの CurrentIndex)
        // 描画のリスト 1 本(描画の質の段の解像度ごと。T-1599)
        struct RenderList {
            uint32_t resolutionPercent = 100;
            ComPtr<ID3D12GraphicsCommandList10> list;  // 大きさが変わったときだけ記録し直す
        };

        struct FrameSlot {
            ComPtr<ID3D12CommandAllocator> allocator;
            std::vector<RenderList> lists;     // 段の一覧に出てくる解像度ごと(frame::ResolutionPercents の順)
            ComPtr<ID3D12Resource> constants;  // アップロード(render::DebugViewConstants)
            render::DebugViewConstants* mappedConstants = nullptr;
            uint64_t renderFence = 0;   // このリストを最後に投げた direct のフェンスの値(0 = まだ)
            uint32_t qualityLevel = 0;  // そのリストを描いた描画の質の段(届いた時間をその段の分として数える。T-1576)
        };

        // 投げたシミュのリスト(ProbeSim のフレームの枠ごと)。フェンスが fence に届いたら読む
        struct SimSubmission {
            uint64_t fence = 0;           // compute のフェンスの値
            uint64_t extraction = 0;      // このリストが書いた抽出の番号(0 = 写していない)
            uint64_t extractionTick = 0;  // その抽出が写した状態の刻み(S(この刻み))
            bool read = true;
            bool aloneProbe = false;  // 単位の単独の時間を測るため、このフレームの描画が終わってから走らせた(T-1644)
        };

        // 描画と重なったかが決まるのを待つシミュの投入(T-1644・ADR-0651)。QueueOverlapMeter が数え終えたら(SimVerdict)、
        // 重ならなかった投入だけ単位の時間を SimScheduler の見積もりと重さの見張りへ・重なった投入からは描画の陰で進んだ分を予算へ
        struct PendingSimCost {
            uint64_t id = 0;  // QueueOverlapMeter::AddSim の id
            bool aloneProbe = false;
            uint32_t firstUnit = 0;
            std::vector<uint64_t> unitGpuTicks;
            std::vector<sim::WorldTickSummary> summaries;  // 重さの見張り(TickCostAccumulator が単位の時間と組にする)
        };

        // 単独の時間を測り直す間隔(T-1644): 単位の単独の時間がこのフレーム数より古くなったら、重ねずに測る投入を混ぜる(1 秒に 1 回ほど)。
        // 測れなかった(次の描画と重なった)時はこの間隔で試し直す
        constexpr uint64_t ALONE_STALE_FRAMES = 60;
        constexpr uint64_t ALONE_PROBE_RETRY_FRAMES = 15;
        // 重なった投入で、描画と重ならずに走った長さが単独の見積もりの和をこれだけ超えたら、見積もりが軽すぎる(重くなった)と読んで測り直す
        constexpr double ALONE_ESTIMATE_LOW_RATIO = 1.25;
        constexpr double ALONE_ESTIMATE_LOW_MILLISECONDS = 0.05;
        constexpr double LIST_OVERHEAD_SMOOTHING = 0.1;  // リストの単位の外の仕事の長さの平均の重み

        // 描画が読む抽出の組と混ぜ方(SubmitRender。T-1575)
        struct ViewBlend {
            uint32_t current = 0;         // 新しい方の組
            uint32_t previous = 0;        // 古い方の組(混ぜない時は current と同じ)
            float previousWeight = 0.0f;  // 古い方の重み(0 = 新しい方だけ)
            double shownTick = 0.0;       // 見せている世界の時刻(ティック。端数つき。入力の遅れの計器)
            bool blended = false;         // ティックの間を混ぜた
            bool behind = false;  // 表示する時刻が最新の組を越えた(シミュが遅れて、世界の動きが止まって見える。T-1593)
        };

        // 描画が見せる抽出(CPU から見て終わっている最新)
        struct CompletedExtraction {
            uint64_t number = 0;  // 0 = まだ無い(組 0 は 0 のまま)
            uint64_t fence = 0;   // それを書いたシミュのリストの compute のフェンスの値
            uint64_t tick = 0;    // 写した状態の刻み(S(この刻み))
        };

        struct PendingClick {
            render::CellCoordinate cell;
            uint64_t tick = UINT64_MAX;  // 載せた刻み(まだなら UINT64_MAX)
            Clock::time_point time;
        };

        // 計測(1 秒ごとにログへ。最後に全体の要約)
        struct Stats {
            // --- CPU のフレーム ---
            uint64_t frames = 0;
            double cpuMilliseconds = 0.0;
            double cpuMaxMilliseconds = 0.0;
            double presentMilliseconds = 0.0;  // cpuMilliseconds のうち Present の中にいた時間
            uint64_t cpuWaits = 0;             // 描画の枠を使い回す前に CPU が GPU を待った回数(0 のはず)

            // --- シミュ ---
            uint64_t ticks = 0;  // 終わった刻み(読み戻したハッシュの数)
            uint64_t simSubmissions = 0;
            uint64_t units = 0;
            uint64_t events = 0;
            uint64_t skippedSubmissions = 0;  // シミュの枠が空いていないので投げなかったフレーム
            uint64_t skippedExtractions = 0;  // 抽出の 7 組の約束で写さなかったフレーム
            // 1 フレームで 2 ティック以上進んで、前のティックの境界も抽出した回数 / 抽出の約束で諦めた回数(T-1593)
            uint64_t previousExtractions = 0;
            uint64_t skippedPreviousExtractions = 0;
            uint64_t aloneProbes = 0;  // 単位の単独の時間を測るため描画と重ねなかった投入(T-1644)

            // --- 先に進める・補間(T-1575・D-745。時間が流れているフレームだけ数える)---
            uint64_t flowingFrames = 0;
            double aheadTicks = 0.0;  // シミュが現実の時間より先に始めていたティック(和・最大)
            double aheadMaxTicks = 0.0;
            // 入力の遅れ: 今投げたコマンドが当たるティック − 見せている時刻(和・最大)。先に進めた分と補間の遅れを含む
            double inputDelayTicks = 0.0;
            double inputDelayMaxTicks = 0.0;
            uint64_t blendedFrames = 0;  // ティックの間を混ぜて描いたフレーム
            uint64_t behindFrames = 0;   // 表示する時刻が最新の組を越えたフレーム(世界の動きが止まって見えた。T-1593)

            // --- フレームの間隔(Present から次の Present まで。T-1593 の山をならす測り)---
            uint64_t slowFrames = 0;  // 間隔が 1000 / 60 ms の 1.25 倍を超えたフレーム(60 fps を割った。D-745)
            double frameIntervalMaxMilliseconds = 0.0;

            // --- 描画の質(T-1576)---
            uint32_t qualityMaxLevel = 0;       // いちばん下げた段
            uint64_t qualityReducedFrames = 0;  // 段 0 より下げて描いたフレーム

            // --- GPU の時間 ---
            double simGpuMilliseconds = 0.0;  // シミュのリスト全体(抽出と読み戻しを含む)
            uint64_t simSubmissionsMeasured = 0;
            double renderGpuMilliseconds = 0.0;
            uint64_t renderFramesMeasured = 0;
            // 2 つのキュー(シミュの COMPUTE・描画の DIRECT)の重なり(CPU の時計に揃えた GPU の時間。T-1643・ADR-0645)
            QueueOverlapWindow queues;

            // 伝導のグラフのノードのカウンタ(足したもの・最大。T-0008)
            gpu::GraphStatsSnapshot conductGraph;

            // 刻みの中の単位ごとの GPU 時間の合計(番号 = 刻みの中の単位。エディタの性能のパネル。T-0143)
            std::vector<double> unitGpuMilliseconds;
        };

        // 画質優先のモードの歩調(T-1576): 高い分解能の待ち受けタイマーで待つ。std::this_thread::sleep_until は Windows の
        // 15.6 ms 刻みで、1/30 秒を待つと約 47 ms になり 21 fps に落ちた。タイマーが作れなければ sleep_until に戻る
        class FramePacer {
        public:
            FramePacer()
                : m_timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                 TIMER_ALL_ACCESS)) {}

            void WaitUntil(Clock::time_point target) const {
                const auto remaining = target - Clock::now();
                if (remaining <= Clock::duration::zero())
                    return;

                // 100 ns 単位・負 = 今からの相対
                using Ticks100ns = chr::duration<int64_t, std::ratio<1, 10'000'000>>;
                LARGE_INTEGER due{};
                due.QuadPart = -chr::duration_cast<Ticks100ns>(remaining).count();
                if (!m_timer || !SetWaitableTimer(m_timer.get(), &due, 0, nullptr, nullptr, FALSE)) {
                    std::this_thread::sleep_until(target);
                    return;
                }

                WaitForSingleObject(m_timer.get(), INFINITE);
            }

        private:
            struct HandleCloser {
                void operator()(HANDLE handle) const { CloseHandle(handle); }
            };

            std::unique_ptr<void, HandleCloser> m_timer;
        };

        // 見る体積の書き先の GPU のアドレス(描画のリストが組ごとに持つ。T-1575)
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, VIEW_TARGET_COUNT> ViewTargetAddresses(const sim::World& world) {
            std::array<D3D12_GPU_VIRTUAL_ADDRESS, VIEW_TARGET_COUNT> addresses{};
            for (uint32_t target = 0; target < VIEW_TARGET_COUNT; ++target)
                addresses[target] = world.ViewTarget(target)->GetGPUVirtualAddress();

            return addresses;
        }

        // --- 世界の選び方(T-0371・D-455・D-456)---

        // 物理の場面を入れるか(表の世界の組み立てに物がある時。T-0398。ブランクの世界は物も無い)
        bool HasStackScene(const FrameLoopOptions& options, const sim::BakedReactionTable& table) {
            return options.physics && !table.worldLayout.bodies.empty();
        }

        // 新しい世界に物を持たせる(--new-world-objects・仮。T-1685 = T-1641 段 a・ADR-0659): 仮の世界と同じ場面・同じ物理の値。
        // scene は GpuWorld::Create を呼ぶ間だけ生きていればよい
        void SetNewWorldObjects(sim::GpuWorldOptions& worldOptions, const sim::PhysicsScene& scene,
                                const sim::BakedReactionTable& table, bool broadphaseGraph) {
            worldOptions.physicsScene = &scene;
            worldOptions.physicsOptions = {.broadphaseGraph = broadphaseGraph};
            worldOptions.physicsParameters = sim::PhysicsParametersFor(table.environment);
        }

        // 足す標準パッケージ(--mix)のフォルダ。棚が読めない・棚に無い・依存が足りなければ誤り(T-0373)
        std::expected<std::vector<fs::path>, std::string> MixFolders(const FrameLoopOptions& options) {
            if (options.mix.empty())
                return std::vector<fs::path>{};

            const auto catalog = script::ReadStandardCatalog(script::DefaultStandardPackageRoot());
            if (!catalog)
                return std::unexpected(catalog.error());

            return script::MixFolders(*catalog, options.mix);
        }

        // 世界の表の読み方: ゲーム本体はマニフェストに game = true と書いたパッケージ(名前に依らない。T-0557・ADR-0250)。
        // サンプルの世界はゲーム本体が要る(無ければ起動しない)。ブランクの世界は --packages のフォルダを読み、game = true が
        // あればそれがゲーム本体、無ければ全部 Mod(渡さなければフォルダは読まない)。どちらも --mix の標準パッケージを足す。
        // 足すフォルダの誤りは起動時の LoadWorldReactionTable が先に止める(ここでは足さない)
        script::ReactionTableSource WorldTableSource(const FrameLoopOptions& options) {
            std::vector<fs::path> added = MixFolders(options).value_or(std::vector<fs::path>{});
            if (options.world == save::ReplayWorld::Sample)
                return {.packageRoot = options.packageRoot, .addedPackages = std::move(added)};

            return {.packageRoot = options.packageRoot,
                    .requireGame = false,
                    .readPackageRoot = !options.packageRoot.empty(),
                    .addedPackages = std::move(added)};
        }

        // パッケージのファイルを見るか(再生中は見ない。ブランクの世界は --packages か --mix を渡した時だけ。無ければ読むものが無い)
        bool WatchesPackages(const FrameLoopOptions& options) {
            if (!options.replayPath.empty())
                return false;

            return options.world == save::ReplayWorld::Sample || !options.packageRoot.empty() || !options.mix.empty();
        }

        // 窓と GPU(世界を作り直しても使い続ける。T-0453)
        struct LoopDevice {
            std::unique_ptr<Window> window;
            gpu::Device device;
            gpu::Queue direct;
            gpu::Queue compute;
            gpu::SwapChain swapChain;
        };

        // 作るもの一式(FrameLoop はこれを受け取ってから動く。作れなかったら FrameLoop を作らない)
        struct FrameLoopParts {
            LoopDevice loopDevice;
            uint32_t rebuilds = 0;  // この世界の前に作り直した回数(RunFrameLoop が数える。T-0453)

            // --- シミュと表示 ---
            // 世界(FrameLoop は口 sim::World で使う。T-1406)。仮の世界なら probe が同じもの(口に載らない道具だけ包みから)。
            // 新しい世界(--new-world。T-1500)なら probe は nullptr で、仮の世界だけの道具は止まる
            std::unique_ptr<sim::World> world;
            sim::ProbeWorld* probe = nullptr;
            sim::ViewSolidMarkReadback surface;  // 筆の面に沿って置く物の印(見る体積の区画の読み戻し。T-0332・T-1441)
            render::DebugView view;

            // --replay のときだけ 1 つ(std::optional は tidy の警告が多いので使わない)
            std::vector<save::ReplayPlayer> replay;

            // 起動時に読んだ反応表(ホットリロードの元。T-0139)と、再生ファイルに残っていた差し替えの表(T-0193)
            std::shared_ptr<const script::LoadedReactionTable> reactionTable;
            std::vector<std::shared_ptr<const script::LoadedReactionTable>> replayTables;
        };

        // 世界を作り直す依頼(T-0453・ADR-0192): 窓と GPU はそのまま、世界が使っていた表で刻み 0 から
        // (環境ミキサーで足した一覧を --mix で起動したのと同じ世界)。表示とカメラは続ける
        struct LoopRebuild {
            LoopDevice loopDevice;
            std::shared_ptr<const script::LoadedReactionTable> table;  // 作り直す世界の初めの表
            std::vector<std::string> mix;                              // 次の世界の --mix
            render::DebugViewSettings view;
            render::OrbitCameraState camera;
            uint64_t frames = 0;  // 作り直す前に描いたフレーム(--frames の残りを数える)
        };

        // --record・--replay: 世界の作りと、今の機械の指紋を記録と再生に渡す(R-10・T-1516・D-709)。指紋は起動の時に 1 回取る
        void AttachReplayMachine(const FrameLoopOptions& options, ID3D12Device* device, save::ReplayRecorder& recorder,
                                 std::vector<save::ReplayPlayer>& replay) {
            const save::ReplaySimulation simulation = !options.newWorld ? save::ReplaySimulation::Probe
                                                      : options.newWorldObjects
                                                          ? save::ReplaySimulation::GpuWorldObjects
                                                          : save::ReplaySimulation::GpuWorld;
            recorder.SetSimulation(simulation);
            if (options.recordPath.empty() && replay.empty())
                return;

            save::ReplayMachine machine = MeasureReplayMachine(device);
            Log(Channel::Sim, Level::Info, "機械の指紋: {}", save::DescribeMachine(machine));
            if (!replay.empty())
                replay.front().SetCurrentMachine(machine, options.replayStrict);

            recorder.SetMachine(std::move(machine));
        }

        class FrameLoop {
        public:
            FrameLoop(const FrameLoopOptions& options, FrameLoopParts&& parts)
                : m_options(options),
                  m_window(std::move(parts.loopDevice.window)),
                  m_device(std::move(parts.loopDevice.device)),
                  m_direct(std::move(parts.loopDevice.direct)),
                  m_compute(std::move(parts.loopDevice.compute)),
                  m_swapChain(std::move(parts.loopDevice.swapChain)),
                  m_probe(parts.probe),
                  m_world(std::move(parts.world)),
                  m_surface(std::move(parts.surface)),
                  m_view(std::move(parts.view)),
                  m_viewController(m_world->ViewVolume().cellsPerSide, options.view, options.camera),
                  m_replay(std::move(parts.replay)),
                  // 通常の起動でもファイルを見る(D-438・T-0243)。物質を足す・消す表も当てる(既定の Remap。T-0266)
                  m_tableReload(WorldTableSource(options), std::move(parts.reactionTable), WatchesPackages(options)),
                  m_scheduler(m_world->UnitsPerTick(), {.targetFps = static_cast<double>(options.targetFps),
                                                        .maxUnitsPerFrame = m_world->MaxUnitsPerFrame()}),
                  m_computeFrequency(m_compute.TimestampFrequency()),
                  m_directFrequency(m_direct.TimestampFrequency()) {
                // 再生ファイルの差し替えの表は、再生が印の版から探す(T-0193)
                for (const auto& table : parts.replayTables)
                    m_tableReload.AddKnown(table);

                // 区画のある世界の表の差し替え: 区画の欄の作りが変わる表は、読み直した時に理由付きで断る(古い表のまま。
                // 理由はエディタの反応表の行とログ。差し替えの刻みで RecordFrame が断って止まらないように前もって聞く。T-0672・ADR-0300)
                m_tableReload.SetWorldCheck(
                    [this](const sim::BakedReactionTable& table) { return m_world->CheckTableSwap(table); });

                // --screenshot-tick: その刻みの始めで世界を止める(写すのは S(その刻み)。T-0025)
                if (options.screenshotTick)
                    m_scheduler.SetStopTick(*options.screenshotTick);

                // 描画の質の段(T-1576・D-745): 線は絵の 1 フレーム(既定 60 fps・画質優先のモードは 30 fps)。--render-quality なら固定
                m_quality = RenderQualityGovernor(
                    DebugViewQualityLevels(), {.frameMilliseconds = 1000.0 / static_cast<double>(options.targetFps)});
                // --screenshot-tick(基準の絵と比べる)で段を指定しない時は段 0 に固定する: 自動の段は GPU の重さで変わり、
                // 重い世界(仮の世界)では写す時に段 4(解像度 50 %)へ下がって基準と合わなかった(T-1625)
                if (options.renderQuality >= 0)
                    m_quality.Fix(static_cast<uint32_t>(options.renderQuality));
                else if (options.screenshotTick)
                    m_quality.Fix(0);

                // --trace: 起動時の範囲(ProbeSim を作った時に GPU へ渡した)を集める
                if (!options.tracePath.empty())
                    m_traceCapture.emplace_back(options.tracePath, options.trace);

                // --record: どの世界の記録か(T-0371)
                m_recorder.SetWorld(options.world);
                AttachReplayMachine(options, m_device.Get(), m_recorder, m_replay);
                m_rebuilds = parts.rebuilds;
                m_tickCosts = sim::TickCostAccumulator(m_world->UnitsPerTick());
                m_tickOverlaps = sim::TickCostAccumulator(m_world->UnitsPerTick());
                m_unitAloneFrame.assign(m_world->UnitsPerTick(), UINT64_MAX);
                m_simSlotCount = m_world->FrameSlotCount();

                // 面に沿っての印は見る体積の区画(エディタの時だけ持つ)を口のフックで読み戻すので、どの世界でも動く(T-1441・D-733)。
                // 覗き窓は D-724(観察で細かくする影は止める)で消した(R-13a-3・T-1587)
                if (m_probe == nullptr)
                    Log(Channel::Sim, Level::Info,
                        "新しい世界: トレース・伝導のグラフのカウンタは仮の世界だけ(止めた。R-8 以降)");
                if (options.autoCopy)
                    m_worldCopy.StartAuto();

                // --check-physics: 窓と同じ場面の CPU の物理(重力は起動時の表の環境の値。T-0400)。物を持つ世界だけ
                // (新しい世界は --new-world-objects の時だけ物を持つ。T-1686)
                const sim::BakedReactionTable& initialTable = m_tableReload.Find(m_tableReload.InitialVersion())->table;
                const bool worldHasObjects = m_probe != nullptr || options.newWorldObjects;
                if (HasStackScene(options, initialTable) && options.checkPhysics && worldHasObjects) {
                    m_physicsCheck = std::make_unique<sim::PhysicsWorld>(
                        sim::MakeLayoutPhysicsScene(initialTable.worldLayout),
                        sim::PhysicsParametersFor(initialTable.environment));
                    m_physicsCheckEnvironment = initialTable.environment;
                }
            }

            [[nodiscard]] bool CreateFrameSlots();
            [[nodiscard]] bool CreateEditor();
            [[nodiscard]] bool CreateSavePoints();
            [[nodiscard]] int Run();

            // 世界を作り直す依頼で終わった(T-0453)。窓と GPU と今の表を渡す(この後の FrameLoop は壊すだけ)
            [[nodiscard]] bool RebuildRequested() const { return m_rebuildRequested; }
            [[nodiscard]] LoopRebuild ReleaseForRebuild();

        private:
            // --- 描画 ---
            bool RecordRenderLists();
            bool RecordRenderList(uint32_t index, RenderList& renderList);
            [[nodiscard]] static ID3D12GraphicsCommandList10* RenderListFor(const FrameSlot& slot,
                                                                            uint32_t resolutionPercent);
            bool HandleResize();
            void SubmitRender();
            [[nodiscard]] bool WantsScreenshot() const;
            [[nodiscard]] bool SubmitScreenshot();
            [[nodiscard]] bool WriteScreenshot();
            [[nodiscard]] bool NeedsStopExtraction() const;
            [[nodiscard]] bool WantsPreviousExtraction(SimCursor start, uint64_t endTick, bool restoring,
                                                       uint64_t extraction);
            [[nodiscard]] bool TimeFlows() const;
            void CountFrameInterval(Clock::time_point presentEnd);
            void ApplyRenderQuality(render::DebugViewConstants& constants, FrameSlot& slot);
            [[nodiscard]] double SimDemandMilliseconds() const;
            [[nodiscard]] ViewBlend ChooseViewBlend() const;
            void CountViewBlend(const ViewBlend& blend);

            // --- シミュの読み戻し ---
            void CollectSimSubmissions();
            void ReportSimReadback(const sim::WorldFrameReadback& readback, bool aloneProbe);
            void ReportSimCost(const sim::WorldFrameReadback& readback, bool aloneProbe);
            void ApplySimVerdicts();
            double ReportUnitCosts(const PendingSimCost& cost, const SimVerdict& verdict);
            void ReportOverlapCredit(const PendingSimCost& cost, const SimVerdict& verdict);
            [[nodiscard]] bool WantsAloneProbe(SimCursor start, uint32_t unitCount) const;
            void WatchWeight(uint32_t firstUnit, std::span<const uint64_t> unitGpuTicks,
                             std::span<const uint64_t> unitOverlapped,
                             std::span<const sim::WorldTickSummary> summaries);
            void ReportWeightWatch();
            [[nodiscard]] double TickBudgetMilliseconds() const;
            void ReportEvents(const sim::WorldFrameReadback& readback);
            void CheckPhysics(const sim::WorldTickSummary& summary);
            void NotePhysicsCheckGravity();
            void CollectFrameSlot(uint32_t slotIndex);
            void CalibrateQueueClocks();
            void AdvanceQueueOverlap();
            void LogQueueOverlap(const Stats& stats, std::string_view label) const;

            // --- コマンド(クリックと再生)---
            void QueueClicks();
            void UpdateSurfacePicker();
            void AddAutoClick(std::vector<render::CellCoordinate>& cells) const;
            void QueuePushes();
            [[nodiscard]] std::vector<sim::Command> TakeCommands(SimCursor start);
            [[nodiscard]] std::vector<sim::Command> TakeClickCommands(uint64_t applyTick, uint32_t limit);
            void TakeTableSwaps(SimCursor start, uint32_t limit, std::vector<sim::Command>& commands);
            void RemapLivePlaceCommands(std::vector<sim::Command>& commands);
            void RemapCommandsFrom(uint64_t tick, uint64_t fromVersion, uint64_t toVersion,
                                   std::vector<sim::Command>& commands, std::vector<sim::Command>* extra = nullptr);
            void NoteQueuedPlaces(std::span<const sim::Command> commands);
            [[nodiscard]] bool FinishReplay();
            bool SubmitSim();

            // --- 連鎖のトレース(--trace・T。frame/trace_capture.h)---
            void RequestTrace();
            void StartRequestedTrace(SimCursor start);
            void CollectTrace(const sim::ProbeFrameReadback& readback);
            [[nodiscard]] bool FinishTrace();

            // --- フレームの流れ ---
            bool RunFrame(Clock::time_point frameStart);
            int Finish(bool failed, Clock::time_point start);
            int FinishForRebuild(Clock::time_point start);
            [[nodiscard]] bool IsDeviceLost() const;

            // --- エディタと時間の操作(T-0023)---
            void BuildEditor();
            void ApplyMixRequest(const editor::MixRequest& request);
            void RequestRebuild();
            void CheckAutoRebuild();
            void UpdateWorldCopy();
            [[nodiscard]] WorldCopyRunner::CreateCopy WorldCopyFactory() const;
            void UpdatePlayMetrics();
            [[nodiscard]] PlayMetricRunner::CreateMeasurer PlayMetricFactory() const;
            // 本物の世界 worldCount 個ぶんの VRAM を足すと budget を超えるなら理由(T-1479)
            [[nodiscard]] std::optional<std::string> VramShortage(uint32_t worldCount, std::string_view what) const;
            [[nodiscard]] bool SubmitEditor();
            void ApplyTimeRequest(const editor::TimeRequest& request);
            void CheckAutoTime();
            void SetWorldSpeed(double speed);
            void RunAutoWorldSpeed();
            void FilterEditorInput(std::vector<InputEvent>& events) const;
            [[nodiscard]] editor::EditorStatus MakeEditorStatus() const;
            [[nodiscard]] editor::GraphPanelStatus MakeGraphPanelStatus() const;
            [[nodiscard]] std::vector<editor::BrushPreviewLine> MakeBrushPreview() const;

            // --- 巻き戻し(保存点 + 再生。T-0143・ADR-0036)---
            [[nodiscard]] std::string RewindUnavailableReason() const;
            [[nodiscard]] std::vector<uint64_t> SavePointTicks() const;
            void RequestRewind(uint64_t tick);
            [[nodiscard]] uint32_t PrepareRewind();
            [[nodiscard]] uint32_t SaveSlotFor(SimCursor start, uint32_t unitCount, uint32_t restoreFrom) const;
            [[nodiscard]] std::vector<sim::Command> TakeLiveCommands(uint64_t applyTick, uint64_t endApplyTick,
                                                                     uint32_t limit);
            void CheckAutoRewind();
            void UndoBrushStroke();
            void RedoBrushStroke();
            [[nodiscard]] std::expected<uint64_t, std::string> PlanStrokeRewind(uint64_t firstTick) const;
            [[nodiscard]] bool CreateAutoReload();

            // --- 編集の状態とプレイ(T-0497・D-491)---
            void StartPlay();
            void StopPlay();
            void ApplyEditCommands();
            void ApplyEditTable();
            void SetBoundaryTable(uint64_t tick, const std::shared_ptr<const script::LoadedReactionTable>& table,
                                  bool sent);
            void UpdateEditHold();
            [[nodiscard]] uint64_t UndoFloor() const;
            void UpdateAutoPlay();
            // --auto-play の置く物(形〔世界の mm〕と材料。MakeAutoPlayStrokes)
            struct AutoPlayStrokes {
                sim::WorldPlace a;
                sim::WorldPlace b;
                sim::WorldPlace c;
                std::string_view solid;  // A・C の材料
                std::string_view extra;  // B の材料(足す)
            };
            [[nodiscard]] AutoPlayStrokes MakeAutoPlayStrokes() const;
            void ApplyAutoPlayAction(AutoPlayAction action);

            // --- 計測 ---
            void LogStats(const Stats& stats, Clock::duration elapsed, std::string_view label) const;
            void AddStats(const Stats& frame);

            // --- 窓と GPU ---
            FrameLoopOptions m_options;
            std::unique_ptr<Window> m_window;
            gpu::Device m_device;
            gpu::Queue m_direct;
            gpu::Queue m_compute;
            gpu::SwapChain m_swapChain;

            // --- シミュと表示 ---
            // 世界は口 sim::World で使う。口に載らない仮の世界の道具(面に沿って・保存点の表・写し・トレース・物理の
            // カウンタ)は、移る間だけ m_probe から(R-3〜R-13 で減らす。T-1406)
            sim::ProbeWorld* m_probe = nullptr;  // 仮の世界なら m_world と同じもの(持たない)。新しい世界なら nullptr
            std::unique_ptr<sim::World> m_world;
            sim::ViewSolidMarkReadback m_surface;
            render::DebugView m_view;
            render::DebugViewController m_viewController;
            // 筆の「面に沿って」(T-0332): 最後に読み戻した物の印と、光線を通す印(運びの途中は押した時のまま)
            std::vector<uint32_t> m_latestSurface;
            std::vector<uint32_t> m_pickSurface;
            bool m_surfaceChanged = false;

            // --- 記録・再生・画面の保存 ---
            std::vector<save::ReplayPlayer> m_replay;  // 再生中なら 1 つ
            save::ReplayRecorder m_recorder;           // --record のときだけ使う
            TableHotReload
                m_tableReload;  // 反応表のホットリロード(--editor でファイルを見る。再生は印の表を当てる。T-0139)
            std::vector<sim::WorldTableSwap> m_frameTableSwaps;  // 次に記録するフレームで当てる差し替え
            // 前のフレームまでに GPU のキューへ足した生の置くコマンドの最後の刻み + 1(物質 ID を持つ。この刻みより前の差し替えは
            // そのコマンドを付け替えられないので、ここまで待つ。T-0266)
            uint64_t m_queuedPlaceTickEnd = 0;
            bool m_tableSwapFailed = false;                       // 再生の印の表を持っていない(止まる)
            std::vector<render::ScreenshotCapture> m_screenshot;  // --screenshot で写したら 1 つ

            // --- 連鎖のトレース ---
            std::vector<TraceCapture> m_traceCapture;  // 集めているトレース(0 か 1 つ。GPU の範囲は 1 つだけなので)
            bool m_traceRequested = false;             // T が押された(次に投げるフレームから始める)
            bool m_traceWriteFailed = false;           // 途中で書けなかった(終わるときに失敗にする)
            std::optional<render::CellCoordinate> m_lastPokedCell;  // T の中心(まだなら見る体積の真ん中)

            // --- 描画の枠 ---
            std::array<FrameSlot, FRAME_SLOT_COUNT> m_frames;
            ComPtr<ID3D12QueryHeap> m_renderTimestamps;
            ComPtr<ID3D12Resource> m_renderTimestampReadback;
            uint64_t m_frameNumber = 0;  // 描いたフレームの数

            // --- シミュの投入と抽出 ---
            SimScheduler m_scheduler;
            RenderQualityGovernor m_quality{DebugViewQualityLevels()};  // 描画の質の段(T-1576・D-745)
            FramePacer m_pacer;                                         // 画質優先のモードの歩調(T-1576)
            std::array<SimSubmission, MAX_SIM_SLOT_COUNT> m_simSubmissions;
            uint32_t m_simSlotCount = 1;  // 使う枠の数(世界の FrameSlotCount())
            uint64_t m_simSubmissionCount = 0;
            std::optional<Clock::time_point>
                m_lastPresentEnd;                        // 前のフレームの Present を終えた時(フレームの間隔。T-1593)
            uint64_t m_lastExtraction = 0;               // 最後に投げた抽出の番号
            uint64_t m_lastExtractionTick = UINT64_MAX;  // 最後に投げた抽出が写す状態の刻み(まだなら UINT64_MAX)
            CompletedExtraction m_completedExtraction;

            // 抽出の組ごとに、最後にそれを読んだ描画のフェンスの値
            std::array<uint64_t, VIEW_TARGET_COUNT> m_lastRenderReading{};
            // 抽出の組ごとに、最後に投げた抽出の番号と、それが写す状態の刻み(補間の 2 組を選ぶ。T-1575)
            std::array<uint64_t, VIEW_TARGET_COUNT> m_targetExtraction{};
            std::array<uint64_t, VIEW_TARGET_COUNT> m_targetTick{};
            uint64_t m_extractionEpoch = 0;      // 補間に使ってよい最初の抽出の番号(戻した後は前の流れの組を混ぜない)
            sim::WorldTickSummary m_latestHash;  // 最後に読み戻した刻みの状態の要約

            // --- CPU の物理との突き合わせ(--check-physics。T-0098)---
            std::unique_ptr<sim::PhysicsWorld> m_physicsCheck;
            std::vector<sim::Command> m_physicsCheckPushes;  // 投げた押すコマンド(刻みの順)
            sim::WorldPhysics m_physicsCheckEnvironment;     // 今の表の環境の値(差し替えで替わる。T-0444)
            std::vector<std::pair<uint64_t, int64_t>> m_physicsCheckGravity;  // (刻み, その刻みからの重力 2^-20 m/s²)
            uint64_t m_physicsCheckMismatches = 0;

            // --- コマンド ---
            std::vector<sim::Command> m_pendingCommands;
            std::vector<PendingClick> m_clicks;
            uint32_t m_nextSequence = 0;

            // --- エディタと時間の操作(T-0023)---
            editor::TimeControl m_timeControl;
            std::unique_ptr<editor::EditorOverlay> m_editor;  // --editor のときだけ(窓より先に壊す)
            SimCursor m_autoTimeHold;                         // --auto-time: 止めた後に控えたカーソル
            bool m_autoTimeFailed = false;

            // --- 世界の時間の速さ(作り手が決める。T-1578・D-754。エディタの速さとは別で、掛け合わせて渡す)---
            double m_worldSpeed = WORLD_SPEED_NORMAL;
            SimCursor m_autoWorldSpeedHold;  // --auto-world-speed: 止めた後に控えたカーソル
            bool m_autoWorldSpeedFailed = false;
            std::optional<AutoReload> m_autoReload;  // --auto-reload(T-0195)

            // --- 巻き戻し(T-0143)---
            uint32_t m_savePointCount = 0;          // 刻み 0 の保存点(TICK_ZERO_SAVE_SLOT)を含めた数
            uint64_t m_rewindRequest = UINT64_MAX;  // 次に投げるフレームで戻す保存点の刻み
            uint32_t m_rewindCount = 0;
            bool m_extractAfterRewind = false;  // 止めている間に戻したら、戻した状態を抽出だけのリストで見せる
            // 今の流れで GPU のキューへ足したコマンド(刻みの順。再生ファイルを流していない時)と、巻き戻した後に足し直すコマンド
            std::vector<sim::Command> m_commandHistory;
            std::deque<sim::Command> m_rewindFeed;
            bool m_catchUpAfterRewind = false;            // 筆の元に戻す: 戻した後、元の刻みまで流し直す(T-0278)
            std::optional<uint64_t> m_lastTableSwapTick;  // 最後に反応表を差し替えた刻み(それより前へは元に戻さない)
            // 戻した後にこの刻みまで流し直す(プレイをやめて、プレイを始めた刻みより前の保存点へ戻った時。0 = しない。T-0497)
            uint64_t m_rewindCatchUpTick = 0;

            // --- 編集の状態とプレイ(T-0497・D-491)---
            uint64_t m_playStartTick = 0;      // プレイを始めた刻み P(やめるとここへ戻る。エディタなし・再生は 0)
            bool m_playStartPending = false;   // プレイを押したが、まだ最初の刻みを投げていない(P が決まっていない)
            uint32_t m_playStartSequence = 0;  // プレイを押した時のコマンドの番号(これ以降はプレイ中に作ったもの)
            // プレイを始めた刻みの保存点の番号(--editor の生の起動だけ)
            uint32_t m_playStartSlot = sim::WORLD_NO_SAVE_POINT;
            // 本物の世界 1 つが実際に使う VRAM(セーブポイントを作った後の使用量 − セーブポイントの合計。描画なども含む見積もり。T-1479)
            uint64_t m_worldVramBytes = 0;
            bool m_editApplyWarned = false;         // 編集の状態で当て直せない(保存点なし)と知らせた(T-0509)
            AutoPlay m_autoPlay;                    // --auto-play
            editor::TimeRequest m_autoPlayRequest;  // --auto-play のプレイ・やめる(BuildEditor でボタンと同じ道へ)

            // --- 計測 ---
            uint64_t m_computeFrequency = 0;
            uint64_t m_directFrequency = 0;
            // 2 つのキューの重なりの計器(T-1643・ADR-0645): キューごとの時刻を CPU の時計へ揃える組(1 秒ごとに揃え直す)
            QueueClock m_simClock;
            QueueClock m_renderClock;
            QueueOverlapMeter m_queueOverlap;
            // 予算の読み方(T-1644・ADR-0651): 描画と重なったかが決まるのを待つ投入・数え終えた分け方・単位ごとの単独の時間の新しさ
            std::deque<PendingSimCost> m_pendingSimCosts;
            std::vector<SimVerdict> m_simVerdicts;
            uint64_t m_simCostCount = 0;             // 読み戻した投入の番号(AddSim の id)
            std::vector<uint64_t> m_unitAloneFrame;  // 単位ごとに、最後に単独の時間が届いたフレーム(UINT64_MAX = まだ)
            uint64_t m_lastAloneProbeFrame = 0;
            bool m_aloneEstimateLow = false;  // 重なった投入が見積もりより長く単独で走った(測り直す)
            double m_listOverheadMilliseconds =
                0.0;               // シミュのリストの単位の外の仕事(抽出・写し)の長さの平均(重ならなかった投入)
            Stats m_interval;      // この 1 秒
            Stats m_lastInterval;  // 前の 1 秒(エディタの表示)
            double m_lastIntervalSeconds = 0.0;
            Stats m_total;  // 全体

            // --- 世界を作り直す(T-0453)---
            uint32_t m_rebuilds = 0;          // この世界の前に作り直した回数
            bool m_rebuildRequested = false;  // 環境ミキサーの「世界を作り直す」(Run を終え、RunFrameLoop が作り直す)
            bool m_autoRebuildDone = false;   // --auto-rebuild の後半(作り直した世界)を確かめた
            bool m_autoRebuildFailed = false;

            // --- 写しの早送り(T-0412。本物の刻みの合間に回す)---
            WorldCopyRunner m_worldCopy;

            // --- 重さの見張り(安全網の警告。T-0413・D-468): 本物の刻みが等速の予算を超えたら警告する ---
            sim::TickCostAccumulator m_tickCosts{1};
            sim::TickCostAccumulator m_tickOverlaps{1};  // 同じ組み方で「描画と重なった単位の数」を刻みごとに(T-1644)
            WeightWatch m_weightWatch;

            // --- 遊びの指標(T-0432。エディタだけ。本物の刻みの合間に回す)---
            PlayMetricRunner m_playMetrics;
        };

        // --- 作る ---

        std::expected<std::unique_ptr<Window>, std::string> CreateWindowForLoop() {
            auto window = Window::Create(L"Bicameral Engine", INITIAL_CLIENT_WIDTH, INITIAL_CLIENT_HEIGHT);
            if (!window)
                return std::unexpected(window.error());

            (*window)->PumpMessages();
            (void)(*window)->TakeResized();  // 最初の WM_SIZE。スワップチェインはこの大きさで作る

            return window;
        }

        // デバイスの検証の設定。物理のシェーダーは GPU-based validation の計装が最初の実行で数分かかる(debug。gpu_physics_test と同じ)ので、
        // 物理を入れるときは切る(debug layer は残す。T-0098)。ブランクの世界(積み木なし)も --physics の旗で決める
        // (積み木の有無で決めると、ブランクの窓は GBV の計装で最初のフレームが 5 分を超えた。T-0371)
        gpu::DeviceOptions LoopDeviceOptions(const FrameLoopOptions& options) {
            gpu::DeviceOptions deviceOptions = gpu::DefaultDeviceOptions();
            if (options.physics && deviceOptions.gpuBasedValidation) {
                deviceOptions.gpuBasedValidation = false;
                Log(Channel::Gpu, Level::Info, "物理を入れるので GPU-based validation を切る(--no-physics なら有効)");
            }

            return deviceOptions;
        }

        // 流れる区画をログに(箱とセルの数。気体の区画の重さは 1 刻み 1〜2 ms/3456 セル〔T-0592〕なので作り手が大きさを見られるように)
        void LogLayoutRegions(const sim::WorldLayout& layout) {
            const auto cells = [](const std::array<uint32_t, 3>& size) {
                return uint64_t{size[0]} * size[1] * size[2];
            };
            // 区画の箱はやめた(D-510): 流れるなら世界いっぱい(基準の大気があれば気体・重力があれば液体)
            if (const auto& gas = layout.gasRegion)
                Log(Channel::Sim, Level::Info, "気体は世界のどこでも流れる({} セル)", cells(gas->sizeCells));

            if (const auto& liquid = layout.liquidRegion)
                Log(Channel::Sim, Level::Info, "液体は世界のどこでも流れる({} セル)", cells(liquid->sizeCells));
        }

        // 仮の世界の刻み。初めのセルと物は表の世界の組み立て(パッケージの world_cells・world_bodies。T-0398)から作る。
        // サンプルの世界は空気の中の木箱と積み木(T-0089・T-0098)、ブランクの世界は全部空のセルで物なし(T-0371)。
        // ProbeSim は作るときに読むだけ
        std::expected<sim::ProbeSim, std::string> CreateSimulation(ID3D12Device5* device,
                                                                   const FrameLoopOptions& options,
                                                                   const sim::BakedReactionTable& reactionTable) {
            const sim::PhysicsScene physicsScene = sim::MakeLayoutPhysicsScene(reactionTable.worldLayout);
            const std::vector<reaction::RxCell> initialWorld = sim::MakeProbeInitialWorld(reactionTable);

            sim::ProbeSimOptions simOptions{
                .busyIterations = options.simLoad,
                .busyPieces = options.simSplit,
                .busyPeriodTicks = options.simLoadPeriod,
                .busyBurstTicks = options.simLoadBurst,
                .trace = options.trace,
                .traceCapacity = TRACE_CAPACITY_PER_FRAME,
                .physicsScene = HasStackScene(options, reactionTable) ? &physicsScene : nullptr,
                .physicsOptions = {.broadphaseGraph = !options.physicsComputeBroadphase},
                // 世界の環境の値(表の分類 environment。ブランクは重力 0。ADR-0171・ADR-0176)
                .physicsParameters = sim::PhysicsParametersFor(reactionTable.environment),
                .initialWorld = initialWorld};
            // 見る体積の固い物の印の区画はエディタの時だけ持つ(筆の面に沿って。ゲームの実行では VRAM も段も 0。T-1441・D-733)
            simOptions.viewSolidMark = options.editor;
            // 流れる所(世界いっぱい。基準の大気があれば気体・重力があれば液体。D-510・T-0724)
            sim::SetLayoutRegions(reactionTable.worldLayout, simOptions);
            LogLayoutRegions(reactionTable.worldLayout);

            return sim::ProbeSim::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, reactionTable, simOptions);
        }

        struct CreatedWorld {
            std::unique_ptr<sim::World> world;
            sim::ProbeWorld* probe = nullptr;  // 仮の世界なら world と同じもの
        };

        // 窓の世界: 既定は仮の世界、--new-world なら新しい世界(R-7・T-1500)。初めのセルはどちらも表の世界の組み立てから
        std::expected<CreatedWorld, std::string> CreateWorld(ID3D12Device5* device, const FrameLoopOptions& options,
                                                             const sim::BakedReactionTable& reactionTable) {
            if (!options.newWorld) {
                auto simulation = CreateSimulation(device, options, reactionTable);
                if (!simulation)
                    return std::unexpected(simulation.error());

                auto probe = std::make_unique<sim::ProbeWorld>(std::move(*simulation));
                sim::ProbeWorld* raw = probe.get();
                return CreatedWorld{.world = std::move(probe), .probe = raw};
            }

            sim::GpuWorldOptions worldOptions = NewWorldOptions(reactionTable);
            worldOptions.viewSolidMark = options.editor;  // 固い物の印はエディタの時だけ(T-1441・D-733)

            // 物(--new-world-objects・仮。T-1685 = T-1641 段 a・ADR-0659): 仮の世界と同じ場面・同じ物理の値
            const sim::PhysicsScene physicsScene = sim::MakeLayoutPhysicsScene(reactionTable.worldLayout);
            if (options.newWorldObjects && HasStackScene(options, reactionTable))
                SetNewWorldObjects(worldOptions, physicsScene, reactionTable, !options.physicsComputeBroadphase);

            auto world = sim::GpuWorld::Create(device, reactionTable, worldOptions);
            if (!world)
                return std::unexpected(std::format("新しい世界: {}", world.error()));

            Log(Channel::Sim, Level::Info,
                "新しい世界(GpuWorld・R-7): 箱 {}³ セル(角はセル {})・見る体積 {}³。反応 + "
                "熱の伝導だけ(流れ・物はまだ)",
                NEW_WORLD_ROOTS_PER_AXIS * sim::LAB_BOX_EDGE, NEW_WORLD_BOX_ORIGIN_CELLS,
                (*world)->ViewVolume().cellsPerSide);
            if (const sim::GpuPhysics* objects = (*world)->Physics())
                Log(Channel::Sim, Level::Info,
                    "新しい世界の物: {} 個(--new-world-objects・T-1685。押す・物とセルの間はまだ)",
                    objects->BodyCount());

            return CreatedWorld{.world = std::move(*world)};
        }

        // 世界の反応表: データのフォルダのパッケージ(既定は exe の横の data/packages)からベイクする(T-0157・ADR-0033)。
        // 読めない・形の誤り・検査で落ちたら、窓を開く前に起動を止める(半端な表で世界を動かさない)。
        // Mod が読めなかったとき・文献の反応熱と食い違うときは、警告をログに出して続ける(ADR-0031 の 3・02 §2 の 2)
        std::expected<std::shared_ptr<const script::LoadedReactionTable>, std::string> LoadWorldReactionTable(
            const FrameLoopOptions& options) {
            const auto start = chr::steady_clock::now();
            if (const auto mixFolders = MixFolders(options); !mixFolders)
                return std::unexpected(std::format("--mix: {}", mixFolders.error()));

            const bool blankTable = options.world == save::ReplayWorld::Blank && options.packageRoot.empty() &&
                                    options.mix.empty();
            auto loaded = blankTable ? script::LoadBlankReactionTable()
                                     : script::LoadReactionTable(WorldTableSource(options));
            if (!loaded)
                return std::unexpected(loaded.error());

            const auto elapsedMs = chr::duration_cast<chr::milliseconds>(chr::steady_clock::now() - start).count();

            std::string packages;
            for (const std::string& name : loaded->loadOrder)
                packages += (packages.empty() ? "" : "・") + name;

            Log(Channel::Sim, Level::Info,
                "反応表: パッケージ {}(ゲーム本体 {}・物質 {}・規則 {}・版 {:016x}{}・読んでベイク {} ms)", packages,
                loaded->gamePackage.empty() ? "なし" : loaded->gamePackage, loaded->table.species.size() - 1,
                loaded->table.rules.size(), loaded->tableVersion, loaded->modifiedWorld ? "・改造された世界" : "",
                elapsedMs);

            for (const script::PackageRejection& rejection : loaded->rejected)
                Log(Channel::Sim, Level::Warning, "パッケージ {} を読まなかった: {}", rejection.package,
                    rejection.reason);

            for (const std::string& warning : loaded->table.warnings)
                Log(Channel::Sim, Level::Warning, "反応表: {}", warning);

            return std::make_shared<const script::LoadedReactionTable>(std::move(*loaded));
        }

        // 世界の反応表の組: 起動時の表と、再生ファイルの差し替えの表(T-0193)
        struct WorldReactionTables {
            std::shared_ptr<const script::LoadedReactionTable> initial;
            std::vector<std::shared_ptr<const script::LoadedReactionTable>> swaps;
        };

        // 再生ファイルに残った表の中身から、パッケージのフォルダを読まずに表を作り直す(T-0170・T-0193・ADR-0050)
        std::expected<WorldReactionTables, std::string> RebuildReplayTables(const save::ReplayFile& replay) {
            WorldReactionTables tables;
            for (const save::ReplayTable& stored : replay.tables) {
                auto rebuilt = script::RebuildReactionTable(stored.content, stored.version);
                if (!rebuilt)
                    return std::unexpected(rebuilt.error());

                rebuilt->loadOrder = stored.loadOrder;
                rebuilt->modifiedWorld = stored.modifiedWorld;
                auto shared = std::make_shared<const script::LoadedReactionTable>(std::move(*rebuilt));
                if (stored.version == replay.tableVersion)
                    tables.initial = std::move(shared);
                else
                    tables.swaps.push_back(std::move(shared));
            }

            std::string packages;
            for (const std::string& name : tables.initial->loadOrder)
                packages += (packages.empty() ? "" : "・") + name;

            Log(Channel::Sim, Level::Info,
                "反応表: 再生ファイルの表を使う(パッケージのフォルダは読まない)。版 {:016x}(パッケージ {}{}・物質 "
                "{}・規則 {})"
                "・差し替える表 {} 個",
                tables.initial->tableVersion, packages, tables.initial->modifiedWorld ? "・改造された世界" : "",
                tables.initial->table.species.size() - 1, tables.initial->table.rules.size(), tables.swaps.size());

            return tables;
        }

        // 世界の反応表: 再生ファイルに表の中身があればそれを、無ければパッケージから読む。
        // 表の中身が無い再生ファイル(古い形式の版 1)は今のパッケージの表で再生する。版が書いてあって違えば止める(T-0170)
        std::expected<WorldReactionTables, std::string> LoadWorldReactionTables(const FrameLoopOptions& options,
                                                                                const save::ReplayFile* replay) {
            if (replay != nullptr && !replay->tables.empty())
                return RebuildReplayTables(*replay);

            auto loaded = LoadWorldReactionTable(options);
            if (!loaded)
                return std::unexpected(loaded.error());

            if (replay == nullptr)
                return WorldReactionTables{.initial = std::move(*loaded)};

            if (replay->tableVersion == 0) {
                Log(Channel::Sim, Level::Warning,
                    "再生ファイルに反応表の版と中身が無い(古い形式)。今のパッケージの表(版 {:016x})で再生する"
                    "(記録した時と表が違えば、ハッシュが合わない)",
                    (*loaded)->tableVersion);
            } else if (replay->tableVersion != (*loaded)->tableVersion) {
                return std::unexpected(
                    std::format("再生ファイルの反応表は版 {:016x} だが、今のパッケージの表は版 {:016x}"
                                "(表の中身が再生ファイルに無いので、記録した表で再生できない)",
                                replay->tableVersion, (*loaded)->tableVersion));
            }

            return WorldReactionTables{.initial = std::move(*loaded)};
        }

        // 窓と GPU(世界を作り直しても使い続ける。T-0453)
        std::expected<LoopDevice, std::string> CreateLoopDevice(const FrameLoopOptions& options) {
            auto window = CreateWindowForLoop();
            if (!window)
                return std::unexpected(window.error());

            gpu::DeviceOptions deviceOptions = LoopDeviceOptions(options);
            deviceOptions.presentMonitor = MonitorFromWindow((*window)->Handle(), MONITOR_DEFAULTTONEAREST);
            auto device = gpu::Device::Create(options.adapter, deviceOptions);
            if (!device)
                return std::unexpected(device.error());

            ID3D12Device5* native = device->Get();

            // 描画のキューは優先度を上げる(効果は無かったが害も無い。R-LOOP-2。docs/perf.md)
            auto direct = gpu::Queue::Create(
                native, D3D12_COMMAND_LIST_TYPE_DIRECT, L"Render",
                options.renderHighPriority ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);

            auto compute = gpu::Queue::Create(native, D3D12_COMMAND_LIST_TYPE_COMPUTE, L"Sim");
            if (!direct || !compute)
                return std::unexpected("キューを作れない");

            auto swapChain = gpu::SwapChain::Create(native, device->Factory(), direct->Native(), (*window)->Handle(),
                                                    options.maxFrameLatency);
            if (!swapChain)
                return std::unexpected(swapChain.error());

            return LoopDevice{.window = std::move(*window),
                              .device = std::move(*device),
                              .direct = std::move(*direct),
                              .compute = std::move(*compute),
                              .swapChain = std::move(*swapChain)};
        }

        // 世界の部品(シミュ・面の印・描画)を窓と GPU の上に作る。初めのセルと物は表の世界の組み立てから
        std::expected<FrameLoopParts, std::string> CreateWorldParts(const FrameLoopOptions& options,
                                                                    LoopDevice&& loopDevice,
                                                                    WorldReactionTables&& tables,
                                                                    std::vector<save::ReplayPlayer>&& replay) {
            ID3D12Device5* native = loopDevice.device.Get();
            auto created = CreateWorld(native, options, tables.initial->table);
            if (!created)
                return std::unexpected(created.error());

            // 窓は世界を口 sim::World で使う(仮の世界の包みか新しい世界。T-1406・ADR-0547・T-1500)
            std::unique_ptr<sim::World> world = std::move(created->world);
            if (world->FrameSlotCount() > MAX_SIM_SLOT_COUNT || world->ViewVolume().targetCount != VIEW_TARGET_COUNT) {
                return std::unexpected(std::format(
                    "世界のリストの枠 {}(上限 {})か見る体積の書き先 {}(抽出の 7 組の約束は {})が窓に合わない",
                    world->FrameSlotCount(), MAX_SIM_SLOT_COUNT, world->ViewVolume().targetCount, VIEW_TARGET_COUNT));
            }

            auto surface = sim::ViewSolidMarkReadback::Create(native, world->ViewVolume(), world->FrameSlotCount());
            if (!surface)
                return std::unexpected(surface.error());

            auto view = render::DebugView::Create(native, gpu::SwapChain::FORMAT);
            if (!view)
                return std::unexpected(view.error());

            return FrameLoopParts{.loopDevice = std::move(loopDevice),
                                  .world = std::move(world),
                                  .probe = created->probe,
                                  .surface = std::move(*surface),
                                  .view = std::move(*view),
                                  .replay = std::move(replay),
                                  .reactionTable = std::move(tables.initial),
                                  .replayTables = std::move(tables.swaps)};
        }

        // 版 3 の再生ファイルの世界の作り(仮の世界 / 新しい世界)で options.newWorld を決める(T-1516)。版 1・2 は起動の値のまま
        std::expected<void, std::string> ApplyReplaySimulation(save::ReplaySimulation simulation,
                                                               FrameLoopOptions& options) {
            if (simulation == save::ReplaySimulation::Probe && options.newWorld)
                return std::unexpected("再生ファイルは仮の世界の記録(--new-world を外す)");

            if (simulation == save::ReplaySimulation::GpuWorld)
                options.newWorld = true;

            if (simulation == save::ReplaySimulation::GpuWorldObjects) {  // 新しい世界 + 物(T-1685)
                options.newWorld = true;
                options.newWorldObjects = true;
            }

            return {};
        }

        // options.world は再生ファイルの世界に直す(--replay のとき。T-0371)
        std::expected<FrameLoopParts, std::string> CreateParts(FrameLoopOptions& options) {
            // --- 再生ファイル(表の中身を持っていれば、パッケージより先に要る)と反応表 ---
            std::vector<save::ReplayPlayer> replay;
            if (!options.replayPath.empty()) {
                auto player = save::ReplayPlayer::Load(options.replayPath);
                if (!player)
                    return std::unexpected(player.error());

                options.world = player->File().world;
                const auto simulation = ApplyReplaySimulation(player->File().simulation, options);
                if (!simulation)
                    return std::unexpected(simulation.error());

                replay.push_back(std::move(*player));
            }

            Log(Channel::Sim, Level::Info, "世界: {}",
                options.world == save::ReplayWorld::Sample ? "サンプルの世界(空気の中の木箱と積み木)"
                                                           : "ブランクの世界(セルは全部空・物なし)");

            auto reactionTables = LoadWorldReactionTables(options, replay.empty() ? nullptr : &replay.front().File());
            if (!reactionTables)
                return std::unexpected(reactionTables.error());

            auto loopDevice = CreateLoopDevice(options);
            if (!loopDevice)
                return std::unexpected(loopDevice.error());

            return CreateWorldParts(options, std::move(*loopDevice), std::move(*reactionTables), std::move(replay));
        }

        // 作り直す世界の起動の値と部品(T-0453): 足した一覧を --mix にし(パッケージのファイルもその一覧で見る)、
        // 表示・カメラ・--frames の残りを続ける。表は読み直さず、世界が使っていた表で作る
        std::expected<FrameLoopParts, std::string> CreateRebuiltParts(FrameLoopOptions& options, LoopRebuild&& rebuild,
                                                                      uint32_t rebuilds) {
            options.mix = std::move(rebuild.mix);
            options.view = rebuild.view;
            options.camera = rebuild.camera;
            if (options.frameLimit > 0) {
                const uint64_t left = options.frameLimit > rebuild.frames ? options.frameLimit - rebuild.frames : 1;
                options.frameLimit = static_cast<uint32_t>(left);
            }

            std::string mix;
            for (const std::string& name : options.mix)
                mix += (mix.empty() ? "" : ",") + name;

            Log(Channel::Sim, Level::Info, "世界を作り直した({} 回目。--mix {} で起動したのと同じ世界・表の版 {:016x})",
                rebuilds, mix.empty() ? "なし" : mix, rebuild.table->tableVersion);

            auto parts = CreateWorldParts(options, std::move(rebuild.loopDevice),
                                          WorldReactionTables{.initial = std::move(rebuild.table)}, {});
            if (parts)
                parts->rebuilds = rebuilds;

            return parts;
        }

        bool FrameLoop::CreateFrameSlots() {
            ID3D12Device5* device = m_device.Get();
            const std::vector<uint32_t> percents = ResolutionPercents(DebugViewQualityLevels());
            for (FrameSlot& slot : m_frames) {
                if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                          IID_PPV_ARGS(&slot.allocator)))) {
                    return false;
                }

                for (const uint32_t percent : percents) {
                    RenderList& renderList = slot.lists.emplace_back(RenderList{.resolutionPercent = percent});
                    if (FAILED(device->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                          D3D12_COMMAND_LIST_FLAG_NONE,
                                                          IID_PPV_ARGS(&renderList.list)))) {
                        return false;
                    }
                }

                slot.constants = gpu::CreateBuffer(device, CONSTANTS_BYTES, gpu::BufferKind::Upload);
                if (!slot.constants)
                    return false;

                void* mapped = nullptr;
                const D3D12_RANGE noRead{};
                if (FAILED(slot.constants->Map(0, &noRead, &mapped)))
                    return false;

                slot.mappedConstants = static_cast<render::DebugViewConstants*>(mapped);
            }

            const D3D12_QUERY_HEAP_DESC queryDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
                                                  .Count = FRAME_SLOT_COUNT * TIMESTAMPS_PER_FRAME};
            if (FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_renderTimestamps))))
                return false;

            m_renderTimestampReadback = gpu::CreateBuffer(device, uint64_t{FRAME_SLOT_COUNT} * TIMESTAMPS_PER_FRAME * 8,
                                                          gpu::BufferKind::Readback);

            return m_renderTimestampReadback != nullptr && RecordRenderLists();
        }

        // バックバッファと解像度の段ごとに描画のリストを記録する(作るときと、大きさが変わったときだけ)。
        // 解像度を下げる段のリストは、小さい的へ描いて引き伸ばす(render/debug_view・T-1599)。時間の測りは引き伸ばしまで含む
        bool FrameLoop::RecordRenderLists() {
            if (!m_view.Resize(m_device.Get(), m_swapChain.Width(), m_swapChain.Height()))
                return false;

            for (uint32_t index = 0; index < FRAME_SLOT_COUNT; ++index) {
                FrameSlot& slot = m_frames[index];
                if (FAILED(slot.allocator->Reset()))
                    return false;

                for (RenderList& renderList : slot.lists) {
                    if (!RecordRenderList(index, renderList))
                        return false;
                }
            }

            return true;
        }

        bool FrameLoop::RecordRenderList(uint32_t index, RenderList& renderList) {
            FrameSlot& slot = m_frames[index];
            ID3D12GraphicsCommandList10* list = renderList.list.Get();
            if (FAILED(list->Reset(slot.allocator.Get(), nullptr)))
                return false;

            const uint32_t firstQuery = index * TIMESTAMPS_PER_FRAME;
            list->EndQuery(m_renderTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery);

            m_view.Record(
                list,
                {.backBuffer = m_swapChain.BackBuffer(index),
                 .renderTargetView = m_swapChain.RenderTargetView(index),
                 .width = m_swapChain.Width(),
                 .height = m_swapChain.Height()},
                {.extractions = ViewTargetAddresses(*m_world), .constants = slot.constants->GetGPUVirtualAddress()},
                renderList.resolutionPercent);

            list->EndQuery(m_renderTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery + 1);
            list->ResolveQueryData(m_renderTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery,
                                   TIMESTAMPS_PER_FRAME, m_renderTimestampReadback.Get(), uint64_t{firstQuery} * 8);

            return SUCCEEDED(list->Close());
        }

        bool FrameLoop::HandleResize() {
            if (m_window->IsMinimized())
                return true;

            // バックバッファを使うリストを GPU が全部終えてから(ここだけ CPU が待つ。Present の分も待つ)
            if (!m_direct.Flush() || !m_compute.Flush())
                return false;

            CollectSimSubmissions();
            for (uint32_t index = 0; index < FRAME_SLOT_COUNT; ++index)
                CollectFrameSlot(index);

            if (!m_swapChain.Resize(m_device.Get(), m_window->ClientWidth(), m_window->ClientHeight()))
                return false;

            Log(Channel::Render, Level::Info, "窓の大きさ: {}×{}", m_swapChain.Width(), m_swapChain.Height());

            return RecordRenderLists();
        }

        // --- 読み戻し(待たない)---

        // 投げた順に読む(枠は投げた順に回るので、次に使う枠がいちばん古い)。枠の番号の順に読むと、2 つが同時に終わっていたとき
        // 新しい方の刻みのハッシュが先に届き、再生の突き合わせが古い刻みを「戻ってこなかった」と数える(T-0096 で見つけた)
        void FrameLoop::CollectSimSubmissions() {
            for (uint32_t index = 0; index < m_simSlotCount; ++index) {
                const auto slot = static_cast<uint32_t>((m_simSubmissionCount + index) % m_simSlotCount);
                SimSubmission& submission = m_simSubmissions[slot];
                if (submission.read || !m_compute.IsComplete(submission.fence))
                    continue;

                submission.read = true;
                ReportSimReadback(m_world->ReadFrame(slot), submission.aloneProbe);
                if (auto surface = m_surface.Read(slot)) {
                    m_latestSurface = std::move(surface->words);
                    m_surfaceChanged = true;
                }
                if (submission.extraction > m_completedExtraction.number) {
                    m_completedExtraction = {
                        .number = submission.extraction, .fence = submission.fence, .tick = submission.extractionTick};
                }
            }
        }

        // 単位ごとの GPU 時間を SimScheduler へ(描画と重ならなかった投入だけ。ReportSimCost)。終えた刻みのハッシュとイベント
        void FrameLoop::ReportSimReadback(const sim::WorldFrameReadback& readback, bool aloneProbe) {
            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            m_interval.unitGpuMilliseconds.resize(unitsPerTick);
            for (size_t index = 0; index < readback.unitGpuTicks.size(); ++index) {
                const auto unit = static_cast<uint32_t>((readback.firstUnit + index) % unitsPerTick);
                m_interval.unitGpuMilliseconds[unit] += TimestampMilliseconds(readback.unitGpuTicks[index],
                                                                              m_computeFrequency);
            }

            // 伝導のグラフのカウンタとトレースは仮の世界だけの読み戻し(口の外。同じフレームの分)
            if (m_probe != nullptr)
                gpu::AccumulateGraphStats(m_interval.conductGraph, m_probe->LastProbeReadback().graphStats);

            m_interval.simGpuMilliseconds += TimestampMilliseconds(readback.gpuBeginTimestamp, readback.gpuEndTimestamp,
                                                                   m_computeFrequency);
            ReportSimCost(readback, aloneProbe);
            ++m_interval.simSubmissionsMeasured;
            m_interval.ticks += readback.summaries.size();
            if (!readback.summaries.empty())
                m_latestHash = readback.summaries.back();

            for (const sim::WorldTickSummary& summary : readback.summaries) {
                // 再生ファイルにはセルと物を合わせた要約を入れる(T-0098)
                if (!m_options.recordPath.empty())
                    m_recorder.AddHash(summary.tick, summary.WorldHash());

                if (m_editor)
                    m_editor->Brush().NoteHash(summary.tick, summary.WorldHash());

                m_worldCopy.NoteWorldHash(summary);
                if (m_options.autoPlay)
                    m_autoPlay.NoteHash(summary.tick, summary.WorldHash());

                if (!m_replay.empty())
                    m_replay.front().CheckHash(summary.tick, summary.WorldHash());

                if (m_physicsCheck)
                    CheckPhysics(summary);
            }

            ReportEvents(readback);
            if (m_probe != nullptr)
                CollectTrace(m_probe->LastProbeReadback());
        }

        // --- 重さの見張り(T-0413・ADR-0204・D-468・06 §6)---

        // 等速の 1 刻みの予算 = 1 フレームのシミュの予算 × 目標 fps ÷ 60 刻み/秒(エディタの速さの操作では変えない:
        // 「等速でこの刻みは予算に入るか」を見る)
        double FrameLoop::TickBudgetMilliseconds() const {
            return m_scheduler.BudgetMilliseconds() * static_cast<double>(m_options.targetFps) / 60.0;
        }

        // 終えた刻みの重さ(単位の GPU 時間の和)を予算と比べる。写しの重さの検査と同じ部品で集める(sim/tick_cost)。
        // 作り手が世界の時間の速さを変えている間は 予算 ÷ 速さ(早送りは 1 フレームに速さの数だけ刻みが要る。T-1578・D-754)。
        // 渡すのは描画と重ならなかった投入だけ(重なった投入の時間は描画の間に伸びた長さ。T-1644)。飛ばした投入をまたぐ刻みは
        // TickCostAccumulator が数えない(単位の番号が続かない)
        void FrameLoop::WatchWeight(uint32_t firstUnit, std::span<const uint64_t> unitGpuTicks,
                                    std::span<const uint64_t> unitOverlapped,
                                    std::span<const sim::WorldTickSummary> summaries) {
            std::vector<sim::TickCost> costs;
            (void)m_tickCosts.Add(firstUnit, unitGpuTicks, summaries, costs);
            // 描画と重なった単位を含む刻み(同じ組み方で数える = costs と同じ刻みが同じ順に並ぶ)
            std::vector<sim::TickCost> overlaps;
            const std::vector<uint64_t> none(unitOverlapped.empty() ? unitGpuTicks.size() : 0, 0);
            (void)m_tickOverlaps.Add(firstUnit,
                                     unitOverlapped.empty() ? std::span<const uint64_t>(none) : unitOverlapped,
                                     summaries, overlaps);
            const double allowance = TickAllowanceAtSpeed(TickBudgetMilliseconds(), m_worldSpeed);
            for (size_t index = 0; index < costs.size(); ++index) {
                const sim::TickCost& cost = costs[index];
                const double milliseconds = TimestampMilliseconds(cost.gpuTimestampTicks, m_computeFrequency);
                // 描画と重なった単位を含む刻みは下限しか分からない: 下限が予算に入るなら数えない(重いとも軽いとも言えない)
                const bool lowerBound = index < overlaps.size() && overlaps[index].gpuTimestampTicks > 0;
                if (lowerBound && milliseconds <= allowance)
                    continue;

                m_weightWatch.Note(
                    {.tick = cost.tick, .gpuMilliseconds = milliseconds, .scheduledBlocks = cost.scheduledBlocks},
                    allowance);
            }
        }

        // 1 秒ごと: 予算を超えた刻みがあれば 1 行の警告(直すべき不具合。どの刻み・何が重かったか)
        void FrameLoop::ReportWeightWatch() {
            WeightSpan span;
            uint64_t overTicks = 0;
            if (!m_weightWatch.TakeSpan(span, overTicks))
                return;

            Log(Channel::Sim, Level::Warning,
                "重さ: 刻み {}〜{} のうち {} 刻みが世界の速さ ×{:g} の予算 {:.2f} ms を超えた"
                "(いちばん重い刻み {} が {:.2f} ms = 予算の {:.0f}%・計算したブロック {})。"
                "負荷で遅れるのは直すべき不具合(D-468。重さの検査は「写しの早送り」のパネル)",
                span.firstTick, span.lastTick, overTicks, m_worldSpeed,
                TickAllowanceAtSpeed(TickBudgetMilliseconds(), m_worldSpeed), span.peakTick, span.peakMilliseconds,
                span.peakRatio * 100.0, span.peakBlocks);
        }

        // 押すコマンド(world_command.hlsli の WORLD_COMMAND_TYPE_PUSH の payload)を CPU の物理へ。押した物の番号(無ければ UINT32_MAX)
        uint32_t PushFromCommand(sim::PhysicsWorld& world, const sim::Command& command) {
            const auto word64 = [&](size_t index) {
                return static_cast<int64_t>(uint64_t{command.payload[index]} |
                                            (uint64_t{command.payload[index + 1]} << 32));
            };
            const auto direction = [&](size_t index) {
                return static_cast<int64_t>(static_cast<int32_t>(command.payload[index]));
            };

            return world.Push(physics::PxMakeVec3(word64(0), word64(2), word64(4)),
                              physics::PxMakeVec3(direction(6), direction(7), direction(8)), command.payload[9]);
        }

        // CPU の物理を S(summary.tick) まで進めて、物のハッシュを比べる(押すコマンドは同じ刻みの Step の前に)
        void FrameLoop::CheckPhysics(const sim::WorldTickSummary& summary) {
            while (m_physicsCheck->Tick() < summary.tick) {
                const uint64_t tick = m_physicsCheck->Tick();
                for (const auto& [gravityTick, gravity] : m_physicsCheckGravity) {
                    if (gravityTick == tick)
                        m_physicsCheck->SetGravity(gravity);
                }

                // 押した物はログへ(押すコマンドが物に届いたことを窓の試験が見る。GPU の側は物のハッシュで突き合わせる。T-1686)
                for (const sim::Command& command : m_physicsCheckPushes) {
                    if (command.targetTick != tick)
                        continue;

                    const uint32_t pushed = PushFromCommand(*m_physicsCheck, command);
                    if (pushed != UINT32_MAX)
                        Log(Channel::Sim, Level::Info, "--check-physics: 刻み {} の押すコマンドが物 {} を押した", tick,
                            pushed);
                }

                m_physicsCheck->Step();
            }

            if (m_physicsCheck->StateHash() == summary.bodyHash)
                return;

            if (m_physicsCheckMismatches++ == 0) {
                Log(Channel::Sim, Level::Error, "物理の突き合わせ: S({}) の物が CPU と違う(GPU {:016x} CPU {:016x})",
                    summary.tick, summary.bodyHash, m_physicsCheck->StateHash());
            }
        }

        // つつきが適用されたことをログへ(クリックから CPU に戻るまでの時間つき)。イベントは (刻み, 種類, 場所) の順に届く
        void FrameLoop::ReportEvents(const sim::WorldFrameReadback& readback) {
            const auto now = Clock::now();
            // 場所は見る体積のセルでログに出す・クリックと突き合わせる(窓の入力がセルのうち。世界の長さにするのは R-4)
            const sim::WorldViewVolume volume = m_world->ViewVolume();
            const auto cellOf = [&](const sim::WorldEvent& event) {
                const auto cell = event.place ? volume.CellOf(*event.place) : std::nullopt;
                return cell ? render::CellCoordinate{.x = (*cell)[0], .y = (*cell)[1], .z = (*cell)[2]}
                            : render::CellCoordinate{};
            };

            for (const sim::WorldEvent& event : readback.events) {
                ++m_interval.events;
                if (event.type == sim::WorldEventType::CommandLate) {
                    Log(Channel::Sim, Level::Warning, "種類 {} のコマンドが刻み {} の適用に遅れて届いた(捨てた)",
                        event.detail, event.tick);
                    continue;
                }

                if (event.type == sim::WorldEventType::PlaceApplied) {
                    const render::CellCoordinate cell = cellOf(event);
                    if (m_editor)
                        m_editor->Brush().NotePlaced(event.tick, cell);
                    else
                        Log(Channel::Sim, Level::Info, "置く: 刻み {} で ({}, {}, {}) を中心に置いた", event.tick,
                            cell.x, cell.y, cell.z);

                    continue;
                }

                if (event.type == sim::WorldEventType::BodyPushed) {
                    if (event.detail == sim::WORLD_PUSHED_NOTHING)
                        Log(Channel::Sim, Level::Info, "押す: 刻み {} で光線の先に動く物が無かった", event.tick);
                    else
                        Log(Channel::Sim, Level::Info, "押す: 刻み {} で物 {} を押した", event.tick, event.detail);

                    continue;
                }

                const render::CellCoordinate cell = cellOf(event);
                const auto click = rng::find_if(m_clicks, [&](const PendingClick& pending) {
                    return pending.tick == event.tick && pending.cell == cell;
                });

                const double latency = click != m_clicks.end() ? Milliseconds(now - click->time) : 0.0;

                Log(Channel::Sim, Level::Info,
                    "つつき ({}, {}, {}) を刻み {} で適用(クリックから CPU に戻るまで {:.1f} ms)", cell.x, cell.y,
                    cell.z, event.tick, latency);

                if (click != m_clicks.end())
                    m_clicks.erase(click);
            }

            if (readback.droppedEventCount > 0) {
                Log(Channel::Sim, Level::Warning, "イベントのリングが溢れて {} 件を落とした",
                    readback.droppedEventCount);
            }
        }

        // 描画の枠を使い回す前に: 前にその枠で投げたリストの終わりを確かめ、タイムスタンプを読む
        void FrameLoop::CollectFrameSlot(uint32_t slotIndex) {
            FrameSlot& slot = m_frames[slotIndex];
            if (slot.renderFence == 0)
                return;

            if (!m_direct.IsComplete(slot.renderFence)) {
                ++m_interval.cpuWaits;  // スワップチェインの待ちがあるので、ふつうは起きない
                m_direct.WaitCpu(slot.renderFence);
            }

            std::array<uint64_t, size_t{FRAME_SLOT_COUNT} * TIMESTAMPS_PER_FRAME> timestamps{};
            if (gpu::ReadBuffer(m_renderTimestampReadback.Get(), std::as_writable_bytes(std::span(timestamps)))) {
                const size_t first = size_t{slotIndex} * TIMESTAMPS_PER_FRAME;
                const double milliseconds = TimestampMilliseconds(timestamps[first], timestamps[first + 1],
                                                                  m_directFrequency);
                m_scheduler.ReportRenderTime(milliseconds);
                m_quality.Report(slot.qualityLevel, milliseconds, SimDemandMilliseconds());
                m_interval.renderGpuMilliseconds += milliseconds;
                ++m_interval.renderFramesMeasured;
                if (timestamps[first + 1] > timestamps[first]) {
                    m_queueOverlap.AddRender(m_renderClock.Milliseconds(timestamps[first]),
                                             m_renderClock.Milliseconds(timestamps[first + 1]));
                }
            }

            slot.renderFence = 0;
        }

        // --- 2 つのキューの重なりの計器(T-1643・ADR-0645。frame/queue_overlap.h)---

        // キューごとの GPU の時刻と CPU の時計(QPC)の組を取り直す。どちらかが取れなければ前の組のまま
        void FrameLoop::CalibrateQueueClocks() {
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            const auto calibrate = [&](const gpu::Queue& queue, uint64_t gpuFrequency, QueueClock& clock) {
                uint64_t gpuTimestamp = 0;
                uint64_t cpuTimestamp = 0;
                if (gpuFrequency == 0 || FAILED(queue.Native()->GetClockCalibration(&gpuTimestamp, &cpuTimestamp)))
                    return;

                clock = {.gpuFrequency = gpuFrequency,
                         .cpuFrequency = static_cast<uint64_t>(frequency.QuadPart),
                         .gpuReference = gpuTimestamp,
                         .cpuReference = cpuTimestamp};
            };

            calibrate(m_compute, m_computeFrequency, m_simClock);
            calibrate(m_direct, m_directFrequency, m_renderClock);
        }

        // 届いた区間を 1 秒の区切りへ数え、数え終えたシミュの投入を見積もりへ(毎フレーム。T-1644)。
        // シミュのリストが GPU に 1 つも無ければ「今」まで進める。時計を揃え直すのは 1 秒ごと(CalibrateQueueClocks)
        void FrameLoop::AdvanceQueueOverlap() {
            const bool simInFlight = std::ranges::any_of(
                std::span(m_simSubmissions).first(m_simSlotCount),
                [](const SimSubmission& submission) { return !submission.read; });
            std::optional<double> simIdleFrom;
            if (!simInFlight && m_simClock.Valid()) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                simIdleFrom = m_simClock.CpuMilliseconds(static_cast<uint64_t>(now.QuadPart));
            }

            m_queueOverlap.Advance(m_interval.queues, simIdleFrom, &m_simVerdicts);
            ApplySimVerdicts();
        }

        // --- 予算の読み方(T-1644・ADR-0651)---

        // 読み戻した投入を、描画と重なったかが決まるまで持つ(区間は計器へ)。--sim-budget-stretched・時計が揃っていない時は、
        // 前の読み方(重なりを見ずにすぐ見積もりへ。比べる用)
        void FrameLoop::ReportSimCost(const sim::WorldFrameReadback& readback, bool aloneProbe) {
            const bool timed = readback.gpuEndTimestamp > readback.gpuBeginTimestamp;
            const bool classify = timed && !m_options.simBudgetStretched && m_simClock.Valid() && m_renderClock.Valid();
            if (!classify) {
                const uint32_t unitsPerTick = m_world->UnitsPerTick();
                for (size_t index = 0; index < readback.unitGpuTicks.size(); ++index) {
                    const auto unit = static_cast<uint32_t>((readback.firstUnit + index) % unitsPerTick);
                    m_scheduler.ReportUnitTime(unit,
                                               TimestampMilliseconds(readback.unitGpuTicks[index], m_computeFrequency));
                }
                WatchWeight(readback.firstUnit, readback.unitGpuTicks, {}, readback.summaries);
            }
            if (!timed)
                return;

            // 単位はリストの始めから続けて並ぶ(GpuWorld・ProbeSim のタイムスタンプ: 始め・単位 i の終わり …)
            double unitMilliseconds = 0.0;
            std::vector<double> unitEnds;
            unitEnds.reserve(readback.unitGpuTicks.size());
            uint64_t unitEnd = readback.gpuBeginTimestamp;
            for (const uint64_t ticks : readback.unitGpuTicks) {
                unitMilliseconds += TimestampMilliseconds(ticks, m_computeFrequency);
                unitEnd += ticks;
                unitEnds.push_back(m_simClock.Milliseconds(unitEnd));
            }

            const uint64_t id = ++m_simCostCount;
            m_queueOverlap.AddSim(m_simClock.Milliseconds(readback.gpuBeginTimestamp),
                                  m_simClock.Milliseconds(readback.gpuEndTimestamp),
                                  static_cast<uint32_t>(readback.unitGpuTicks.size()), unitMilliseconds, id, unitEnds);
            if (!classify)
                return;

            // 分けられないまま溜まり続けない(描画のタイムスタンプが届かない時など。古い方から捨てる = 見積もりに使わないだけ)
            constexpr size_t MAX_PENDING_SIM_COSTS = 256;
            if (m_pendingSimCosts.size() >= MAX_PENDING_SIM_COSTS)
                m_pendingSimCosts.pop_front();

            m_pendingSimCosts.push_back({.id = id,
                                         .aloneProbe = aloneProbe,
                                         .firstUnit = readback.firstUnit,
                                         .unitGpuTicks = readback.unitGpuTicks,
                                         .summaries = readback.summaries});
        }

        // 数え終えた投入を見積もりへ。重ならなかった投入: 単位の時間を SimScheduler と重さの見張りへ。重なった投入: 単位の時間は
        // 描画の間に伸びた長さで重さではない(ADR-0645)ので見積もりに使わず、描画の陰で進んだ分を予算へ
        void FrameLoop::ApplySimVerdicts() {
            for (const SimVerdict& verdict : m_simVerdicts) {
                while (!m_pendingSimCosts.empty() && m_pendingSimCosts.front().id < verdict.id)
                    m_pendingSimCosts.pop_front();  // 分け方の届かない投入(前の読み方の分)は捨てる

                if (m_pendingSimCosts.empty() || m_pendingSimCosts.front().id != verdict.id)
                    continue;

                const PendingSimCost cost = std::move(m_pendingSimCosts.front());
                m_pendingSimCosts.pop_front();
                if (cost.unitGpuTicks.empty())
                    continue;  // 抽出だけの投入

                const double unitMilliseconds = ReportUnitCosts(cost, verdict);
                if (verdict.alone) {
                    // リストの単位の外の仕事(抽出・読み戻しの写し)の長さを覚える(重なった投入の陰の分を出す時に足す)。
                    // 重ねずに測った投入でなければ「陰で進んだ分 0」も予算へ(陰が無い場面で予算を戻す)
                    const double overhead = std::max(verdict.lengthMilliseconds - unitMilliseconds, 0.0);
                    m_listOverheadMilliseconds += (overhead - m_listOverheadMilliseconds) * LIST_OVERHEAD_SMOOTHING;
                    m_aloneEstimateLow = false;
                    if (!cost.aloneProbe)
                        m_scheduler.ReportOverlapCredit(0.0);
                } else if (!cost.aloneProbe) {
                    ReportOverlapCredit(cost, verdict);
                }
            }

            m_simVerdicts.clear();
        }

        // 単位ごと: 描画と重ならなかった単位の時間だけを SimScheduler の見積もりへ(重なった単位の時間は描画の間に伸びた長さ)。
        // 重さの見張りへは、重なった単位を下限(長さ − 重なり = 描画の間は進まなかったと見た時間)にして渡す(下限でも予算を超えた刻みは
        // 確かに超えている。T-1644)。返すのは単位の時間の和
        double FrameLoop::ReportUnitCosts(const PendingSimCost& cost, const SimVerdict& verdict) {
            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            const bool perUnit = verdict.unitOverlapMilliseconds.size() == cost.unitGpuTicks.size();
            std::vector<uint64_t> lowerTicks(cost.unitGpuTicks.size());
            std::vector<uint64_t> overlapped(cost.unitGpuTicks.size());
            double sum = 0.0;
            for (size_t index = 0; index < cost.unitGpuTicks.size(); ++index) {
                const auto unit = static_cast<uint32_t>((cost.firstUnit + index) % unitsPerTick);
                const double milliseconds = TimestampMilliseconds(cost.unitGpuTicks[index], m_computeFrequency);
                const double overlap = perUnit ? verdict.unitOverlapMilliseconds[index]
                                               : (verdict.alone ? 0.0 : milliseconds);
                sum += milliseconds;
                if (OverlapCountsAsAlone(overlap, milliseconds)) {
                    m_scheduler.ReportUnitTime(unit, milliseconds);
                    m_unitAloneFrame[unit] = m_frameNumber;
                    lowerTicks[index] = cost.unitGpuTicks[index];
                    continue;
                }

                const double share = milliseconds > 0.0 ? std::max(milliseconds - overlap, 0.0) / milliseconds : 0.0;
                lowerTicks[index] = static_cast<uint64_t>(static_cast<double>(cost.unitGpuTicks[index]) * share);
                overlapped[index] = 1;
            }

            WatchWeight(cost.firstUnit, lowerTicks, overlapped, cost.summaries);

            return sum;
        }

        // 描画と重なった投入: シミュが描画の陰で進めた仕事 = 単独で走った時の長さの見積もり(単位の単独の時間の和 + リストの単位の外の仕事)
        // − 描画と重ならずに走った長さ(0〜重なった長さ)
        void FrameLoop::ReportOverlapCredit(const PendingSimCost& cost, const SimVerdict& verdict) {
            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            double aloneMilliseconds = m_listOverheadMilliseconds;
            for (size_t index = 0; index < cost.unitGpuTicks.size(); ++index) {
                const double estimate = m_scheduler.UnitMilliseconds(
                    static_cast<uint32_t>((cost.firstUnit + index) % unitsPerTick));
                if (estimate <= 0.0)
                    return;  // まだ単独で測っていない単位がある

                aloneMilliseconds += estimate;
            }

            const double ranAlone = std::max(verdict.lengthMilliseconds - verdict.overlapMilliseconds, 0.0);
            if (ranAlone > aloneMilliseconds * ALONE_ESTIMATE_LOW_RATIO + ALONE_ESTIMATE_LOW_MILLISECONDS)
                m_aloneEstimateLow = true;  // 単独の見積もりが軽すぎる(世界が重くなった)。次の機会に測り直す

            m_scheduler.ReportOverlapCredit(std::clamp(aloneMilliseconds - ranAlone, 0.0, verdict.overlapMilliseconds));
        }

        // 重ねずに測る投入にするか: このフレームの単位に単独の時間がまだ無い単位があれば毎フレーム。古くなった(ALONE_STALE_FRAMES)か
        // 見積もりが軽すぎると読んだ時は ALONE_PROBE_RETRY_FRAMES に 1 回まで。描画を先に投げているので、このフレームの描画が終わってから走る
        bool FrameLoop::WantsAloneProbe(SimCursor start, uint32_t unitCount) const {
            if (unitCount == 0 || m_options.simOnDirect || m_options.simBudgetStretched)
                return false;

            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            bool stale = m_aloneEstimateLow;
            for (uint32_t index = 0; index < std::min(unitCount, unitsPerTick); ++index) {
                const uint64_t last = m_unitAloneFrame[(start.unit + index) % unitsPerTick];
                if (last == UINT64_MAX)
                    return true;

                if (m_frameNumber - last >= ALONE_STALE_FRAMES)
                    stale = true;
            }

            return stale && m_frameNumber - m_lastAloneProbeFrame >= ALONE_PROBE_RETRY_FRAMES;
        }

        // 重なり・1 フレームの GPU 時間(どちらかが動いていた時間)・単位あたりのシミュの GPU 時間(重ならなかった / 重なった投入)。
        // 重なった投入の単位の時間は描画の間に伸びた長さで、重さではない(SimScheduler の見積もりの読み違え。T-1644 の前提)
        void FrameLoop::LogQueueOverlap(const Stats& stats, std::string_view label) const {
            const QueueOverlapWindow& queues = stats.queues;
            if (queues.renderCount == 0 || queues.spanMilliseconds <= 0.0)
                return;

            const auto percent = [](double part, double whole) {
                return whole > 0.0 ? part * 100.0 / whole : 0.0;
            };
            const double alone = queues.AloneMillisecondsPerUnit();
            const double overlapped = queues.OverlappedMillisecondsPerUnit();
            Log(Channel::Core, Level::Info,
                "{}: 2 つのキュー{}: 1 フレームの GPU 時間(どちらかが動いていた)平均 {:.3f}・最大 {:.3f} ms  "
                "描画 {:.3f} ms/フレーム(1 回の最大 {:.3f})  シミュ {:.3f} ms/フレーム(1 回の最大 {:.3f})  "
                "重なり {:.3f} ms/フレーム(シミュの {:.1f} %)  GPU の空き {:.1f} %",
                label, m_options.simOnDirect ? "(重ねない = --sim-on-direct)" : "", queues.BusyPerFrameMilliseconds(),
                queues.busyPerFrameMaxMilliseconds, queues.renderMilliseconds / static_cast<double>(queues.renderCount),
                queues.renderMaxMilliseconds, queues.simMilliseconds / static_cast<double>(queues.renderCount),
                queues.simMaxMilliseconds, queues.overlapMilliseconds / static_cast<double>(queues.renderCount),
                percent(queues.overlapMilliseconds, queues.simMilliseconds),
                percent(queues.spanMilliseconds - queues.busyMilliseconds, queues.spanMilliseconds));
            Log(Channel::Core, Level::Info,
                "{}: 単位あたりのシミュの GPU 時間 描画と重ならない投入 {:.4f} ms({} 回・{} 単位)  重なった投入 {:.4f} "
                "ms"
                "({} 回・{} 単位)  伸び ×{:.2f}(重なった投入の単位の時間は重さではない。T-1644)",
                label, alone, queues.aloneSubmissions, queues.aloneUnits, overlapped, queues.overlappedSubmissions,
                queues.overlappedUnits, alone > 0.0 && overlapped > 0.0 ? overlapped / alone : 0.0);
            Log(Channel::Core, Level::Info,
                "{}: シミュの予算{}: 今 {:.3f} ms = 1 フレーム − 描画 {:.3f} − 余裕 + 描画の陰で進む分 {:.3f} ms  "
                "単独の時間を測るため描画と重ねなかった投入 {} 回(T-1644)",
                label,
                m_options.simBudgetStretched ? "(前の読み方 = --sim-budget-stretched)"
                : m_options.simFirst         ? "(シミュを先に投げる = --sim-first)"
                                             : "",
                m_scheduler.BudgetMilliseconds(), m_scheduler.RenderMilliseconds(),
                m_scheduler.OverlapCreditMilliseconds(), stats.aloneProbes);
        }

        // --- 入力 → コマンド ---

        // 窓の入力: カメラと表示は再生中も動かせる。つつき(左クリックが断面に当たったセル)と自動のクリックはコマンドに
        void FrameLoop::QueueClicks() {
            std::vector<InputEvent> events = m_window->TakeInputEvents();
            FilterEditorInput(events);
            if (m_options.autoTrace && m_frameNumber == AUTO_TRACE_FRAME)
                events.push_back({.kind = InputKind::KeyDown, .key = 'T'});  // 人がいない確認で T の流れを通す

            UpdateSurfacePicker();
            std::vector<render::CellCoordinate> cells = m_viewController.HandleInput(events, m_swapChain.Width(),
                                                                                     m_swapChain.Height());
            const render::PointerDrag drag = m_viewController.TakeDrag();  // 筆で塗る(T-0245)

            // トレースは世界に入らない(View)ので、再生中も使える
            if (m_viewController.TakeTraceRequest())
                RequestTrace();

            // 再生中は窓の操作を世界に入れない(世界は再生ファイルのコマンドだけで進む)
            if (!m_replay.empty())
                return;

            // 筆を持っている間は、左ボタンを押した・ドラッグしたセルを「置く」コマンドに(T-0222・T-0245。自動のクリックはつつきのまま)
            const size_t waitingCommands = (sim::PROBE_COMMAND_QUEUE_CAPACITY - m_world->FreeCommandSlots()) +
                                           m_pendingCommands.size();
            if (m_editor && m_editor->Brush().Holding()) {
                rng::move(m_editor->Brush().Paint(cells, drag.cells, drag.released, waitingCommands, m_nextSequence),
                          std::back_inserter(m_pendingCommands));
                cells.clear();
            }

            if (m_options.autoPlace && m_editor)
                rng::move(
                    m_editor->Brush().TakeAutoCommands(m_frameNumber, waitingCommands, m_latestSurface, m_nextSequence),
                    std::back_inserter(m_pendingCommands));

            if (m_options.autoPlay && m_editor)
                UpdateAutoPlay();

            if (m_editor && m_editor->Brush().TakeUndoRequest())
                UndoBrushStroke();

            if (m_editor && m_editor->Brush().TakeRedoRequest())
                RedoBrushStroke();

            const bool autoClick = m_options.autoClick && m_frameNumber % AUTO_CLICK_INTERVAL_FRAMES == 0;
            const bool autoIgnite = m_options.autoIgnite && m_frameNumber == 0;  // 下の最初の 1 回と同じ場所
            if (autoClick || autoIgnite)
                AddAutoClick(cells);

            QueuePushes();

            const auto now = Clock::now();
            for (const render::CellCoordinate& cell : cells) {
                m_pendingCommands.push_back(sim::MakeWorldPokeCommand(
                    0, m_nextSequence++, m_world->ViewVolume().CellCenter(cell.x, cell.y, cell.z)));
                m_clicks.push_back({.cell = cell, .time = now});
                m_lastPokedCell = cell;
            }
        }

        // 人がいない確認のクリック(--auto-click・--auto-ignite)。最初の 1 回は木箱の壁(世界の mm。T-0089・T-1501)に火をつけ、
        // 後は見る体積の z の真ん中の面の決まった場所を順に押す(表示やカメラに依らない。見る体積の大きさの割合なので、どの見る体積でも中)
        void FrameLoop::AddAutoClick(std::vector<render::CellCoordinate>& cells) const {
            const sim::WorldViewVolume volume = m_world->ViewVolume();
            const uint32_t cellsPerSide = volume.cellsPerSide;
            const auto step = static_cast<uint32_t>(m_frameNumber / AUTO_CLICK_INTERVAL_FRAMES);
            if (step != 0) {
                const uint32_t u = (step * 37 % 16 + 1) * cellsPerSide / 18;
                const uint32_t v = (step * 11 % 16 + 1) * cellsPerSide / 18;
                cells.push_back(render::CellOnSlice(2, cellsPerSide / 2, u, v));
                return;
            }

            const auto cell = volume.CellOf(AUTO_IGNITE_POINT);
            if (!cell) {
                Log(Channel::Sim, Level::Error, "--auto-ignite: 木箱の壁 ({}, {}, {}) mm が見る体積の外",
                    AUTO_IGNITE_POINT.x, AUTO_IGNITE_POINT.y, AUTO_IGNITE_POINT.z);
                return;
            }

            cells.push_back({.x = (*cell)[0], .y = (*cell)[1], .z = (*cell)[2]});
        }

        // Shift + 左クリックの光線(と --auto-push)を押すコマンドに(T-0098)。光線は見る体積のセルの座標なので、見る体積の原点と
        // セルの大きさで世界の mm → 物理の座標(2^-20 m。世界の座標と原点・向きが同じ)へ直す(R-4b。前は仮の世界の 1 セル = 2^19 の固定。T-0619)。
        // どの物に当たるかは GPU が決める(CPU は物の場所を知らない。D-107)
        void FrameLoop::QueuePushes() {
            std::vector<render::CameraRay> rays = m_viewController.TakePushRays();
            const sim::WorldViewVolume volume = m_world->ViewVolume();
            const auto cellMm = static_cast<double>(volume.cellSizeMm);
            if (m_options.autoPush && m_frameNumber == AUTO_PUSH_FRAME) {
                // 世界の mm → 見る体積のセルの座標(下で mm へ戻す。仮の世界では前の (20, 11, 0) と同じ値)
                const auto toCells = [&](int64_t pointMm, int64_t originMm) {
                    return static_cast<float>(static_cast<double>(pointMm - originMm) / cellMm);
                };
                rays.push_back({.origin = {toCells(AUTO_PUSH_ORIGIN.x, volume.originMm.x),
                                           toCells(AUTO_PUSH_ORIGIN.y, volume.originMm.y),
                                           toCells(AUTO_PUSH_ORIGIN.z, volume.originMm.z)},
                                .direction = {0.0f, 0.0f, 1.0f}});
            }

            for (const render::CameraRay& ray : rays) {
                const float length = std::sqrt((ray.direction.x * ray.direction.x) +
                                               (ray.direction.y * ray.direction.y) +
                                               (ray.direction.z * ray.direction.z));
                if (length <= 0.0f)
                    continue;

                constexpr auto DIRECTION_ONE = static_cast<double>(1u << 30);
                const std::array<int64_t, 3> origin = {PhysicsUnitsOf(volume.originMm.x, ray.origin.x, cellMm),
                                                       PhysicsUnitsOf(volume.originMm.y, ray.origin.y, cellMm),
                                                       PhysicsUnitsOf(volume.originMm.z, ray.origin.z, cellMm)};
                const std::array<int32_t, 3> direction = {
                    static_cast<int32_t>(std::lround(ray.direction.x / length * DIRECTION_ONE)),
                    static_cast<int32_t>(std::lround(ray.direction.y / length * DIRECTION_ONE)),
                    static_cast<int32_t>(std::lround(ray.direction.z / length * DIRECTION_ONE))};

                m_pendingCommands.push_back(
                    sim::MakePushCommand(0, m_nextSequence++, origin, direction, PUSH_IMPULSE_MILLINEWTON_SECONDS));
            }
        }

        // このフレームに GPU のキューへ足すコマンド(クリックか再生ファイルから)。記録するならここで控える。
        // 適用する刻みは「まだ記録していない最初の適用の単位の刻み」以上(06 §3)。コマンドはそこまで GPU のキューで待つので、
        // このフレームに適用の単位が無くてもよい。キューの空きを超える分は次のフレームへ
        std::vector<sim::Command> FrameLoop::TakeCommands(SimCursor start) {
            const uint64_t applyTick = m_world->NextApplyTick(start.tick, start.unit);
            const uint32_t limit = std::min(m_world->FreeCommandSlots(), sim::PROBE_MAX_COMMANDS);

            // このフレームの単位が記録する最後の適用の次の刻み(巻き戻した後のコマンドは、ここより前の分だけ足す)
            const uint64_t endApplyTick = m_world->NextApplyTick(m_scheduler.Cursor().tick, m_scheduler.Cursor().unit);
            std::vector<sim::Command> commands = m_replay.empty()
                                                     ? TakeLiveCommands(applyTick, endApplyTick, limit)
                                                     : m_replay.front().TakeCommands(applyTick, limit, endApplyTick);

            TakeTableSwaps(start, limit, commands);
            for (const sim::Command& command : commands) {
                if (command.type == sim::WORLD_COMMAND_TYPE_TABLE)
                    m_lastTableSwapTick = std::max(m_lastTableSwapTick.value_or(0), command.targetTick);
            }

            // 今の流れの控え(巻き戻すと足し直す)。差し替えの印も入れる(戻した後にまた当てる。T-0548・ADR-0246)
            if (m_replay.empty())
                m_commandHistory.insert(m_commandHistory.end(), commands.begin(), commands.end());

            if (!m_options.recordPath.empty())
                m_recorder.AddCommands(commands);

            if (m_physicsCheck) {
                rng::copy_if(commands, std::back_inserter(m_physicsCheckPushes),
                             [](const sim::Command& command) { return command.type == sim::WORLD_COMMAND_TYPE_PUSH; });
            }

            return commands;
        }

        // 反応表の差し替え(T-0139・ADR-0047): 読み直した表を、このフレームの最初の適用の単位の刻みへ(印のコマンドを足すので
        // 記録にも残る)。再生は印の版の表を探す。当てる差し替えは m_frameTableSwaps(SubmitSim が RecordFrame に渡す)
        void FrameLoop::TakeTableSwaps(SimCursor start, uint32_t limit, std::vector<sim::Command>& commands) {
            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            const uint64_t firstUnit = (start.tick * unitsPerTick) + start.unit;
            const uint64_t endUnit = (m_scheduler.Cursor().tick * unitsPerTick) + m_scheduler.Cursor().unit;
            // 生の操作で待っている表は、前のフレームまでに足した置くコマンド(前の表の ID のまま GPU のキューにある)が全部当たった
            // 後の刻みにだけ当てる(このフレームのコマンドは RemapLivePlaceCommands が付け替える。T-0266)。
            // 編集の状態では新しい印を作らない(ApplyEditTable が編集の境界の印にする。T-0548)
            const bool clearOfQueuedPlaces = m_world->NextApplyTick(start.tick, start.unit) >= m_queuedPlaceTickEnd;
            const bool canAdd = commands.size() < limit && clearOfQueuedPlaces && !m_timeControl.Editing();
            auto swaps = m_tableReload.TakeSwaps(firstUnit, static_cast<uint32_t>(endUnit - firstUnit), unitsPerTick,
                                                 !m_replay.empty(), canAdd, m_nextSequence, commands);
            if (!swaps) {
                Log(Channel::Sim, Level::Error, "{}", swaps.error());
                m_tableSwapFailed = true;
                m_frameTableSwaps.clear();
                return;
            }

            m_frameTableSwaps = std::move(*swaps);
            if (m_replay.empty()) {
                RemapLivePlaceCommands(commands);
                NoteQueuedPlaces(commands);
            }

            if (m_physicsCheck)
                NotePhysicsCheckGravity();
        }

        // --check-physics: 差し替えで表の重力が変わる刻みを控える(CPU の物理もその刻みの Step から新しい重力。GPU は
        // ProbeSim::ApplyEnvironment が同じ決まりで替える。T-0444)
        void FrameLoop::NotePhysicsCheckGravity() {
            std::vector<sim::WorldTableSwap> swaps = m_frameTableSwaps;
            rng::sort(swaps, {}, &sim::WorldTableSwap::tick);
            for (const sim::WorldTableSwap& swap : swaps) {
                if (swap.table == nullptr || swap.table->environment == m_physicsCheckEnvironment)
                    continue;

                if (swap.table->environment.gravityMicrometersPerSecond2 !=
                    m_physicsCheckEnvironment.gravityMicrometersPerSecond2)
                    m_physicsCheckGravity.emplace_back(swap.tick, sim::PhysicsGravityFor(swap.table->environment));

                m_physicsCheckEnvironment = swap.table->environment;
            }
        }

        // 物質の一覧が変わる差し替え(T-0242・ADR-0065): このフレームに新しく作った差し替えの印(足し直した印は、控えのコマンドが
        // もう付け替えてあるので除く。T-0548)の刻み以降に当たる置くコマンド(物質 ID を持つ)を、名前で新しい表の ID にする
        // (世界は差し替えの刻みの始めにセルを付け替えてからコマンドを当てる)。記録はこの後なので、再生ファイルには付け替えた後の
        // コマンドが残る(再生では付け替えない)
        void FrameLoop::RemapLivePlaceCommands(std::vector<sim::Command>& commands) {
            const std::optional<TableHotReload::NewSwap>& swap = m_tableReload.LastNewSwap();
            if (!swap)
                return;

            // このフレームのコマンドと、巻き戻しで足し直す控え(まだ足していない分・足した履歴の差し替えの刻み以降)も新しい ID に
            RemapCommandsFrom(swap->tick, swap->fromVersion, swap->toVersion, commands);
        }

        // 刻み tick 以降に当たる置くコマンド(commands・足し直す列・送った履歴)を、表 from の ID から表 to の ID へ。
        // extra には刻みを問わず付け替える列も渡せる(まだ刻みの決まっていない待っているコマンド)
        void FrameLoop::RemapCommandsFrom(uint64_t tick, uint64_t fromVersion, uint64_t toVersion,
                                          std::vector<sim::Command>& commands, std::vector<sim::Command>* extra) {
            const auto from = m_tableReload.Find(fromVersion);
            const auto to = m_tableReload.Find(toVersion);
            if (from == nullptr || to == nullptr || fromVersion == toVersion)
                return;

            const auto remap = sim::BuildSpeciesRemap(from->table, to->table);
            if (!remap || remap->identity)
                return;

            const auto remapFrom = [&](sim::Command& command) {
                if (command.targetTick >= tick)
                    command = sim::RemapWorldPlaceCommand(command, *remap);
            };
            rng::for_each(commands, remapFrom);
            rng::for_each(m_rewindFeed, remapFrom);
            rng::for_each(m_commandHistory, remapFrom);
            if (extra != nullptr)
                rng::for_each(*extra,
                              [&](sim::Command& command) { command = sim::RemapWorldPlaceCommand(command, *remap); });
        }

        // GPU のキューへ足した生の置くコマンドの最後の刻みを覚える(TakeTableSwaps が差し替えをそれより後へ回す。T-0266)
        void FrameLoop::NoteQueuedPlaces(std::span<const sim::Command> commands) {
            for (const sim::Command& command : commands) {
                if (command.type == sim::WORLD_COMMAND_TYPE_PLACE_AT)
                    m_queuedPlaceTickEnd = std::max(m_queuedPlaceTickEnd, command.targetTick + 1);
            }
        }

        std::vector<sim::Command> FrameLoop::TakeClickCommands(uint64_t applyTick, uint32_t limit) {
            const size_t count = std::min<size_t>(m_pendingCommands.size(), limit);
            std::vector<sim::Command> commands(m_pendingCommands.begin(),
                                               m_pendingCommands.begin() + static_cast<std::ptrdiff_t>(count));
            m_pendingCommands.erase(m_pendingCommands.begin(),
                                    m_pendingCommands.begin() + static_cast<std::ptrdiff_t>(count));

            for (sim::Command& command : commands) {
                command.targetTick = applyTick;
                const std::optional<sim::WorldPointMm> point = sim::DecodeWorldPoke(command);
                if (!point)
                    continue;  // クリックから戻るまでの時間を測るのはつつきだけ

                const std::optional<std::array<uint32_t, 3>> poked = m_world->ViewVolume().CellOf(*point);
                if (!poked)
                    continue;

                const render::CellCoordinate cell{.x = (*poked)[0], .y = (*poked)[1], .z = (*poked)[2]};
                const auto click = rng::find_if(m_clicks, [&](const PendingClick& pending) {
                    return pending.tick == UINT64_MAX && pending.cell == cell;
                });

                if (click != m_clicks.end())
                    click->tick = applyTick;
            }

            return commands;
        }

        // --- 投げる ---

        // 予算ぶんの単位を記録して compute キューへ(ADR-0011)。記録に失敗したら false(直せない誤り)
        bool FrameLoop::SubmitSim() {
            const auto slot = static_cast<uint32_t>(m_simSubmissionCount % m_simSlotCount);
            SimSubmission& submission = m_simSubmissions[slot];
            if (!submission.read) {  // その枠のリストがまだ GPU にある(読めていない)
                ++m_interval.skippedSubmissions;

                return true;
            }

            // 巻き戻し(T-0143): GPU を待って読み戻しを全部読んでから、カーソルを保存点の刻みへ戻す。このフレームの先頭で世界を戻す
            const uint32_t restoreFrom = m_rewindRequest != UINT64_MAX ? PrepareRewind() : sim::WORLD_NO_SAVE_POINT;
            const bool restoring = restoreFrom != sim::WORLD_NO_SAVE_POINT;

            // 刻み 0 の保存点(T-0411): 保存点を使うなら、最初のリストは世界の初期化だけにする(単位もコマンドも足さない)。
            // 初期化と同じリストでは写せない(写すのはリストの先頭で、バッファが COMMON の時。ProbeSim::RecordSave)ので、
            // 次のリストの先頭で S(0) を写す。いつ投げるかだけが変わり、世界の結果は変わらない
            const SimCursor start = m_scheduler.Cursor();
            // 編集の状態の起動(T-0497)も、最初のリストで初期化して S(0) を見せる(単位は無い)
            const bool initializeOnly = m_simSubmissionCount == 0 && start == SimCursor{} &&
                                        (m_savePointCount > 0 || m_timeControl.Editing());
            UpdateEditHold();  // 編集の状態: 時間を進めずに置く(戻した後のカーソルで決める。T-0509)
            // 時間が流れている間だけ、静かなフレームに先に進める(T-1575・D-745。いつ投げるかだけ = 世界の結果は変えない)
            m_scheduler.SetLeadTicks(TimeFlows() ? m_options.simLeadTicks : 0);
            const uint32_t unitCount = initializeOnly ? 0 : m_scheduler.TakeUnits();
            // プレイを始めた刻み(T-0497): プレイを押した後、最初に単位を投げる刻みの境界。その状態をプレイを始めた保存点へ写す
            // (SaveSlotFor)。やめると、ここへ戻る
            if (m_playStartPending && unitCount > 0 && start.unit == 0 && !restoring && !initializeOnly) {
                m_playStartPending = false;
                m_playStartTick = start.tick;
                Log(Channel::Sim, Level::Info, "プレイ: 刻み {} から(やめるとこの刻みの状態へ戻る)", start.tick);
            }

            // 止まる刻みに着いたのに、その状態をまだ抽出していない(最後のリストが抽出を飛ばした)か、
            // 止めたまま戻した状態をまだ見せていないなら、抽出だけのリストを投げる
            const bool extractOnly = unitCount == 0 && (NeedsStopExtraction() || m_extractAfterRewind);
            if (unitCount == 0 && !extractOnly && !restoring && !initializeOnly)
                return true;

            const uint64_t extraction = m_lastExtraction + 1;
            const bool extract = m_completedExtraction.number + EXTRACTIONS_IN_FLIGHT >=
                                 extraction;  // 抽出の 7 組の約束
            if (extractOnly && !extract && !restoring)
                return true;  // 描画が抽出を読み終えるのを待つ(次のフレームでもう一度)

            if (!extract)
                ++m_interval.skippedExtractions;

            const std::vector<sim::Command> commands = initializeOnly ? std::vector<sim::Command>()
                                                                      : TakeCommands(start);
            if (m_tableSwapFailed)
                return false;

            if (!initializeOnly)
                StartRequestedTrace(start);
            // 抽出は S(終わった後のカーソルの刻み)。刻みの途中で終わったら、その刻みの始めの状態(ProbeSim::RecordFrame)
            const uint64_t extractionTick = m_scheduler.Cursor().tick;
            // 1 フレームで 2 ティック以上進んだら、その前の境界 S(E − 1) も先に抽出する(番号 extraction。T-1593・ADR-0623)
            const bool extractPrevious = extract &&
                                         WantsPreviousExtraction(start, extractionTick, restoring, extraction);
            const uint64_t mainExtraction = extractPrevious ? extraction + 1 : extraction;
            const auto previousTarget = static_cast<uint32_t>(extraction % VIEW_TARGET_COUNT);
            const auto extractionTarget = static_cast<uint32_t>(mainExtraction % VIEW_TARGET_COUNT);

            // 物の印は筆が「面に沿って」の時と --auto-place の時だけ読み戻す(T-0332。View)
            const bool brushOnSurface = m_editor && m_editor->Brush().Holding() && m_editor->Brush().OnSurface();
            m_surface.SetEnabled(brushOnSurface || (m_editor && m_options.autoPlace));
            // 物の印は世界が見る体積の区画へ書き、口のフックで読み戻す(T-1441。区画を持たない世界では Enabled() が偽)
            const bool solidMark = extract && m_surface.Enabled();
            std::function<void(ID3D12GraphicsCommandList10*, const sim::WorldExtractContext&)> afterExtract;
            if (solidMark) {
                afterExtract = [this](ID3D12GraphicsCommandList10* simList, const sim::WorldExtractContext& context) {
                    m_surface.RecordCopy(simList, context.view, context.slot, context.tick);
                };
            }

            ID3D12CommandList* list = m_world->RecordFrame(slot, {.firstTick = start.tick,
                                                                  .firstUnit = start.unit,
                                                                  .unitCount = unitCount,
                                                                  .extract = extract,
                                                                  .extractionTarget = extractionTarget,
                                                                  .writeSolidMark = solidMark,
                                                                  .extractPrevious = extractPrevious,
                                                                  .previousExtractionTarget = previousTarget,
                                                                  .commands = commands,
                                                                  .afterExtract = std::move(afterExtract),
                                                                  .saveTo = SaveSlotFor(start, unitCount, restoreFrom),
                                                                  .restoreFrom = restoreFrom,
                                                                  .tableSwaps = m_frameTableSwaps});

            if (list == nullptr)
                return false;

            m_frameTableSwaps.clear();  // 保存点は捨てない(その境界の表も持つ。T-0548・ADR-0246)

            if (extractPrevious) {
                m_compute.GpuWait(m_direct, m_lastRenderReading[previousTarget]);
                m_targetExtraction[previousTarget] = extraction;
                m_targetTick[previousTarget] = extractionTick - 1;
                ++m_interval.previousExtractions;
            }

            if (extract) {
                // 抽出の組を描画が読み終えるまで、GPU の上で待ってから走る
                m_compute.GpuWait(m_direct, m_lastRenderReading[extractionTarget]);
                m_lastExtraction = mainExtraction;
                m_lastExtractionTick = extractionTick;
                m_targetExtraction[extractionTarget] = mainExtraction;
                m_targetTick[extractionTarget] = extractionTick;
                if (restoring)
                    m_extractionEpoch = extraction;  // 戻した流れの組だけを補間に使う(前の境界の組も含む)
                m_extractAfterRewind = false;        // 戻した後の流れの状態を見せた
            } else if (m_timeControl.Editing() && unitCount > 0) {
                m_extractAfterRewind =
                    true;  // 編集の状態で置いたものを当てた状態を、まだ見せていない(T-0509。刻みの番号は同じ)
            }

            // --sim-on-direct(T-1643・ADR-0645): 重ねない形 = シミュは前に投げた描画が GPU で終わってから走る(描画の側も同じく待つ)。
            // 単独の時間を測る投入(T-1644)も、このフレームの描画(先に投げた)が終わってから走る。
            // いつ走るかだけが変わり、世界の結果は変わらない(D-709。window_newworld_sim_on_direct が再生のハッシュで確かめる)
            const bool aloneProbe = WantsAloneProbe(start, unitCount);
            if (m_options.simOnDirect || aloneProbe)
                m_compute.GpuWait(m_direct, m_direct.LastSubmitted());

            if (aloneProbe) {
                m_lastAloneProbeFrame = m_frameNumber;
                ++m_interval.aloneProbes;
            }

            submission = {.fence = m_compute.Submit(list),
                          .extraction = extract ? mainExtraction : 0,
                          .extractionTick = extractionTick,
                          .read = false,
                          .aloneProbe = aloneProbe};
            ++m_simSubmissionCount;
            ++m_interval.simSubmissions;
            m_interval.units += unitCount;

            return true;
        }

        void FrameLoop::SubmitRender() {
            const uint32_t index = m_swapChain.CurrentIndex();
            CollectFrameSlot(index);
            FrameSlot& slot = m_frames[index];

            // 見せる抽出: CPU から見て終わっている組から、表示する時刻を挟む 2 組(シミュを待たない。抽出の 7 組の約束。ファイルの先頭)
            const ViewBlend blend = ChooseViewBlend();
            CountViewBlend(blend);
            const uint64_t tableVersion = m_tableReload.AppliedVersion();
            if (m_viewController.SpeciesScalesVersion() != tableVersion) {
                if (const auto loaded = m_tableReload.Find(tableVersion); loaded != nullptr)
                    m_viewController.UseSpeciesScales(tableVersion, SpeciesScales(loaded->table));
            }

            render::DebugViewConstants constants = m_viewController.Constants(blend.current, m_swapChain.Width(),
                                                                              m_swapChain.Height());
            SetViewVolume(constants, m_world->ViewVolume());
            constants.previousExtractionIndex = blend.previous;
            constants.previousWeight = blend.previousWeight;
            ApplyRenderQuality(constants, slot);
            *slot.mappedConstants = constants;
            m_direct.GpuWait(m_compute, m_completedExtraction.fence);
            if (m_options.simOnDirect)  // 重ねない形: 描画は前に投げたシミュが終わってから(SubmitSim)
                m_direct.GpuWait(m_compute, m_compute.LastSubmitted());
            slot.renderFence = m_direct.Submit(RenderListFor(slot, m_quality.Current().resolutionPercent));
            m_lastRenderReading[blend.current] = slot.renderFence;
            m_lastRenderReading[blend.previous] = slot.renderFence;
        }

        // 前のティックの境界 S(E − 1) も抽出するか(T-1593・ADR-0623。E = 単位の後ろのカーソルの刻み)。補間する時(時間が流れている)だけ・
        // 作れる世界だけ・このフレームの単位が境界 (E − 1, 0) を通る・その刻みをまだ抽出していない(戻した後は前の流れの組を使わない)・
        // 抽出の 7 組の約束に 2 つ入る(番号 extraction と extraction + 1)
        bool FrameLoop::WantsPreviousExtraction(SimCursor start, uint64_t endTick, bool restoring,
                                                uint64_t extraction) {
            if (!m_world->ExtractsPreviousTick() || !TimeFlows() || endTick == 0)
                return false;

            const uint64_t previousTick = endTick - 1;
            const bool passes = start.tick < previousTick || (start.tick == previousTick && start.unit == 0);
            if (!passes)
                return false;

            const bool alreadyShown = !restoring && m_lastExtractionTick == previousTick;
            if (alreadyShown)
                return false;

            if (m_completedExtraction.number + EXTRACTIONS_IN_FLIGHT < extraction + 1) {
                ++m_interval.skippedPreviousExtractions;  // 7 組の約束で入らない(最後の境界だけ抽出する)
                return false;
            }

            return true;
        }

        // 描画の質の段を定数へ(T-1576)。試験用の負荷(--render-load)は最初の --render-load-frames フレームだけ(0 = ずっと)
        void FrameLoop::ApplyRenderQuality(render::DebugViewConstants& constants, FrameSlot& slot) {
            const RenderQualityLevel& level = m_quality.Current();
            constants.marchStride = level.marchStride;
            // 解像度を下げる段は、小さい的の大きさで光線を作る(RecordRenderList の的と同じ ScaledPixels。T-1599)
            constants.width = render::ScaledPixels(constants.width, level.resolutionPercent);
            constants.height = render::ScaledPixels(constants.height, level.resolutionPercent);
            const bool loaded = m_options.renderLoadFrames == 0 || m_frameNumber < m_options.renderLoadFrames;
            constants.renderLoadIterations = loaded ? m_options.renderLoad : 0;
            slot.qualityLevel = m_quality.Level();
            m_interval.qualityMaxLevel = std::max(m_interval.qualityMaxLevel, m_quality.Level());
            if (m_quality.Level() > 0)
                ++m_interval.qualityReducedFrames;
        }

        // 段の解像度で記録したリスト(無ければ先頭 = いちばん小さい解像度。段の一覧から作ったので必ずある)
        ID3D12GraphicsCommandList10* FrameLoop::RenderListFor(const FrameSlot& slot, uint32_t resolutionPercent) {
            const auto found = std::ranges::find(slot.lists, std::clamp(resolutionPercent, 1u, 100u),
                                                 &RenderList::resolutionPercent);

            return (found != slot.lists.end() ? *found : slot.lists.front()).list.Get();
        }

        // シミュが絵の 1 フレームに要る GPU の時間(1 ティックの単独の時間の平均 × 1 フレームのティックの数 = 60 ÷ 目標 fps。
        // 描画の質の段の判断。T-1576)から、描画の陰で進む分を引く(SimScheduler の予算と同じ読み方。T-1644・ADR-0651)
        double FrameLoop::SimDemandMilliseconds() const {
            const double demand = m_scheduler.TickMilliseconds() * 60.0 / static_cast<double>(m_options.targetFps);

            return std::max(demand - m_scheduler.OverlapCreditMilliseconds(), 0.0);
        }

        // 時間が流れている(止めていない・編集の状態でない・流し直しでも止まる場所でもない)。この間だけシミュを先に進め、描画は補間する
        bool FrameLoop::TimeFlows() const {
            return !m_timeControl.Paused() && !m_timeControl.Editing() && m_worldSpeed > 0.0 &&
                   !m_scheduler.ReachedStopTick() && !m_scheduler.CatchingUp() && !m_scheduler.Hold();
        }

        // 描画が読む 2 組(T-1575・ADR-0621): 終わっている組(今の流れの、書いていない組)のうち、表示する時刻 d(現実の時間のティック − 1)
        // 以下で一番新しい組 A と、d より後で一番古い組 B を混ぜる(重み = (B − d) ÷ (B − A)。抽出を飛ばしたフレームがあれば B − A > 1)。
        // 時間が止まっている・挟めない時は 1 組だけ(A が無ければ B・B が無ければ最新)。同じ刻みの組が 2 つあれば新しい番号(置いた後の状態)
        ViewBlend FrameLoop::ChooseViewBlend() const {
            const auto newest = static_cast<uint32_t>(m_completedExtraction.number % VIEW_TARGET_COUNT);
            const ViewBlend latest{
                .current = newest, .previous = newest, .shownTick = static_cast<double>(m_completedExtraction.tick)};
            if (m_completedExtraction.number == 0 || !TimeFlows())
                return latest;

            const double display = m_scheduler.RealTimeTick() - DISPLAY_DELAY_TICKS;
            std::optional<uint32_t> below;
            std::optional<uint32_t> above;
            const auto newer = [&](uint32_t target, std::optional<uint32_t> other, bool older) {
                if (!other)
                    return true;

                if (m_targetTick[target] != m_targetTick[*other])
                    return older ? m_targetTick[target] < m_targetTick[*other]
                                 : m_targetTick[target] > m_targetTick[*other];

                return m_targetExtraction[target] > m_targetExtraction[*other];
            };

            for (uint32_t target = 0; target < VIEW_TARGET_COUNT; ++target) {
                const uint64_t number = m_targetExtraction[target];
                if (number == 0 || number < m_extractionEpoch || number > m_completedExtraction.number)
                    continue;  // まだ無い・戻す前の流れ・書いている

                const bool atOrBelow = static_cast<double>(m_targetTick[target]) <= display;
                std::optional<uint32_t>& side = atOrBelow ? below : above;
                if (newer(target, side, !atOrBelow))
                    side = target;
            }

            if (!above) {
                ViewBlend behind = latest;  // 表示する時刻が最新の組を越えた(シミュが遅れた): 最新を見せる
                behind.behind = true;

                return behind;
            }

            if (!below) {
                return {.current = *above, .previous = *above, .shownTick = static_cast<double>(m_targetTick[*above])};
            }

            const auto belowTick = static_cast<double>(m_targetTick[*below]);
            const auto aboveTick = static_cast<double>(m_targetTick[*above]);

            return {.current = *above,
                    .previous = *below,
                    .previousWeight = static_cast<float>((aboveTick - display) / (aboveTick - belowTick)),
                    .shownTick = display,
                    .blended = true};
        }

        // フレームの間隔(前の Present の終わりから今の Present の終わりまで)が 60 fps の 1 フレームの 1.25 倍(20.8 ms)を超えたかを
        // 数える(T-1593・D-745)。1.25 倍 = 垂直同期の揺れ(16.7 ms の前後)を数えず、1 フレーム落としたもの(33 ms)は数える
        void FrameLoop::CountFrameInterval(Clock::time_point presentEnd) {
            constexpr double SLOW_FRAME_MILLISECONDS = 1000.0 / 60.0 * 1.25;
            if (m_lastPresentEnd) {
                const double interval = Milliseconds(presentEnd - *m_lastPresentEnd);
                m_interval.frameIntervalMaxMilliseconds = std::max(m_interval.frameIntervalMaxMilliseconds, interval);
                if (interval > SLOW_FRAME_MILLISECONDS)
                    ++m_interval.slowFrames;
            }

            m_lastPresentEnd = presentEnd;
        }

        // 先に進めた分と入力の遅れを数える(時間が流れているフレームだけ。終わりの要約と 1 秒ごとのログ。T-1575)
        void FrameLoop::CountViewBlend(const ViewBlend& blend) {
            if (!TimeFlows() || m_completedExtraction.number == 0)
                return;

            const SimCursor cursor = m_scheduler.Cursor();
            const double applyTick = static_cast<double>(m_world->NextApplyTick(cursor.tick, cursor.unit));
            const double delay = std::max(applyTick - blend.shownTick, 0.0);
            const double ahead = m_scheduler.AheadTicks();
            ++m_interval.flowingFrames;
            m_interval.aheadTicks += ahead;
            m_interval.aheadMaxTicks = std::max(m_interval.aheadMaxTicks, ahead);
            m_interval.inputDelayTicks += delay;
            m_interval.inputDelayMaxTicks = std::max(m_interval.inputDelayMaxTicks, delay);
            if (blend.blended)
                ++m_interval.blendedFrames;

            if (blend.behind)
                ++m_interval.behindFrames;
        }

        // 止まる刻み(--screenshot-tick)に着いたが、その状態 S(刻み) をまだ抽出していない
        bool FrameLoop::NeedsStopExtraction() const {
            return m_options.screenshotTick && m_scheduler.ReachedStopTick() &&
                   m_lastExtractionTick != m_scheduler.Cursor().tick;
        }

        // このフレームを写すか。--screenshot-tick なら、止まる刻みの状態 S(刻み) をこのフレームの描画が見せている時(T-0025)。
        // そうでなければ最後のフレーム(--frames。シミュの進み方は実行ごとに違うので、写る刻みは決まらない)
        bool FrameLoop::WantsScreenshot() const {
            if (m_options.screenshotPath.empty() || !m_screenshot.empty())
                return false;

            if (!m_options.screenshotTick)
                return m_frameNumber + 1 == m_options.frameLimit;

            return m_scheduler.ReachedStopTick() && m_completedExtraction.number > 0 &&
                   m_completedExtraction.tick == *m_options.screenshotTick;
        }

        // --screenshot: 写すフレームの描画の後・Present の前に、バックバッファを読み戻しへ写す
        bool FrameLoop::SubmitScreenshot() {
            if (!WantsScreenshot())
                return true;

            ID3D12Resource* backBuffer = m_swapChain.BackBuffer(m_swapChain.CurrentIndex());
            auto capture = render::ScreenshotCapture::Create(m_device.Get(), backBuffer);
            if (!capture) {
                Log(Channel::Render, Level::Error, "画像を写せない: {}", capture.error());
                return false;
            }

            m_screenshot.push_back(std::move(*capture));
            ID3D12CommandList* list = m_screenshot.front().Record(backBuffer);
            if (list == nullptr)
                return false;

            m_direct.Submit(list);

            return true;
        }

        // 写した画像をファイルへ(GPU を待った後)。写していなければ何もしない
        bool FrameLoop::WriteScreenshot() {
            if (m_screenshot.empty())
                return true;

            const auto written = m_screenshot.front().WriteBmp(m_options.screenshotPath);
            if (!written) {
                Log(Channel::Render, Level::Error, "画像を書けない: {}", written.error());
                return false;
            }

            Log(Channel::Render, Level::Info, "画像: {}{}", ToUtf8(m_options.screenshotPath.wstring()),
                m_options.screenshotTick ? std::format("(S({}))", *m_options.screenshotTick) : "");

            return true;
        }

        bool FrameLoop::IsDeviceLost() const {
            return m_direct.IsDeviceLost() || m_compute.IsDeviceLost() ||
                   FAILED(m_device.Get()->GetDeviceRemovedReason());
        }

        // --- エディタと時間の操作(T-0023)---

        bool FrameLoop::CreateEditor() {
            if (m_options.autoReload && !CreateAutoReload())
                return false;

            if (!m_options.editor)
                return true;

            auto overlay = editor::EditorOverlay::Create(*m_window, m_device.Get(), m_direct, gpu::SwapChain::FORMAT,
                                                         FRAME_SLOT_COUNT);
            if (!overlay) {
                Log(Channel::Render, Level::Error, "エディタの殻を作れない: {}", overlay.error());
                return false;
            }

            m_editor = std::move(*overlay);
            // 筆は見る体積のセルを世界の mm に直して置く(R-4a)。大きさの上限は仮の世界が断らない値(口にまだ欄が無い。T-1442)
            m_editor->Brush().SetWorldVolume(m_world->ViewVolume(), sim::PROBE_MAX_PLACE_SIZE_MM);
            // 実験室は世界と同じ作り(新しい世界なら GpuWorld の箱の形。R-12・T-1532)
            m_editor->Lab().UseNewWorld(m_options.newWorld);
            if (m_options.autoLab)
                m_editor->Lab().StartAuto();

            if (m_options.autoLabCompare)
                m_editor->Gauge().StartAuto();

            if (m_options.autoPlace)
                m_editor->Brush().StartAuto();

            // 環境ミキサー(T-0452): 起動時に足した一覧(--mix)から始める
            m_editor->Mixer().SetMix(m_options.mix);
            if (m_options.autoMixer) {
                if (!m_options.replayPath.empty()) {
                    Log(Channel::Tool, Level::Error, "--auto-mixer は --replay とは使えない");
                    return false;
                }

                m_editor->Mixer().StartAuto();
            }

            // --auto-rebuild(T-0453): 前半は環境ミキサーが足して作り直しを頼み、後半は作り直した世界で CheckAutoRebuild が確かめる
            if (m_options.autoRebuild) {
                if (!m_options.replayPath.empty()) {
                    Log(Channel::Tool, Level::Error, "--auto-rebuild は --replay とは使えない");
                    return false;
                }

                if (m_rebuilds == 0)
                    m_editor->Mixer().StartAutoRebuild();
            }

            // --auto-table-edit(T-0219): 書き換えるのは --packages で渡した写しだけ
            if (m_options.autoTableEdit) {
                if (!m_options.replayPath.empty() || m_options.packageRoot.empty()) {
                    Log(Channel::Tool, Level::Error,
                        "--auto-table-edit は --editor と --packages <写したフォルダ> と一緒に使う");
                    return false;
                }

                m_editor->ReactionTable().StartAuto();
            }

            // 起動は止まった編集の状態(D-491・T-0497)。再生は記録の流れのままプレイ
            if (m_options.autoPlay && !m_replay.empty()) {
                Log(Channel::Tool, Level::Error, "--auto-play は --replay とは使えない");
                return false;
            }

            // --auto-play-table(T-0548): --packages の写しの表を書き換える
            if (m_options.autoPlayTable) {
                auto edits = MakeSpeciesAndGravityEdit(m_options.packageRoot);
                if (m_options.packageRoot.empty() || !edits) {
                    Log(Channel::Tool, Level::Error, "--auto-play-table: {}",
                        m_options.packageRoot.empty() ? std::string("--packages の写しが要る") : edits.error());
                    return false;
                }

                m_autoPlay.UseTableScript(std::move(*edits));
            }

            if (m_replay.empty()) {
                m_timeControl.StartInEdit();
                Log(Channel::Tool, Level::Info, "エディタ: 編集の状態で始める(プレイ = F5 / Space・やめる = Esc){}",
                    m_options.play ? "。--play: すぐプレイを押す" : "");
            }

            return true;
        }

        // ImGui のパネルの上の入力はカメラとつつきに渡さない。離す・動かすは渡す(パネルの外で始めたドラッグを終わらせるため)
        void FrameLoop::FilterEditorInput(std::vector<InputEvent>& events) const {
            if (!m_editor)
                return;

            const bool pointer = m_editor->WantsPointer();
            const bool keyboard = m_editor->WantsKeyboard();
            std::erase_if(events, [&](const InputEvent& event) {
                if (event.kind == InputKind::KeyDown)
                    return keyboard;

                return pointer && (event.kind == InputKind::ButtonDown || event.kind == InputKind::Wheel);
            });
        }

        // パネルを作り、押された時間の操作を受ける(--auto-time の操作もここで入れる)
        void FrameLoop::BuildEditor() {
            editor::TimeRequest request;
            if (m_editor) {
                // 実験室は世界と同じ表(差し替えたら次の刻みから箱も替える。T-0194・T-0218)
                if (const auto loaded = m_tableReload.Find(m_tableReload.AppliedVersion()); loaded != nullptr) {
                    m_editor->Lab().UseTable(loaded);
                    m_editor->ReactionTable().UseTable(loaded);
                    m_editor->Brush().UseTable(std::shared_ptr<const sim::BakedReactionTable>(loaded, &loaded->table),
                                               loaded->tableVersion);
                    m_editor->Mixer().UseTable(loaded);
                    m_editor->Copy().UseTable(loaded);
                }

                request = m_editor->Build(MakeEditorStatus(), m_timeControl);
                if (const auto mix = m_editor->Mixer().TakeRequest())
                    ApplyMixRequest(*mix);

                if (m_editor->Mixer().TakeRebuild())
                    RequestRebuild();
            }

            // --play: 起動してすぐプレイを押す。--auto-play のプレイ・やめるも同じ道で(T-0497)
            if (m_options.play && m_frameNumber == 0)
                request.play = true;

            request.play = request.play || std::exchange(m_autoPlayRequest.play, false);
            request.stopPlay = request.stopPlay || std::exchange(m_autoPlayRequest.stopPlay, false);
            if (m_options.autoWorldSpeed)
                RunAutoWorldSpeed();

            if (m_options.autoTime) {
                CheckAutoTime();
                const editor::TimeRequest automatic = AutoTimeRequest(m_frameNumber);
                if (automatic.Any())
                    request = automatic;
            }

            if (request.rewindTick != UINT64_MAX)
                RequestRewind(request.rewindTick);

            CheckAutoRewind();
            ApplyTimeRequest(request);
        }

        // 環境ミキサーの依頼: 世界の表の読む元の足すフォルダを替えて読み直す(ほかは今の読む元のまま)。読めたら次の刻みの境界で
        // 当てる(ホットリロードと同じ道。記録には印のコマンドと表の中身が残る)。再生中は替えない
        void FrameLoop::ApplyMixRequest(const editor::MixRequest& request) {
            if (!m_options.replayPath.empty()) {
                m_editor->Mixer().Result(request, false, "再生中は足せない");
                return;
            }

            script::ReactionTableSource source = m_tableReload.Source();
            source.addedPackages = request.folders;
            const bool applied = m_tableReload.ReplaceSource(std::move(source));
            m_editor->Mixer().Result(request, applied, m_tableReload.LastMessage());
        }

        // 環境ミキサーの「世界を作り直す」(T-0453・ADR-0192): 世界が今使っている表で刻み 0 から作り直す
        // (足した一覧を --mix で起動したのと同じ世界)。次のフレームの初めに Run を終える。再生中は作り直さない
        void FrameLoop::RequestRebuild() {
            if (!m_replay.empty()) {
                Log(Channel::Sim, Level::Warning, "再生中は世界を作り直せない(記録の世界を流す)");
                return;
            }

            m_rebuildRequested = true;
            Log(Channel::Sim, Level::Info, "世界を作り直す: 今の表(版 {:016x})で刻み 0 から{}",
                m_tableReload.AppliedVersion(), m_options.recordPath.empty() ? "" : "。記録は作り直した所から");
        }

        // --auto-rebuild の後半(T-0453): 作り直した世界を AUTO_REBUILD_TICKS 刻み流してから、初めの表が「足した一覧を --mix で
        // 起動した時の表」と同じ版で、初めのセルの領域(空気で満たす)を持つかを確かめる。世界の中身が同じことは記録の再生で見る
        void FrameLoop::CheckAutoRebuild() {
            if (m_rebuilds == 0 || m_autoRebuildDone || m_autoRebuildFailed ||
                m_scheduler.Cursor().tick < AUTO_REBUILD_TICKS)
                return;

            const auto initial = m_tableReload.Find(m_tableReload.InitialVersion());
            const auto fresh = LoadWorldReactionTable(m_options);
            std::string failure;
            if (!fresh)
                failure = "--mix で表を読めない: " + fresh.error();
            else if (initial == nullptr || (*fresh)->tableVersion != initial->tableVersion)
                failure = "作り直した世界の表が --mix で起動した時の表と違う";
            else if (initial->table.worldLayout.cellRegions.empty())
                failure = "作り直した世界の表に初めのセルの領域が無い";

            m_autoRebuildFailed = !failure.empty();
            m_autoRebuildDone = failure.empty();
            if (m_autoRebuildFailed) {
                Log(Channel::Tool, Level::Error, "--auto-rebuild: {}", failure);
                return;
            }

            Log(Channel::Tool, Level::Info,
                "--auto-rebuild: 作り直した世界(作り直し {} 回)は --mix で起動したのと同じ表(版 "
                "{:016x}・初めのセルの領域 "
                "{})で刻み {} まで進んだ。OK",
                m_rebuilds, initial->tableVersion, initial->table.worldLayout.cellRegions.size(),
                m_scheduler.Cursor().tick);
        }

        // 作り直す依頼で終えた FrameLoop から、窓と GPU と今の表を取り出す(エディタは窓と GPU があるうちに閉じる)
        LoopRebuild FrameLoop::ReleaseForRebuild() {
            std::vector<std::string> mix = m_editor ? m_editor->Mixer().Mix() : m_options.mix;
            m_editor.reset();

            return LoopRebuild{.loopDevice = {.window = std::move(m_window),
                                              .device = std::move(m_device),
                                              .direct = std::move(m_direct),
                                              .compute = std::move(m_compute),
                                              .swapChain = std::move(m_swapChain)},
                               .table = m_tableReload.Find(m_tableReload.AppliedVersion()),
                               .mix = std::move(mix),
                               .view = m_viewController.Settings(),
                               .camera = m_viewController.Camera().State(),
                               .frames = m_frameNumber};
        }

        bool FrameLoop::SubmitEditor() {
            if (!m_editor)
                return true;

            const uint32_t index = m_swapChain.CurrentIndex();

            return m_editor->Submit(m_direct, m_swapChain.BackBuffer(index), m_swapChain.RenderTargetView(index));
        }

        void FrameLoop::ApplyTimeRequest(const editor::TimeRequest& request) {
            if (!request.Any())
                return;

            // やめるで戻れるのは --editor の生の起動だけ(エディタなし・再生は記録の流れのまま。T-0497)
            editor::TimeRequest allowed = request;
            if (!m_editor || !m_replay.empty())
                allowed.stopPlay = false;

            const bool wasEditing = m_timeControl.Editing();
            m_timeControl.Apply(allowed, m_scheduler);
            if (wasEditing && !m_timeControl.Editing())
                StartPlay();
            else if (!wasEditing && m_timeControl.Editing())
                StopPlay();

            const SimCursor cursor = m_scheduler.Cursor();
            const char* state = m_timeControl.Editing()  ? "編集の状態"
                                : m_timeControl.Paused() ? "一時停止"
                                                         : "動いている";
            Log(Channel::Sim, Level::Info, "時間の操作: {}  速さ ×{:g}  刻み {}(単位 {})  1 刻みずつ {}", state,
                m_timeControl.Speed(), cursor.tick, cursor.unit, m_timeControl.SteppedTicks());
        }

        // 写しの早送り(T-0412・ADR-0198): パネルの依頼を渡し、本物のリストの後ろに、シミュの予算の余りで写しのリストを投げる
        // (同じ compute キュー。写しを取るのは本物のカーソルが刻みの境界の時。frame/world_copy_runner)
        void FrameLoop::UpdateWorldCopy() {
            if (m_editor) {
                if (const auto request = m_editor->Copy().TakeRequest())
                    m_worldCopy.Request(*request);

                if (m_editor->Copy().TakeCancel())
                    m_worldCopy.Cancel();
            }

            // どちらの世界も口のまま写す(T-1529)
            m_worldCopy.Update(m_compute, *m_world, m_scheduler.Cursor(), m_tableReload.AppliedVersion(),
                               m_scheduler.SpareMilliseconds(), m_scheduler.DroppedTicks(), TickBudgetMilliseconds(),
                               [this] { return WorldCopyFactory(); });

            UpdatePlayMetrics();
        }

        // 遊びの指標(T-0432・ADR-0206): パネルの依頼と「表を変えたら測る」を渡し、写しの早送りの後ろに、残りの余りで指標の写しを
        // 回す(同じ compute キュー。写しの早送りが走っている間は譲る。frame/play_metric_runner)。エディタだけ
        void FrameLoop::UpdatePlayMetrics() {
            // 遊びの指標は窓と同じ作りの世界で測る(新しい世界も。R-9・T-1537)
            if (!m_editor)
                return;

            if (m_editor->PlayMetrics().TakeRequest())
                m_playMetrics.Request();

            m_playMetrics.Update(m_compute, m_tableReload.AppliedVersion(), m_editor->PlayMetrics().AutoMeasure(),
                                 m_scheduler.SpareMilliseconds(), m_worldCopy.Progress().running,
                                 [this] { return PlayMetricFactory(); });
        }

        // 指標を測る物を作る関数(別のスレッドで呼ぶので、今の表はここで写して持つ)。場面は今の表の世界の組み立て
        // (元の世界と写しは同じ表から作るので、物の数は本物と違ってもよい)
        PlayMetricRunner::CreateMeasurer FrameLoop::PlayMetricFactory() const {
            // 測る物は元の世界とスナップショットの 2 つの世界(sim::PlayMetricMeasurer::VramBytes)
            if (auto shortage = VramShortage(2, "遊びの指標の世界")) {
                return [message = std::move(*shortage)]() -> std::expected<sim::PlayMetricMeasurer, std::string> {
                    return std::unexpected(message);
                };
            }

            // 新しい世界: 窓と同じ形の GpuWorld 2 つ(T-1537)
            if (m_probe == nullptr) {
                return [device = m_device.Get(),
                        table = m_world->Table()]() -> std::expected<sim::PlayMetricMeasurer, std::string> {
                    auto created = sim::PlayMetricMeasurer::CreateNewWorld(device, table, NewWorldOptions(table));
                    if (created) {
                        if (auto over = VramOverBudget(device, "遊びの指標の世界"))
                            return std::unexpected(std::move(*over));
                    }

                    return created;
                };
            }

            return [device = m_device.Get(), table = m_world->Table(), physics = m_options.physics,
                    broadphaseGraph = !m_options.physicsComputeBroadphase]()
                       -> std::expected<sim::PlayMetricMeasurer, std::string> {
                const sim::PhysicsScene scene = sim::MakeLayoutPhysicsScene(table.worldLayout);
                const bool stack = physics && !table.worldLayout.bodies.empty();
                sim::ProbeSimOptions simOptions{.physicsScene = stack ? &scene : nullptr,
                                                .physicsOptions = {.broadphaseGraph = broadphaseGraph},
                                                .physicsParameters = sim::PhysicsParametersFor(table.environment)};
                sim::SetLayoutRegions(table.worldLayout, simOptions);  // 流れる区画(T-0671)

                auto created = sim::PlayMetricMeasurer::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, table,
                                                               simOptions);
                if (created) {
                    if (auto over = VramOverBudget(device, "遊びの指標の世界"))
                        return std::unexpected(std::move(*over));  // 作った物はここで捨てる(VRAM を返す)
                }

                return created;
            };
        }

        // VRAM の budget の確かめ(T-1479): 本物の世界 1 つの VRAM(セーブポイントを作った時に測った量。無ければ既定のヒープ)× worldCount を足して、budget の VRAM_HEADROOM_PERCENT % を
        // 空けたままでいられるか。超えるなら作らない(作ると OS が追い出して本物のティックが桁で遅くなる = D-468)。測れない GPU では確かめない
        std::optional<std::string> FrameLoop::VramShortage(uint32_t worldCount, std::string_view what) const {
            const std::optional<gpu::VideoMemoryInfo> memory = gpu::QueryLocalVideoMemory(m_device.Get());
            if (!memory)
                return std::nullopt;

            const uint64_t heapBytes = m_probe != nullptr ? m_probe->Probe().DefaultHeapBytes() : 0;
            const uint64_t worldBytes = std::max(heapBytes, m_worldVramBytes);
            const uint64_t needed = worldBytes * worldCount;
            const uint64_t available = memory->AvailableBytes(VRAM_HEADROOM_PERCENT);
            if (needed <= available)
                return std::nullopt;

            std::string message = std::format(
                "VRAM が足りないので{}を作らない(要 {} MiB・空き {} MiB = budget {} MiB の {}% を残して・使用 {} MiB。"
                "セーブポイントを減らすか、ほかのアプリを閉じる)",
                what, needed / MIB, available / MIB, memory->budgetBytes / MIB, VRAM_HEADROOM_PERCENT,
                memory->usageBytes / MIB);
            Log(Channel::Sim, Level::Warning, "{}", message);
            return message;
        }

        // 写しの世界を作る関数(別のスレッドで呼ぶので、今の表と場面はここで写して持つ): GPU が今使っている表と、
        // 世界を作った時と同じ物理の場面(物の数が同じでないと写せない)
        WorldCopyRunner::CreateCopy FrameLoop::WorldCopyFactory() const {
            if (auto shortage = VramShortage(1, "スナップショットの世界")) {
                return [message = std::move(*shortage)]() -> std::expected<sim::WorldCopy, std::string> {
                    return std::unexpected(message);
                };
            }

            const sim::BakedReactionTable& initial = m_tableReload.Find(m_tableReload.InitialVersion())->table;

            // 新しい世界: 同じ形の GpuWorld(初めの箱は写す元で上書きされる。VRAM は口が数えない = 0)。
            // 物を持つ世界は同じ物の場面で(物の状態の置き場の大きさが同じでないと写せない。T-1685)
            if (m_probe == nullptr) {
                return [device = m_device.Get(), table = m_world->Table(), layout = initial.worldLayout,
                        objects = m_options.newWorldObjects && HasStackScene(m_options, initial),
                        broadphaseGraph = !m_options.physicsComputeBroadphase]()
                           -> std::expected<sim::WorldCopy, std::string> {
                    sim::GpuWorldOptions copyOptions = NewWorldOptions(table);
                    const sim::PhysicsScene scene = sim::MakeLayoutPhysicsScene(layout);
                    if (objects)
                        SetNewWorldObjects(copyOptions, scene, table, broadphaseGraph);

                    auto created = sim::GpuWorld::Create(device, table, copyOptions);
                    if (!created)
                        return std::unexpected(std::format("スナップショットの世界を作れない: {}", created.error()));

                    if (auto over = VramOverBudget(device, "スナップショットの世界"))
                        return std::unexpected(std::move(*over));

                    return sim::WorldCopy::Create(std::move(*created), 0);
                };
            }

            return [device = m_device.Get(), table = m_world->Table(), layout = initial.worldLayout,
                    stack = HasStackScene(m_options, initial), broadphaseGraph = !m_options.physicsComputeBroadphase]()
                       -> std::expected<sim::WorldCopy, std::string> {
                const sim::PhysicsScene scene = sim::MakeLayoutPhysicsScene(layout);
                sim::ProbeSimOptions simOptions{.physicsScene = stack ? &scene : nullptr,
                                                .physicsOptions = {.broadphaseGraph = broadphaseGraph},
                                                .physicsParameters = sim::PhysicsParametersFor(table.environment)};
                sim::SetLayoutRegions(layout, simOptions);  // 世界を作った時と同じ区画(T-0671)
                // 初めの世界は写す元の状態で上書きするので空でよい(表の世界の組み立てを作り直さない)
                const std::vector<reaction::RxCell> blank = sim::MakeBlankProbeWorld();
                simOptions.initialWorld = blank;

                auto created = sim::ProbeSim::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, table, simOptions);
                if (!created)
                    return std::unexpected(std::format("スナップショットの世界を作れない: {}", created.error()));

                if (auto over = VramOverBudget(device, "スナップショットの世界"))
                    return std::unexpected(std::move(*over));  // 作った物はここで捨てる(VRAM を返す)

                const uint64_t bytes = created->DefaultHeapBytes();
                return sim::WorldCopy::Create(std::make_unique<sim::ProbeWorld>(std::move(*created)), bytes);
            };
        }

        // --auto-time: 止めている間は刻みが進まず、1 刻みを 3 回押したらちょうど 3 刻み進んだか
        void FrameLoop::CheckAutoTime() {
            const SimCursor cursor = m_scheduler.Cursor();
            if (m_frameNumber == AUTO_TIME_HOLD_FRAME)
                m_autoTimeHold = cursor;

            const bool holdBroken = m_frameNumber == AUTO_TIME_HOLD_CHECK_FRAME &&
                                    (cursor != m_autoTimeHold || cursor.unit != 0);
            const SimCursor stepped{.tick = m_autoTimeHold.tick + AUTO_TIME_STEP_FRAMES.size(), .unit = 0};
            const bool stepBroken = m_frameNumber == AUTO_TIME_STEP_CHECK_FRAME && cursor != stepped;
            if (!holdBroken && !stepBroken)
                return;

            m_autoTimeFailed = true;
            Log(Channel::Sim, Level::Error, "--auto-time: フレーム {} で刻み {}(単位 {})。期待は刻み {}(単位 0)",
                m_frameNumber, cursor.tick, cursor.unit, holdBroken ? m_autoTimeHold.tick : stepped.tick);
        }

        // 作り手が決める世界の時間の速さ(D-754)。止めると溜まっている刻みを捨てる(エディタの一時停止と同じ。始めた刻みは
        // 最後まで進む)。ティックの中身は変えないので世界の結果は変わらない(いつ投げるかだけ。06 §1・§6)
        void FrameLoop::SetWorldSpeed(double speed) {
            if (!IsValidWorldSpeed(speed)) {
                Log(Channel::Sim, Level::Error, "世界の時間の速さ {} は範囲の外(0 か {:g}〜{:g})。今の ×{:g} のまま",
                    speed, MIN_WORLD_SPEED, MAX_WORLD_SPEED, m_worldSpeed);
                return;
            }

            if (speed == m_worldSpeed)
                return;

            if (speed == WORLD_SPEED_PAUSED)
                m_scheduler.ClearBacklog();

            m_worldSpeed = speed;
            const SimCursor cursor = m_scheduler.Cursor();
            Log(Channel::Sim, Level::Info, "世界の時間の速さ: ×{:g}(作り手。D-754)  刻み {}(単位 {})", speed,
                cursor.tick, cursor.unit);
        }

        // --auto-world-speed: 決まったフレームで速さを変え、止めている間は刻みが進まないかを確かめる
        void FrameLoop::RunAutoWorldSpeed() {
            for (const AutoWorldSpeedStep& step : AUTO_WORLD_SPEEDS) {
                if (step.frame == m_frameNumber)
                    SetWorldSpeed(step.speed);
            }

            const SimCursor cursor = m_scheduler.Cursor();
            if (m_frameNumber == AUTO_WORLD_SPEED_HOLD_FRAME)
                m_autoWorldSpeedHold = cursor;

            if (m_frameNumber != AUTO_WORLD_SPEED_HOLD_CHECK_FRAME)
                return;

            if (cursor == m_autoWorldSpeedHold && cursor.unit == 0) {
                Log(Channel::Sim, Level::Info, "--auto-world-speed: 止めている間は刻み {} のまま(OK)", cursor.tick);
                return;
            }

            m_autoWorldSpeedFailed = true;
            Log(Channel::Sim, Level::Error, "--auto-world-speed: フレーム {} で刻み {}(単位 {})。期待は刻み {}(単位 0)",
                m_frameNumber, cursor.tick, cursor.unit, m_autoWorldSpeedHold.tick);
        }

        editor::EditorStatus FrameLoop::MakeEditorStatus() const {
            const SimCursor cursor = m_scheduler.Cursor();
            const double seconds = m_lastIntervalSeconds;
            const auto perSecond = [&](uint64_t count) {
                return seconds > 0.0 ? static_cast<double>(count) / seconds : 0.0;
            };

            const auto average = [](double sum, uint64_t count) {
                return count > 0 ? sum / static_cast<double>(count) : 0.0;
            };

            const Stats& last = m_lastInterval;

            return {.tick = cursor.tick,
                    .unit = cursor.unit,
                    .unitsPerTick = m_scheduler.UnitsPerTick(),
                    .pendingTicks = m_scheduler.PendingTicks(),
                    .droppedTicks = m_scheduler.DroppedTicks(),
                    .playStartTick = m_timeControl.Editing() || m_playStartPending ? UINT64_MAX : m_playStartTick,
                    .canStopPlay = m_editor != nullptr && m_replay.empty(),
                    .hashedTick = m_latestHash.tick,
                    .worldHash = m_latestHash.WorldHash(),
                    .energyMillijoules = m_latestHash.energy,
                    .scheduledBlocks = m_latestHash.scheduledBlocks,
                    .framesPerSecond = perSecond(last.frames),
                    .ticksPerSecond = perSecond(last.ticks),
                    .cpuMilliseconds = average(last.cpuMilliseconds, last.frames),
                    .simGpuMilliseconds = average(last.simGpuMilliseconds, last.simSubmissionsMeasured),
                    .renderGpuMilliseconds = average(last.renderGpuMilliseconds, last.renderFramesMeasured),
                    .budgetMilliseconds = m_scheduler.BudgetMilliseconds(),
                    .tickBudgetMilliseconds = TickBudgetMilliseconds(),
                    .overBudgetTicks = m_weightWatch.OverTicks(),
                    .lastOverBudget = m_weightWatch.LastSpan(),
                    .view = m_viewController.Describe(),
                    .replaying = !m_replay.empty(),
                    .recording = !m_options.recordPath.empty(),
                    .waitingCommands = m_pendingCommands.size(),
                    .savePointTicks = SavePointTicks(),
                    .saveIntervalTicks = m_options.saveIntervalTicks,
                    .rewindUnavailable = RewindUnavailableReason(),
                    .graph = MakeGraphPanelStatus(),
                    .reactionTable = {.version = m_tableReload.AppliedVersion(),
                                      .worldVersion = m_tableReload.InitialVersion(),
                                      .swaps = m_tableReload.AppliedCount(),
                                      .failures = m_tableReload.FailedCount(),
                                      .watching = m_tableReload.Watching(),
                                      .waiting = m_tableReload.Waiting(),
                                      .lastFailed = m_tableReload.LastFailed(),
                                      .modifiedWorld = m_tableReload.WorldModified(),
                                      .message = m_tableReload.LastMessage()},
                    .brushPreview = MakeBrushPreview(),
                    .copy = m_worldCopy.Progress(),
                    .playMetrics = m_playMetrics.Progress()};
        }

        // 筆の「面に沿って」(T-0332): 左ボタン・ドラッグ・カーソルのセルを、光線が最初に当たる物の手前にする(拾えなければ断面)。
        // 運びの途中でなければ最新の物の印にする(ドラッグの間は押した時の面で塗る。塗ったばかりの物の上へ積み上がっていかない)
        void FrameLoop::UpdateSurfacePicker() {
            const bool onSurface = m_editor && m_editor->Brush().Holding() && m_editor->Brush().OnSurface();
            if (m_surfaceChanged && (!m_editor || !m_editor->Brush().Stroking())) {
                m_pickSurface = m_latestSurface;
                m_surfaceChanged = false;
            }

            if (!onSurface || m_pickSurface.empty()) {
                m_viewController.SetCellPicker({});
                return;
            }

            m_viewController.SetCellPicker(
                [this](const render::CameraRay& ray) -> std::optional<render::CellCoordinate> {
                    const auto hit = editor::PickSurfaceCell(ray, m_pickSurface, m_world->ViewVolume().cellsPerSide);
                    if (!hit)
                        return std::nullopt;

                    return hit->cell;
                });
        }

        // カーソルの下の筆の形(T-0279。描画側だけ。筆を持っていて、カーソルがパネルの上でなく断面に当たる時)。
        // 面に沿って(T-0332)なら、形を切って見せる面は光線が当たった物の面(面の軸と中心のセルの座標)
        std::vector<editor::BrushPreviewLine> FrameLoop::MakeBrushPreview() const {
            if (!m_editor || !m_editor->Brush().Holding() || m_editor->WantsPointer())
                return {};

            const uint32_t width = m_swapChain.Width();
            const uint32_t height = m_swapChain.Height();
            const auto cell = m_viewController.CursorCell(width, height);
            if (!cell)
                return {};

            const sim::WorldPlace place = m_editor->Brush().PreviewPlace(*cell);
            const render::DebugViewSettings& settings = m_viewController.Settings();
            uint32_t axis = settings.sliceAxis;
            uint32_t plane = settings.slicePosition;
            const auto ray = m_viewController.CursorRay(width, height);
            if (m_editor->Brush().OnSurface() && ray) {
                if (const auto hit = editor::PickSurfaceCell(*ray, m_pickSurface, m_world->ViewVolume().cellsPerSide)) {
                    const std::array<uint32_t, 3> center = {hit->cell.x, hit->cell.y, hit->cell.z};
                    axis = hit->normalAxis;
                    plane = center[axis];
                }
            }

            const editor::BrushPreview preview = editor::BuildBrushPreview(
                place, m_world->ViewVolume(), m_editor->Brush().MaxPlaceSizeMm(), axis, plane);

            return editor::ProjectBrushPreview(preview, m_viewController.Camera().Basis(width, height), width, height);
        }

        // 性能のパネル(T-0143): 直近 1 秒の単位ごとの GPU 時間を 1 刻みあたりに、伝導のグラフのカウンタはそのまま
        editor::GraphPanelStatus FrameLoop::MakeGraphPanelStatus() const {
            const Stats& last = m_lastInterval;
            editor::GraphPanelStatus status{
                .layout = m_probe != nullptr ? &m_probe->Probe().ConductStatsLayout() : nullptr,
                .stats = last.conductGraph,
                .ticks = last.ticks};

            const uint32_t unitsPerTick = m_world->UnitsPerTick();
            for (uint32_t unit = 0; unit < last.unitGpuMilliseconds.size(); ++unit) {
                const double perTick = last.ticks > 0 ? last.unitGpuMilliseconds[unit] / static_cast<double>(last.ticks)
                                                      : 0.0;
                const bool physics = m_probe != nullptr && m_probe->Probe().Physics() != nullptr &&
                                     unit == sim::PROBE_UNIT_PHYSICS;
                const char* name = unit == sim::PROBE_UNIT_APPLY     ? "コマンドの適用"
                                   : unit == sim::PROBE_UNIT_CONDUCT ? "伝導と反応"
                                   : physics                         ? "物理"
                                   : unit == unitsPerTick - 1        ? "ハッシュとイベント"
                                                                     : "重さの試験";
                status.units.push_back({.name = name,
                                        .workGraph = unit == sim::PROBE_UNIT_CONDUCT || physics,
                                        .millisecondsPerTick = perTick});
            }

            return status;
        }

        // --- 巻き戻し(保存点 + 再生。T-0143・ADR-0036)---
        // 保存点: saveIntervalTicks の倍数の刻みの境界で、そのフレームの先頭に S(刻み) を VRAM の保存点へ写す(GPU → GPU)。
        //   SimScheduler がその境界でフレームを切るので、どの境界も必ずどれかのフレームの先頭になる。
        //   刻み 0 は別の保存点(TICK_ZERO_SAVE_SLOT)へ写して捨てない。ほかの境界は残りの保存点を回して使う(T-0411・D-474)。
        // 戻す: GPU を待って読み戻しを全部読み、カーソルを保存点の刻みへ。次のリストの先頭で世界を保存点の状態に戻し、
        //   その刻み以降のコマンド(再生ファイル、なければ今の流れで足したコマンド)を足し直す。同じコマンドなら同じハッシュ列になる。
        //   戻した後のつつきは、足し直すコマンドに混ぜて刻みの順に足す(先の流れは変わりうるので、戻した刻みより先の保存点は捨てる)。

        bool FrameLoop::CreateSavePoints() {
            const uint32_t requested = m_options.savePoints == AUTO_SAVE_POINTS
                                           ? (m_options.editor ? DEFAULT_EDITOR_SAVE_POINTS : 0u)
                                           : std::min(m_options.savePoints, MAX_SAVE_POINTS);
            if (requested == 0)
                return true;

            // 刻み 0 の保存点を 1 つ足す(T-0411)。--editor の生の起動は、プレイを始めた刻みの保存点も 1 つ(最後の番号。T-0497)
            const bool playSlot = m_options.editor && m_options.replayPath.empty();
            const uint32_t total = requested + 1 + (playSlot ? 1 : 0);
            if (!m_world->CreateSavePoints(m_device.Get(), total)) {
                Log(Channel::Sim, Level::Error, "保存点を作れない({} 個)", total);
                return false;
            }

            m_savePointCount = total;
            m_playStartSlot = playSlot ? total - 1 : sim::WORLD_NO_SAVE_POINT;
            m_scheduler.SetBreakInterval(m_options.saveIntervalTicks);
            Log(Channel::Sim, Level::Info,
                "巻き戻し: 保存点 {} 個(刻み 0 の 1 個 + プレイを始めた刻みの {} 個 + {} 刻みごとに回す {} 個)× {:.1f} "
                "MiB",
                total, playSlot ? 1 : 0, m_options.saveIntervalTicks, requested,
                static_cast<double>(m_world->SavePointBytes()) / (1024.0 * 1024.0));
            if (const auto memory = gpu::QueryLocalVideoMemory(m_device.Get())) {
                const uint64_t savePoints = m_world->SavePointBytes() * total;
                m_worldVramBytes = memory->usageBytes > savePoints ? memory->usageBytes - savePoints : 0;
                Log(Channel::Gpu, Level::Info,
                    "VRAM: 使用 {} MiB / budget {} MiB(セーブポイントを作った後。本物の世界とその他 約 {} MiB)",
                    memory->usageBytes / MIB, memory->budgetBytes / MIB, m_worldVramBytes / MIB);
            }

            return true;
        }

        // 巻き戻せない理由(空なら巻き戻せる)。CPU の物理の突き合わせとトレースは、刻みが一度ずつ進む前提なので。
        // 記録中は巻き戻せる(記録を戻した刻みまで切り詰めて書き直す。T-0278・ADR-0101)
        std::string FrameLoop::RewindUnavailableReason() const {
            if (m_savePointCount == 0)
                return "保存点なし(--save-points 0)";

            if (m_physicsCheck)
                return "--check-physics の間は巻き戻さない";

            if (!m_traceCapture.empty())
                return "トレースを集めている間は巻き戻さない";

            return {};
        }

        std::vector<uint64_t> FrameLoop::SavePointTicks() const {
            std::vector<uint64_t> ticks;
            for (uint32_t index = 0; index < m_savePointCount; ++index) {
                const uint64_t tick = m_world->SavePointTick(index);
                if (tick != UINT64_MAX)
                    ticks.push_back(tick);
            }

            rng::sort(ticks);

            return ticks;
        }

        void FrameLoop::RequestRewind(uint64_t tick) {
            const std::string reason = RewindUnavailableReason();
            if (!reason.empty() || !rng::contains(SavePointTicks(), tick)) {
                Log(Channel::Sim, Level::Warning, "刻み {} へ巻き戻せない: {}", tick,
                    reason.empty() ? "その保存点が無い" : reason);
                return;
            }

            // 反応表の差し替えをまたいでも戻せる: 保存点はその境界の表も持ち(世界の口の約束)、差し替えの印は控えか再生ファイルから
            // 足し直す(T-0548・ADR-0246。ADR-0047 §6 の「差し替えより前へは戻さない」を置き換え)

            m_rewindRequest = tick;
        }

        // GPU を待ち、読み戻しを全部読んでから、カーソルとコマンドを保存点の刻みへ戻す。戻す保存点の番号を返す
        uint32_t FrameLoop::PrepareRewind() {
            const uint64_t tick = std::exchange(m_rewindRequest, UINT64_MAX);
            const bool catchUp = std::exchange(m_catchUpAfterRewind, false);
            const uint64_t catchUpTick = std::exchange(m_rewindCatchUpTick, 0);
            if (!m_compute.WaitIdle())
                return sim::WORLD_NO_SAVE_POINT;

            CollectSimSubmissions();
            m_autoPlay.NoteRewound();  // これより後に届くハッシュは戻した世界のもの
            uint32_t index = sim::WORLD_NO_SAVE_POINT;
            for (uint32_t candidate = 0; candidate < m_savePointCount; ++candidate) {
                if (m_world->SavePointTick(candidate) == tick)
                    index = candidate;
            }

            if (index == sim::WORLD_NO_SAVE_POINT) {
                Log(Channel::Sim, Level::Error, "巻き戻し: 刻み {} の保存点がもう無い(戻さなかった)", tick);
                return index;
            }

            // 表も保存点の境界の表へ(T-0548): 刻み tick 以降の差し替えは足し直す印でまた当てる
            m_tableReload.NoteRewound(tick);

            const SimCursor from = m_scheduler.Cursor();
            m_scheduler.Rewind(tick);
            if (catchUp)
                m_scheduler.CatchUpTo(from.tick);  // 筆の元に戻す: 今の刻みまで流し直す(T-0278)
            else if (catchUpTick > tick)
                m_scheduler.CatchUpTo(catchUpTick);  // プレイをやめた: プレイを始めた刻みまで流し直す(T-0497)

            m_world->DiscardSavePointsAfter(tick);
            m_queuedPlaceTickEnd = 0;  // 戻すとキューは空になる(足し直す分は、また足す時に数える)
            if (!m_replay.empty())
                m_replay.front().Rewind(tick);

            if (!m_options.recordPath.empty())
                m_recorder.Rewind(tick);

            if (m_editor)
                m_editor->Brush().NoteRewound(tick);

            // 今の流れで足したコマンドのうち、戻した刻み以降のものを足し直す(まだ足していなかった分の後ろに)
            const auto kept = rng::find_if(m_commandHistory,
                                           [&](const sim::Command& command) { return command.targetTick >= tick; });
            std::deque<sim::Command> feed(kept, m_commandHistory.end());
            feed.insert(feed.end(), m_rewindFeed.begin(), m_rewindFeed.end());
            m_rewindFeed = std::move(feed);
            m_commandHistory.erase(kept, m_commandHistory.end());

            m_extractAfterRewind = true;
            ++m_rewindCount;
            Log(Channel::Sim, Level::Info, "巻き戻し: 刻み {}(単位 {})→ 保存点の刻み {}。足し直すコマンド: {}",
                from.tick, from.unit, tick,
                m_replay.empty() ? std::format("{} 個", m_rewindFeed.size()) : std::string("再生ファイルから"));

            return index;
        }

        // 保存点の刻みの境界から単位を始めるフレームなら、写す保存点の番号。刻み 0 は TICK_ZERO_SAVE_SLOT、
        // プレイを始めた刻みは m_playStartSlot(T-0497)、ほかは残りの保存点を 刻み / 間隔 で回す(いちばん古いものから上書きする。T-0411)
        uint32_t FrameLoop::SaveSlotFor(SimCursor start, uint32_t unitCount, uint32_t restoreFrom) const {
            const uint64_t interval = m_options.saveIntervalTicks;
            const bool boundary = m_savePointCount > 0 && restoreFrom == sim::WORLD_NO_SAVE_POINT && unitCount > 0 &&
                                  start.unit == 0 &&
                                  m_simSubmissionCount >
                                      0;  // 最初のリストは世界を初期化する(写すのはその後。SubmitSim)
            if (!boundary)
                return sim::WORLD_NO_SAVE_POINT;

            if (start.tick == 0)
                return TICK_ZERO_SAVE_SLOT;

            // 編集の境界 E(T-0509): 置いたものを当てる前の S(E) を、プレイを始めた保存点へ(置き直す・元に戻すたびにここへ戻して
            // 当て直す。プレイを押すと E がプレイを始めた刻み)。刻み 0 は上の刻み 0 の保存点
            const std::optional<SimCursor> hold = m_scheduler.Hold();
            if (m_timeControl.Editing() && m_playStartSlot != sim::WORLD_NO_SAVE_POINT && hold &&
                hold->tick == start.tick)
                return m_world->SavePointTick(m_playStartSlot) != start.tick ? m_playStartSlot
                                                                             : sim::WORLD_NO_SAVE_POINT;

            const bool playStart = m_playStartSlot != sim::WORLD_NO_SAVE_POINT && !m_playStartPending &&
                                   !m_timeControl.Editing() && start.tick == m_playStartTick;
            if (playStart && m_world->SavePointTick(m_playStartSlot) != start.tick)
                return m_playStartSlot;

            if (start.tick % interval != 0)
                return sim::WORLD_NO_SAVE_POINT;

            const uint64_t rotating = m_savePointCount - 1 - (m_playStartSlot != sim::WORLD_NO_SAVE_POINT ? 1 : 0);

            return static_cast<uint32_t>(1 + (start.tick / interval - 1) % rotating);
        }

        // 窓のクリックと、巻き戻した後に足し直すコマンド(endApplyTick より前の分)を、刻み・番号の順に混ぜる
        std::vector<sim::Command> FrameLoop::TakeLiveCommands(uint64_t applyTick, uint64_t endApplyTick,
                                                              uint32_t limit) {
            std::vector<sim::Command> commands = TakeClickCommands(applyTick, limit);
            // クリックを足すなら、同じ刻みの足し直しも一緒に(後のフレームで、番号の小さいものを同じ刻みに足せなくなるので)
            const uint64_t feedEnd = commands.empty() ? endApplyTick : std::max(endApplyTick, applyTick + 1);
            while (!m_rewindFeed.empty() && m_rewindFeed.front().targetTick < feedEnd && commands.size() < limit) {
                const sim::Command command = m_rewindFeed.front();
                m_rewindFeed.pop_front();
                if (command.targetTick < applyTick) {
                    Log(Channel::Sim, Level::Error, "巻き戻し: 刻み {} のコマンドが足し直しに間に合わなかった(捨てた)",
                        command.targetTick);
                    continue;
                }

                commands.push_back(command);
            }

            rng::sort(commands, [](const sim::Command& a, const sim::Command& b) {
                return a.targetTick != b.targetTick ? a.targetTick < b.targetTick : a.sequence < b.sequence;
            });

            return commands;
        }

        // --auto-reload(T-0195): ファイルを見るのは生の操作だけ(--editor でなくても。T-0243)。書き換えるのは --packages で渡した写し
        bool FrameLoop::CreateAutoReload() {
            if (!m_options.replayPath.empty() || m_options.packageRoot.empty()) {
                Log(Channel::Tool, Level::Error,
                    "--auto-reload は --packages <写したフォルダ> と一緒に使う(--replay とは使えない)");
                return false;
            }

            auto autoReload = AutoReload::Create(m_options.packageRoot, m_options.speciesRemap,
                                                 m_options.autoReloadEnvironment);
            if (!autoReload) {
                Log(Channel::Tool, Level::Error, "{}", autoReload.error());
                return false;
            }

            m_autoReload.emplace(std::move(*autoReload));

            return true;
        }

        // 筆の元に戻す(T-0278・ADR-0101): 最後の運びを、待っている列・今の流れの控え・足し直しを待つ列から除く。GPU へ足していたなら、
        // その運びが最初に当たった刻み以前の保存点へ戻して今の刻みまで流し直す(記録中なら記録も書き直す。PrepareRewind)
        void FrameLoop::UndoBrushStroke() {
            editor::BrushPanel& brush = m_editor->Brush();
            const std::span<const uint32_t> last = brush.LastStroke();
            const editor::BrushStrokeSequences stroke(last.begin(), last.end());
            if (stroke.empty() || brush.Stroking()) {
                brush.NoteUndoFailed(stroke.empty() ? "戻す運びが無い" : "塗っている途中");
                return;
            }

            const uint64_t firstTick = std::min(editor::EarliestStrokeTick(stroke, m_commandHistory),
                                                editor::EarliestStrokeTick(stroke, m_rewindFeed));
            uint64_t rewindTick = UINT64_MAX;
            if (firstTick != UINT64_MAX) {
                const auto plan = PlanStrokeRewind(firstTick);
                if (!plan) {
                    brush.NoteUndoFailed(plan.error());
                    return;
                }

                rewindTick = *plan;
            }

            // 取り出したコマンドはやり直しの列へ(元の刻みのまま戻す。T-0497)
            editor::BrushPanel::UndoneStroke undone{.sent = editor::TakeStrokeCommands(stroke, m_commandHistory),
                                                    .waiting = editor::TakeStrokeCommands(stroke, m_pendingCommands)};
            rng::move(editor::TakeStrokeCommands(stroke, m_rewindFeed), std::back_inserter(undone.sent));
            if (rewindTick != UINT64_MAX) {
                m_rewindRequest = rewindTick;
                m_catchUpAfterRewind = true;
            }

            brush.NoteUndone(firstTick, rewindTick, m_latestHash, std::move(undone));
        }

        // 元に戻す・やり直しで戻る保存点の刻み(運びが最初に当たった刻み以前で、戻ってよい範囲〔UndoFloor〕のいちばん新しいもの)
        std::expected<uint64_t, std::string> FrameLoop::PlanStrokeRewind(uint64_t firstTick) const {
            const std::string reason = m_rewindRequest != UINT64_MAX ? "巻き戻しの途中" : RewindUnavailableReason();
            if (!reason.empty())
                return std::unexpected(reason);

            return editor::PlanBrushUndo(firstTick, SavePointTicks(), UndoFloor());
        }

        // やり直し(T-0497・D-491 ②): 最後に元に戻した運びのコマンドを元の刻みのまま今の流れの控えへ戻し、その刻み以前の保存点へ
        // 戻して今の刻みまで流し直す(元に戻すと同じ道。記録中なら記録も書き直す)。GPU へ足していなかった分は待っている列へ戻す
        void FrameLoop::RedoBrushStroke() {
            editor::BrushPanel& brush = m_editor->Brush();
            const editor::BrushPanel::UndoneStroke* undone = brush.LastUndone();
            if (undone == nullptr || brush.Stroking()) {
                brush.NoteRedoFailed(undone == nullptr ? "やり直す運びが無い" : "塗っている途中");
                return;
            }

            uint64_t rewindTick = UINT64_MAX;
            if (!undone->sent.empty()) {
                const uint64_t firstTick = rng::min(undone->sent, {}, &sim::Command::targetTick).targetTick;
                const auto plan = PlanStrokeRewind(firstTick);
                if (!plan) {
                    brush.NoteRedoFailed(plan.error());
                    return;
                }

                rewindTick = *plan;
                // 今の流れの控えは (刻み, 番号) の順(PrepareRewind が戻した刻みから先を足し直す)
                const auto order = [](const sim::Command& a, const sim::Command& b) {
                    return a.targetTick != b.targetTick ? a.targetTick < b.targetTick : a.sequence < b.sequence;
                };
                for (const sim::Command& command : undone->sent)
                    m_commandHistory.insert(rng::upper_bound(m_commandHistory, command, order), command);

                m_rewindRequest = rewindTick;
                m_catchUpAfterRewind = true;
            }

            m_pendingCommands.insert(m_pendingCommands.end(), undone->waiting.begin(), undone->waiting.end());
            brush.NoteRedone(rewindTick);
        }

        // --- 編集の状態とプレイ(T-0497・D-491。UE と同じ形)---
        // 編集の状態: 時間は進まない。置く・つつく・押すコマンドは、刻み E の適用の単位だけで当てる(ApplyEditCommands・UpdateEditHold。
        //   T-0509)。元に戻す・やり直しは置く前の S(E) の保存点から何回でも。
        // プレイ: 押した後の最初の刻みの境界 P の状態を、プレイを始めた保存点へ写す(SubmitSim・SaveSlotFor)。
        // やめる: プレイ中に作ったコマンドを捨て、P の保存点へ戻す(残っていなければ P 以前の保存点から P まで流し直す)。

        void FrameLoop::StartPlay() {
            m_playStartSequence = m_nextSequence;
            const SimCursor cursor = m_scheduler.Cursor();
            const std::optional<SimCursor> hold = m_scheduler.Hold();
            m_scheduler.ClearHold();
            // 編集の境界 E の適用の単位だけを走らせた所(置いたものが当たっている。T-0509): プレイを始めた刻みは E。
            // S(E) は置いたものを当てる前に写してある(刻み 0 の保存点か、プレイを始めた保存点。SaveSlotFor)。刻み E はここから続く
            if (cursor.unit != 0 && hold && *hold == cursor) {
                m_playStartPending = false;
                m_playStartTick = cursor.tick;
                Log(Channel::Sim, Level::Info,
                    "プレイ: 刻み {} から(編集の状態で置いたものはこの刻みの始めに当たっている)", cursor.tick);
                return;
            }

            m_playStartPending = true;
            Log(Channel::Sim, Level::Info, "プレイを押した(刻み {} の境界から)", cursor.tick);
        }

        void FrameLoop::StopPlay() {
            // プレイ中に作ったコマンド(番号が m_playStartSequence 以降)と、その運びを捨てる
            const auto madeInPlay = [&](const sim::Command& command) {
                return command.sequence >= m_playStartSequence;
            };
            std::erase_if(m_pendingCommands, madeInPlay);
            std::erase_if(m_rewindFeed, madeInPlay);
            if (m_editor)
                m_editor->Brush().ForgetStrokesFrom(m_playStartSequence);

            if (std::exchange(m_playStartPending, false)) {
                Log(Channel::Sim, Level::Info, "プレイをやめた(まだ刻みを進めていない)");
                return;
            }

            const uint64_t playStart = m_playStartTick;
            const auto plan = PlanStrokeRewind(playStart);  // 編集の状態になった後なので、戻ってよい範囲は 0 から
            if (!plan) {
                Log(Channel::Sim, Level::Warning,
                    "プレイをやめた: プレイ前の世界(刻み {})に戻せない({})。今の世界のまま編集の状態へ", playStart,
                    plan.error());
                return;
            }

            std::erase_if(m_commandHistory, madeInPlay);
            m_rewindRequest = *plan;
            m_rewindCatchUpTick = playStart;

            // 表はファイルの今の中身(ファイルが正本。プレイ中の差し替えの印は上で捨てた。Q64 ④・T-0548)。待っている表もそれ
            if (const auto file = m_tableReload.FileTable()) {
                (void)m_tableReload.TakeWaiting();
                SetBoundaryTable(playStart, file, true);
            }
            Log(Channel::Sim, Level::Info, "プレイをやめた: 刻み {} の保存点へ戻す{}", *plan,
                *plan < playStart ? std::format("(刻み {} まで流し直す)", playStart) : std::string());
        }

        // 編集の状態(T-0509・ADR-0236): 置く・消す・つつく・押すは、世界の時間を進めずに当てる。カーソルは編集の境界 E の始め (E, 0) か、
        // E の適用の単位だけを走らせた (E, 1) に止める(UpdateEditHold)。適用の後に新しく置いたら、置く前の S(E) の保存点へ戻し、
        // E に当てる全部(前に置いた分 + 新しい分)を E の適用の単位で当て直す(元に戻す・やり直しと同じ道)。刻みの番号は E のまま。
        // 記録と再生は「刻み E の始めに当たるコマンド」なので、プレイで刻み E を続けた世界と同じ(--auto-play が確かめる)
        void FrameLoop::ApplyEditCommands() {
            if (!m_editor || !m_timeControl.Editing() || m_rewindRequest != UINT64_MAX || m_scheduler.CatchingUp() ||
                m_pendingCommands.empty())
                return;

            const SimCursor cursor = m_scheduler.Cursor();
            const std::optional<SimCursor> hold = m_scheduler.Hold();
            if (cursor.unit != 1 || !hold || *hold != cursor)
                return;  // (E, 0) なら次の SubmitSim が E の適用の単位で当てる

            const auto plan = PlanStrokeRewind(cursor.tick);
            if (!plan) {
                if (!std::exchange(m_editApplyWarned, true))
                    Log(Channel::Sim, Level::Warning,
                        "編集の状態で置いたものを当て直せない({})。プレイを押した最初の刻みで当たる", plan.error());
                return;
            }

            m_rewindRequest = *plan;
            m_rewindCatchUpTick = cursor.tick;
        }

        // 編集の状態の表の差し替え(T-0548・ADR-0246): 待っている表(ファイル・反応表のパネル・環境ミキサー)を編集の境界 E の印にして、
        // 時間を進めずに当てる(置いたものと同じ道: E の適用の単位の後なら S(E) へ戻して E の適用で当て直す。保存点は捨てない)。
        // E の適用の後で戻せない(保存点が無い)時は待たせたまま、プレイを押した最初の刻みで当たる(ADR-0236 §6 と同じ)
        void FrameLoop::ApplyEditTable() {
            if (!m_editor || !m_timeControl.Editing() || !m_replay.empty() || !m_tableReload.Waiting() ||
                m_rewindRequest != UINT64_MAX || m_scheduler.CatchingUp())
                return;

            const SimCursor cursor = m_scheduler.Cursor();
            const std::optional<SimCursor> hold = m_scheduler.Hold();
            const bool applied = cursor.unit == 1 && hold && *hold == cursor;
            if (cursor.unit != 0 && !applied)
                return;

            uint64_t rewindTick = UINT64_MAX;
            if (applied) {
                const auto plan = PlanStrokeRewind(cursor.tick);
                if (!plan) {
                    if (!std::exchange(m_editApplyWarned, true))
                        Log(Channel::Sim, Level::Warning,
                            "編集の状態で反応表を当て直せない({})。プレイを押した最初の刻みで当たる", plan.error());
                    return;
                }

                rewindTick = *plan;
            }

            SetBoundaryTable(cursor.tick, m_tableReload.TakeWaiting(), applied);
            if (rewindTick != UINT64_MAX) {
                m_rewindRequest = rewindTick;
                m_rewindCatchUpTick = cursor.tick;
            }
        }

        // 編集の境界 tick に当てる表を table にする(editor/edit_table): tick の印を外し、tick 以降に当てるコマンドと待っている
        // コマンドの物質の ID を付け替え、S(tick) の表と違えば新しい印を足す。sent = tick の適用の後(印は送った履歴へ。戻すと足し直す)。
        // まだなら足し直す列へ(次の E の適用の単位で当たる)
        void FrameLoop::SetBoundaryTable(uint64_t tick, const std::shared_ptr<const script::LoadedReactionTable>& table,
                                         bool sent) {
            const editor::BoundaryTablePlan plan = editor::PlanBoundaryTable(tick, m_commandHistory, m_rewindFeed,
                                                                             m_tableReload.InitialVersion());
            if (plan.currentVersion == table->tableVersion)
                return;  // もう同じ表

            editor::RemoveTableMarkersAt(tick, m_commandHistory, m_rewindFeed);
            std::vector<sim::Command> none;
            RemapCommandsFrom(tick, plan.currentVersion, table->tableVersion, none, &m_pendingCommands);
            if (table->tableVersion != plan.beforeVersion) {
                const sim::Command marker = sim::MakeTableCommand(tick, m_nextSequence++, table->tableVersion);
                if (sent)
                    editor::InsertInOrder(m_commandHistory, marker);
                else
                    editor::InsertInOrder(m_rewindFeed, marker);
            }

            Log(Channel::Sim, Level::Info,
                "編集の状態: 刻み {} の始めの表を版 {:016x} にする(前は {:016x}・S({}) は {:016x}){}", tick,
                table->tableVersion, plan.currentVersion, tick, plan.beforeVersion,
                sent ? "。S(E) へ戻して当て直す" : "");
        }

        // 編集の状態の止まる場所(T-0509): E に当てるコマンド(待っている・足し直しを待つ・もう当てた)があれば (E, 1)、無ければ (E, 0)。
        // 流し直しの途中と、プレイから戻れずに刻みの途中で編集の状態になった時は外す(その刻みの終わりの境界が E になる)
        void FrameLoop::UpdateEditHold() {
            if (!m_editor || !m_timeControl.Editing()) {
                m_scheduler.ClearHold();
                return;
            }

            const SimCursor cursor = m_scheduler.Cursor();
            const std::optional<SimCursor> hold = m_scheduler.Hold();
            if (m_scheduler.CatchingUp() || cursor.unit > 1 || (cursor.unit == 1 && (!hold || *hold != cursor))) {
                m_scheduler.ClearHold();
                return;
            }

            if (cursor.unit == 1)
                return;  // E の適用の単位を走らせた所(当て直す時は ApplyEditCommands が戻す)

            const auto atBoundary = [&](const sim::Command& command) {
                return command.targetTick == cursor.tick;
            };
            const bool edits = !m_pendingCommands.empty() || rng::any_of(m_rewindFeed, atBoundary) ||
                               rng::any_of(m_commandHistory, atBoundary);
            m_scheduler.HoldAt({.tick = cursor.tick, .unit = edits ? 1u : 0u});
        }

        // 元に戻す・やり直しで戻ってよいいちばん古い刻み(編集の状態は 0。プレイ中は最近約 12 秒かつプレイを始めた刻みから)
        uint64_t FrameLoop::UndoFloor() const {
            const uint64_t now = m_scheduler.Cursor().tick;
            const uint64_t playStart = m_playStartPending ? now : m_playStartTick;

            return editor::UndoFloorTick(!m_timeControl.Editing(), playStart, now);
        }

        // --auto-play(T-0497): 今の様子を渡し、返った操作をボタン・キーと同じ道で行う
        void FrameLoop::UpdateAutoPlay() {
            const bool settling = m_rewindRequest != UINT64_MAX || m_scheduler.CatchingUp() ||
                                  m_scheduler.BeforeHold() || !m_pendingCommands.empty() || !m_rewindFeed.empty() ||
                                  m_tableReload.Waiting();
            const AutoPlayState state{
                .frame = m_frameNumber,
                .cursor = m_scheduler.Cursor(),
                .editing = m_timeControl.Editing(),
                .settling = settling,
                .playStartTick = m_timeControl.Editing() || m_playStartPending ? UINT64_MAX : m_playStartTick,
                .tableVersion = m_tableReload.AppliedVersion()};
            ApplyAutoPlayAction(m_autoPlay.Update(state));
        }

        // --auto-play の置く物 A・B・C(T-0497)。気体の区画のある世界(⑤ の場面。T-0672)では、置いた物が区画の欄に届くように
        // 区画の真ん中(C は x の向きに区画の 1/4 ずらす)へ、場面の材料(木が無ければ草・木炭が無ければ水)で置く。
        // 形は世界の mm(R-4b・T-1442)。区画はパッケージの世界の組み立ての格子のセル(世界の原点から・1 辺は世界のセル 0.5 m)で
        // 書かれているので、そのセルの中心を mm に(見る体積の原点には依らない。T-1501。場面を m で書くのは遊びの指標の場面と一緒に R-9)
        FrameLoop::AutoPlayStrokes FrameLoop::MakeAutoPlayStrokes() const {
            const auto& materials = m_world->Table().templates.materials;
            const auto pick = [&](std::string_view preferred, std::string_view fallback) {
                return rng::contains(materials, preferred, &sim::MaterialTemplate::key) ? preferred : fallback;
            };
            const std::string_view solid = pick("wood", "grass");
            const std::string_view extra = pick("charcoal", "water");

            const auto& gas = m_world->Table().worldLayout.gasRegion;
            if (!gas) {
                // 試験のパッケージの初めの世界(仮の世界 64³・セル 0.5 m)の前のセル (20, 32, 32)・(44, 20, 32) の中心
                constexpr sim::WorldPointMm LEFT = {.x = 10250, .y = 16250, .z = 16250};
                constexpr sim::WorldPointMm RIGHT = {.x = 22250, .y = 10250, .z = 16250};
                return {.a = {.center = LEFT, .size1Mm = 1500},
                        .b = {.center = LEFT, .size1Mm = 500, .replace = false},
                        .c = {.center = RIGHT, .size1Mm = 1500},
                        .solid = solid,
                        .extra = extra};
            }

            const auto center = [&](uint32_t axis) {
                return gas->minCell[axis] + (gas->sizeCells[axis] / 2);
            };
            // 組み立ての格子 = 原点 0・セルの大きさは見る体積と同じ(どちらの世界もレベル 0 のセル 0.5 m)
            const sim::WorldViewVolume view = m_world->ViewVolume();
            sim::WorldViewVolume layout = view;
            layout.originMm = {};
            // C は真ん中から気体の区画の 1/4 だけ +x へ。ただし世界の見る体積(新しい世界は箱。箱の外の置くは当たらない)の中に
            // 球が収まる所まで(T-1513: 新しい世界の箱 32³ では区画の 1/4 = 16 セルが箱の外に出て、C が当たらなかった)
            const int64_t viewEndCell = (view.originMm.x / view.cellSizeMm) + view.cellsPerSide;
            const int64_t room = viewEndCell - 1 - 2 - int64_t{center(0)};  // 球の半径 2 セル
            const auto shift = static_cast<uint32_t>(std::clamp<int64_t>(room, 0, gas->sizeCells[0] / 4));
            const sim::WorldPointMm middle = layout.CellCenter(center(0), center(1), center(2));
            const sim::WorldPointMm shifted = layout.CellCenter(center(0) + shift, center(1), center(2));
            const uint32_t radiusMm = 2 * layout.cellSizeMm;

            return {.a = {.center = middle, .size1Mm = radiusMm},
                    .b = {.center = middle, .size1Mm = layout.cellSizeMm, .replace = false},
                    .c = {.center = shifted, .size1Mm = radiusMm},
                    .solid = solid,
                    .extra = extra};
        }

        void FrameLoop::ApplyAutoPlayAction(AutoPlayAction action) {
            editor::BrushPanel& brush = m_editor->Brush();
            const auto stroke = [&](const sim::WorldPlace& place, std::string_view material) {
                rng::move(brush.StrokeOnce(place, material, m_nextSequence), std::back_inserter(m_pendingCommands));
            };

            const AutoPlayStrokes strokes = MakeAutoPlayStrokes();
            switch (action) {
                case AutoPlayAction::StrokeA: stroke(strokes.a, strokes.solid); break;
                case AutoPlayAction::StrokeB: stroke(strokes.b, strokes.extra); break;
                case AutoPlayAction::StrokeC: stroke(strokes.c, strokes.solid); break;
                case AutoPlayAction::Undo: brush.RequestUndo(); break;
                case AutoPlayAction::Redo: brush.RequestRedo(); break;
                case AutoPlayAction::Play: m_autoPlayRequest.play = true; break;
                case AutoPlayAction::Stop: m_autoPlayRequest.stopPlay = true; break;
                case AutoPlayAction::EditTable: m_autoPlay.WriteTable(true); break;
                case AutoPlayAction::RevertTable: m_autoPlay.WriteTable(false); break;
                case AutoPlayAction::None: break;
            }

            if (action != AutoPlayAction::None)
                Log(Channel::Sim, Level::Info, "--auto-play: フレーム {} 刻み {} で操作 {}", m_frameNumber,
                    m_scheduler.Cursor().tick, static_cast<int>(action));
        }

        // --auto-rewind: 保存点が 2 つできたら、古い方(刻み 0 の保存点があればそこ。T-0411)へ 1 回だけ戻す。--auto-reload と一緒なら、
        // 最初に表を差し替えた後に(差し替えをまたいで戻り、表も戻って印でまた差し替わる。戻した後も記録の再生と同じハッシュ列になるか。
        // T-0299・T-0548)
        void FrameLoop::CheckAutoRewind() {
            if (!m_options.autoRewind || m_rewindCount > 0 || m_rewindRequest != UINT64_MAX)
                return;

            if (m_autoReload && !m_lastTableSwapTick)
                return;

            const std::vector<uint64_t> ticks = SavePointTicks();
            if (ticks.size() >= 2)
                RequestRewind(ticks.front());
        }

        // --- 計測 ---

        void FrameLoop::AddStats(const Stats& frame) {
            m_total.frames += frame.frames;
            m_total.cpuMilliseconds += frame.cpuMilliseconds;
            m_total.cpuMaxMilliseconds = std::max(m_total.cpuMaxMilliseconds, frame.cpuMaxMilliseconds);
            m_total.presentMilliseconds += frame.presentMilliseconds;
            m_total.ticks += frame.ticks;
            m_total.simSubmissions += frame.simSubmissions;
            m_total.aloneProbes += frame.aloneProbes;
            m_total.units += frame.units;
            m_total.simGpuMilliseconds += frame.simGpuMilliseconds;
            m_total.simSubmissionsMeasured += frame.simSubmissionsMeasured;
            m_total.renderGpuMilliseconds += frame.renderGpuMilliseconds;
            m_total.renderFramesMeasured += frame.renderFramesMeasured;
            m_total.queues.Add(frame.queues);
            m_total.cpuWaits += frame.cpuWaits;
            m_total.skippedSubmissions += frame.skippedSubmissions;
            m_total.skippedExtractions += frame.skippedExtractions;
            m_total.flowingFrames += frame.flowingFrames;
            m_total.aheadTicks += frame.aheadTicks;
            m_total.aheadMaxTicks = std::max(m_total.aheadMaxTicks, frame.aheadMaxTicks);
            m_total.inputDelayTicks += frame.inputDelayTicks;
            m_total.inputDelayMaxTicks = std::max(m_total.inputDelayMaxTicks, frame.inputDelayMaxTicks);
            m_total.blendedFrames += frame.blendedFrames;
            m_total.behindFrames += frame.behindFrames;
            m_total.previousExtractions += frame.previousExtractions;
            m_total.skippedPreviousExtractions += frame.skippedPreviousExtractions;
            m_total.slowFrames += frame.slowFrames;
            m_total.qualityMaxLevel = std::max(m_total.qualityMaxLevel, frame.qualityMaxLevel);
            m_total.qualityReducedFrames += frame.qualityReducedFrames;
            m_total.frameIntervalMaxMilliseconds = std::max(m_total.frameIntervalMaxMilliseconds,
                                                            frame.frameIntervalMaxMilliseconds);
            m_total.events += frame.events;
            gpu::AccumulateGraphStats(m_total.conductGraph, frame.conductGraph);
        }

        void FrameLoop::LogStats(const Stats& stats, Clock::duration elapsed, std::string_view label) const {
            const double seconds = chr::duration<double>(elapsed).count();
            if (seconds <= 0.0 || stats.frames == 0)
                return;

            const auto average = [](double sum, uint64_t count) {
                return count > 0 ? sum / static_cast<double>(count) : 0.0;
            };

            const auto perSecond = [&](uint64_t count) {
                return static_cast<double>(count) / seconds;
            };

            Log(Channel::Core, Level::Info,
                "{}: {:.1f} fps  CPU {:.3f} ms/フレーム(うち Present {:.3f}、最大 {:.3f})  世界 {:.1f} 刻み/秒  "
                "シミュ {:.1f} 単位/投入・GPU {:.3f} ms/投入(予算 {:.2f})  描画 GPU {:.3f} ms/フレーム  "
                "捨てた刻み {}  見送り {}(抽出 {})  CPU の待ち {}  イベント {}  状態 S({}) = {:016x}"
                "(エネルギー {} mJ・計算したブロック {})",
                label, perSecond(stats.frames), average(stats.cpuMilliseconds, stats.frames),
                average(stats.presentMilliseconds, stats.frames), stats.cpuMaxMilliseconds, perSecond(stats.ticks),
                average(static_cast<double>(stats.units), stats.simSubmissions),
                average(stats.simGpuMilliseconds, stats.simSubmissionsMeasured), m_scheduler.BudgetMilliseconds(),
                average(stats.renderGpuMilliseconds, stats.renderFramesMeasured), m_scheduler.DroppedTicks(),
                stats.skippedSubmissions, stats.skippedExtractions, stats.cpuWaits, stats.events, m_latestHash.tick,
                m_latestHash.cellHash, static_cast<int64_t>(m_latestHash.energy), m_latestHash.scheduledBlocks);

            // 先に進める・補間(T-1575・D-745): 入力の遅れ = コマンドが当たるティック − 見せている時刻(先に進めた分と補間の 1 ティックを含む)
            if (stats.flowingFrames > 0) {
                Log(Channel::Core, Level::Info,
                    "{}: シミュの先行 平均 {:.2f}・最大 {:.2f} ティック(上限 {})  入力の遅れ 平均 {:.2f}・最大 {:.2f} "
                    "ティック  "
                    "補間したフレーム {} / {}  シミュが追いつかず止まって見えたフレーム {}  前のティックの抽出 "
                    "{}(諦めた {})",
                    label, average(stats.aheadTicks, stats.flowingFrames), stats.aheadMaxTicks, m_options.simLeadTicks,
                    average(stats.inputDelayTicks, stats.flowingFrames), stats.inputDelayMaxTicks, stats.blendedFrames,
                    stats.flowingFrames, stats.behindFrames, stats.previousExtractions,
                    stats.skippedPreviousExtractions);
            }

            // フレームの間隔(T-1593): 60 fps を割ったフレームの数と最大の間隔(D-745 = 絵は 60 fps に固定)
            Log(Channel::Core, Level::Info,
                "{}: 60 fps を割ったフレーム(間隔 > 20.8 ms){} / {}  最大のフレームの間隔 {:.2f} ms", label,
                stats.slowFrames, stats.frames, stats.frameIntervalMaxMilliseconds);
            LogQueueOverlap(stats, label);

            // 描画の質の段(T-1576・D-745): 今の段・いちばん下げた段・段を変えた回数(起動から)・下げて描いたフレーム
            Log(Channel::Render, Level::Info,
                "{}: 描画の質 今の段 {}「{}」  いちばん下げた段 {}  段を変えた {} 回  下げて描いたフレーム {} / {}",
                label, m_quality.Level(), m_quality.Current().name, stats.qualityMaxLevel, m_quality.Changes(),
                stats.qualityReducedFrames, stats.frames);

            if (m_probe != nullptr && !stats.conductGraph.nodes.empty()) {
                Log(Channel::WorkGraph, Level::Info, "{}: {}", label,
                    gpu::FormatGraphStats(m_probe->Probe().ConductStatsLayout(), stats.conductGraph));
            }
        }

        // --- ループ ---

        // 1 フレーム分(歩調の待ちの後)。デバイスの喪失や Present の失敗なら false
        bool FrameLoop::RunFrame(Clock::time_point frameStart) {
            CollectSimSubmissions();
            QueueClicks();
            ApplyEditCommands();
            m_tableReload.Poll(m_frameNumber);
            ApplyEditTable();
            if (m_autoReload)
                m_autoReload->Update(m_scheduler.Cursor().tick, m_tableReload);

            // 描画を先に投げる(T-1644・ADR-0651): 描画は単独の長さのまま、シミュが描画の空きに入る。描画は CPU から見て終わっている
            // 抽出の組を読むので、順を変えても世界の結果は変わらない。--sim-first は前の順(比べる用)
            if (m_options.simFirst) {
                if (!SubmitSim())
                    return false;

                UpdateWorldCopy();
                SubmitRender();
                AdvanceQueueOverlap();
            } else {
                SubmitRender();
                AdvanceQueueOverlap();  // このフレームで読んだ描画の時間までで、数え終えた投入を見積もりへ(TakeUnits の前に)
                if (!SubmitSim())
                    return false;

                UpdateWorldCopy();
            }
            BuildEditor();
            if (!SubmitEditor() || !SubmitScreenshot())
                return false;

            const auto presentStart = Clock::now();
            const bool presented = m_swapChain.Present(m_options.vsync);
            m_interval.presentMilliseconds += Milliseconds(Clock::now() - presentStart);
            if (!presented || IsDeviceLost())
                return false;

            const auto presentEnd = Clock::now();
            const double cpuMilliseconds = Milliseconds(presentEnd - frameStart);
            CountFrameInterval(presentEnd);
            m_interval.cpuMilliseconds += cpuMilliseconds;
            m_interval.cpuMaxMilliseconds = std::max(m_interval.cpuMaxMilliseconds, cpuMilliseconds);
            ++m_interval.frames;
            ++m_frameNumber;

            return true;
        }

        int FrameLoop::Run() {
            Log(Channel::Core, Level::Info,
                "フレームのループを始める(vsync {}  先行 {}  目標 {} fps  重さ {}(分けて {} 個。1 刻み {} 単位)  "
                "描画の優先度 {}  自動クリック {})",
                m_options.vsync ? "あり" : "なし", m_options.maxFrameLatency, m_options.targetFps, m_options.simLoad,
                m_options.simSplit, m_world->UnitsPerTick(), m_options.renderHighPriority ? "HIGH" : "NORMAL",
                m_options.autoClick ? "あり" : "なし");

            const render::OrbitCameraState& camera = m_viewController.Camera().State();
            Log(Channel::Render, Level::Info, "表示: {}  カメラ 向き {:.0f}° 上下 {:.0f}° 距離 {:.0f}",
                m_viewController.Describe(), camera.yawDegrees, camera.pitchDegrees, camera.distance);
            if (!m_options.screenshotPath.empty() && m_options.frameLimit == 0 && !m_options.screenshotTick)
                Log(Channel::Render, Level::Warning, "--screenshot は --frames か --screenshot-tick と一緒に使う");

            if (!m_replay.empty()) {
                Log(Channel::Sim, Level::Info, "再生: {}(コマンド {} 個、ハッシュ {} 個、刻み {} まで)",
                    ToUtf8(m_options.replayPath.wstring()), m_replay.front().CommandCount(),
                    m_replay.front().HashCount(), m_replay.front().LastTick());
            }

            SetWorldSpeed(m_options.worldSpeed);  // 作り手の起動の時の速さ(--world-speed。既定 1。T-1578)
            CalibrateQueueClocks();
            if (m_options.simOnDirect)
                Log(Channel::Core, Level::Info,
                    "--sim-on-direct: シミュと描画を GPU の上で重ねない(2 "
                    "つのキューを交互に待たせる。比べる用。T-1643)");
            if (m_options.qualityMode)
                Log(Channel::Render, Level::Info,
                    "画質優先のモード: 描画 30 fps・シミュ 60 Hz(1 フレーム 2 ティック。D-745)");

            const auto start = Clock::now();
            auto lastFrame = start;
            auto intervalStart = start;

            while (m_window->PumpMessages()) {
                if (m_options.frameLimit > 0 && m_frameNumber >= m_options.frameLimit)
                    break;

                // --screenshot-tick: 止まる刻みの画面を写した
                if (m_options.screenshotTick && !m_screenshot.empty())
                    break;

                // --auto-reload: 差し替えて流し終えた・失敗した
                if (m_autoReload && (m_autoReload->Done() || m_autoReload->Failed()))
                    break;

                // --auto-table-edit: 書き戻して当て、元に戻った・失敗した
                if (m_options.autoTableEdit && m_editor && m_editor->ReactionTable().AutoFinished())
                    break;

                // --auto-mixer: 足して当て、外して戻った・失敗した
                if (m_options.autoMixer && m_editor && m_editor->Mixer().AutoFinished())
                    break;

                // --auto-copy: 写しの早送りを本物と比べ終えた・失敗した(写しを作るのに 10 秒を超えることがあるので、--frames は上限)
                if (m_options.autoCopy && m_worldCopy.AutoFinished())
                    break;

                // --auto-metrics: 遊びの指標を測り終えた(パイプラインの作成があるので、--frames は上限)
                if (m_options.autoMetrics && m_playMetrics.Progress().hasResult)
                    break;

                // --auto-play: 編集の状態とプレイの確かめを終えた・失敗した(T-0497)
                if (m_options.autoPlay && m_autoPlay.Finished())
                    break;

                // 環境ミキサーの「世界を作り直す」(T-0453): この世界を終え、RunFrameLoop が今の表で作り直す
                if (m_rebuildRequested)
                    return FinishForRebuild(start);

                // --auto-rebuild: 作り直す前に失敗した・作り直した世界を確かめた
                if (m_options.autoRebuild) {
                    CheckAutoRebuild();
                    if (m_autoRebuildDone || m_autoRebuildFailed || (m_editor && m_editor->Mixer().AutoFailed()))
                        break;
                }

                // 最後のハッシュまで確かめた(--screenshot-tick なら写すまで続ける)
                if (!m_replay.empty() && m_replay.front().Finished() && !m_options.screenshotTick)
                    break;

                if (m_window->TakeResized() && !HandleResize())
                    return Finish(true, start);

                if (m_window->IsMinimized()) {
                    std::this_thread::sleep_for(MINIMIZED_SLEEP);
                    lastFrame = Clock::now();  // 最小化の間は世界を進めない
                    continue;
                }

                m_swapChain.WaitForFrame(FRAME_WAIT_TIMEOUT_MS);  // フレームの歩調(CPU が GPU より先に行き過ぎない)
                // 画質優先のモード(--quality-mode。描画 30 fps・シミュ 60 Hz = 1 フレーム 2 ティック。D-745): 1/30 秒より速く回さない
                if (m_options.qualityMode)
                    m_pacer.WaitUntil(lastFrame + QUALITY_MODE_FRAME);

                const auto frameStart = Clock::now();
                m_timeControl.AdvanceRealTime(chr::duration<double>(frameStart - lastFrame).count(), m_scheduler,
                                              m_worldSpeed);
                lastFrame = frameStart;
                if (!RunFrame(frameStart))
                    return Finish(true, start);

                if (frameStart - intervalStart < STATS_INTERVAL)
                    continue;

                CalibrateQueueClocks();
                m_interval.queues.CloseInterval();
                LogStats(m_interval, frameStart - intervalStart, "1 秒");
                ReportWeightWatch();
                AddStats(m_interval);
                m_lastInterval = m_interval;
                m_lastIntervalSeconds = chr::duration<double>(frameStart - intervalStart).count();
                m_interval = {};
                intervalStart = frameStart;
            }

            return Finish(false, start);
        }

        // 世界を作り直す前の終わり(T-0453): GPU を待って残りを読み、要約を出す。記録は書かない(記録は作り直した所から。
        // 検査の失敗〔debug layer など〕は最後の世界の Finish が数える)
        int FrameLoop::FinishForRebuild(Clock::time_point start) {
            if (IsDeviceLost())
                return Finish(true, start);

            m_direct.Flush();
            m_compute.Flush();
            CollectSimSubmissions();
            AddStats(m_interval);
            LogStats(m_total, Clock::now() - start, "作り直す前の世界");

            return FinishTrace() ? 0 : 1;
        }

        // 終わり: GPU を待って残りを読み、全体の要約を出す
        int FrameLoop::Finish(bool failed, Clock::time_point start) {
            if (failed || IsDeviceLost()) {
                if (IsDeviceLost())
                    gpu::LogDeviceRemoved(m_device.Get());
                else {
                    m_direct.Flush();  // 解放する前に GPU を終わらせる
                    m_compute.Flush();
                }

                Log(Channel::Core, Level::Error, "フレームのループが失敗で終わった");

                return 1;
            }

            m_direct.Flush();  // Present の分も待つ(バックバッファを解放する前に)
            m_compute.Flush();
            if (!WriteScreenshot())
                return 1;

            if (m_options.screenshotTick && !m_options.screenshotPath.empty() && m_screenshot.empty()) {
                Log(Channel::Render, Level::Error,
                    "--screenshot-tick: 刻み {} の画面を写せなかった(--frames {} のうちに届かなかった)",
                    *m_options.screenshotTick, m_options.frameLimit);

                return 1;
            }

            CollectSimSubmissions();
            AdvanceQueueOverlap();
            m_interval.queues.CloseInterval();
            AddStats(m_interval);
            LogStats(m_total, Clock::now() - start, "全体");
            ReportWeightWatch();
            Log(Channel::Sim, Level::Info,
                "重さの見張り: 測った刻み {}・予算(1 ティックの予算 ÷ 世界の速さ)を超えた刻み {}(D-468・T-1578)",
                m_weightWatch.MeasuredTicks(), m_weightWatch.OverTicks());
            const bool replayPassed = FinishReplay();
            if (!FinishTrace())
                return 1;

            if (m_device.ValidationErrorCount() > 0) {
                Log(Channel::Gpu, Level::Error, "debug layer のエラーが {} 件", m_device.ValidationErrorCount());
                return 1;
            }

            if (m_autoTimeFailed || m_autoWorldSpeedFailed)
                return 1;

            if (m_options.autoLab && (!m_editor || m_editor->Lab().AutoFailed())) {
                Log(Channel::Sim, Level::Error, "--auto-lab: 実験室の確かめが通らなかった(--editor が要る)");
                return 1;
            }

            if (m_options.autoLabCompare && (!m_editor || !m_editor->Gauge().AutoPassed())) {
                Log(Channel::Sim, Level::Error, "--auto-lab-compare: 計器と比べる画面の確かめが通らなかった({})",
                    m_editor ? m_editor->Gauge().AutoSummary() : "--editor が要る");
                return 1;
            }

            if (m_options.autoPlace && (!m_editor || !m_editor->Brush().AutoPassed())) {
                Log(Channel::Sim, Level::Error, "--auto-place: 筆で置いたコマンドが当たらなかった({})",
                    m_editor ? m_editor->Brush().AutoSummary() : "--editor が要る");
                return 1;
            }

            if (m_options.autoPlace)
                Log(Channel::Sim, Level::Info, "--auto-place: {}。OK", m_editor->Brush().AutoSummary());

            if (m_options.autoCopy && m_weightWatch.MeasuredTicks() == 0) {
                Log(Channel::Sim, Level::Error, "--auto-copy: 本物の刻みの重さを測れなかった(重さの見張り)");
                return 1;
            }

            if (m_options.autoCopy && !m_worldCopy.AutoPassed()) {
                Log(Channel::Sim, Level::Error, "--auto-copy: 写しの早送りの確かめが通らなかった({})",
                    m_worldCopy.AutoSummary().empty() ? "終わらなかった" : m_worldCopy.AutoSummary());
                return 1;
            }

            if (m_options.autoCopy)
                Log(Channel::Sim, Level::Info, "--auto-copy: OK");

            if (m_options.autoPlay && !m_autoPlay.Passed()) {
                Log(Channel::Sim, Level::Error, "--auto-play: 通らなかった({})",
                    m_autoPlay.Summary().empty() ? "終わらなかった" : m_autoPlay.Summary());
                return 1;
            }

            if (m_options.autoPlay)
                Log(Channel::Sim, Level::Info, "--auto-play: {}。OK", m_autoPlay.Summary());

            if (m_options.autoMetrics) {
                const editor::PlayMetricProgress& metrics = m_playMetrics.Progress();
                const bool measured = metrics.hasResult && !metrics.diffs.empty() &&
                                      rng::all_of(metrics.diffs, [](const sim::PlayMetricDiff& diff) {
                                          return diff.current && diff.current->measured;
                                      });
                if (!measured) {
                    Log(Channel::Sim, Level::Error, "--auto-metrics: 遊びの指標を測れなかった({})",
                        metrics.message.empty() ? "終わらなかった・登録が無い" : metrics.message);
                    return 1;
                }

                Log(Channel::Sim, Level::Info, "--auto-metrics: {} 個を測れた。OK", metrics.diffs.size());
            }

            if (m_options.autoReload && (!m_autoReload || !m_autoReload->Done())) {
                Log(Channel::Tool, Level::Error, "--auto-reload: ホットリロードの確かめが通らなかった({})",
                    m_autoReload ? m_autoReload->Failure() : "始められない");
                return 1;
            }

            if (m_options.autoMixer && (!m_editor || !m_editor->Mixer().AutoDone())) {
                Log(Channel::Tool, Level::Error, "--auto-mixer: 環境ミキサーの確かめが通らなかった({})",
                    m_editor ? m_editor->Mixer().AutoFailure() : "--editor が要る");
                return 1;
            }

            if (m_options.autoRebuild && !m_autoRebuildDone) {
                Log(Channel::Tool, Level::Error, "--auto-rebuild: 世界を作り直す確かめが通らなかった({})",
                    m_rebuilds > 0
                        ? "作り直した世界"
                        : "作り直す前に終わった: " + (m_editor ? m_editor->Mixer().AutoFailure() : "--editor が要る"));
                return 1;
            }

            if (m_options.autoTableEdit && (!m_editor || !m_editor->ReactionTable().AutoDone())) {
                Log(Channel::Tool, Level::Error,
                    "--auto-table-edit: 反応表のパネルの書き戻しの確かめが通らなかった({})",
                    m_editor ? m_editor->ReactionTable().AutoFailure() : "--editor が要る");
                return 1;
            }

            if (m_options.autoRewind && m_rewindCount == 0) {
                Log(Channel::Sim, Level::Error, "--auto-rewind: 巻き戻せなかった(保存点が 2 つできなかった)");
                return 1;
            }

            return replayPassed ? 0 : 1;
        }

        // --- 連鎖のトレース ---

        // T が押された: 次に投げるフレームから始める。集めている途中なら無視する(GPU の範囲は 1 つだけ)
        void FrameLoop::RequestTrace() {
            if (!m_traceCapture.empty()) {
                Log(Channel::Sim, Level::Warning, "トレースを集めている途中なので T を無視した({})",
                    ToUtf8(m_traceCapture.front().Path().wstring()));
                return;
            }

            m_traceRequested = true;
        }

        // 最後につついたセルの周り ±TRACE_KEY_RADIUS_CELLS を、このフレームの最初の丸ごとの刻みから TRACE_KEY_TICKS 刻み。
        // 刻みの途中から始めると、その刻みの前半(記録済みの単位)が欠けるので、まだ適用を記録していない最初の刻みから
        void FrameLoop::StartRequestedTrace(SimCursor start) {
            if (!m_traceRequested)
                return;

            m_traceRequested = false;
            const uint64_t tickBegin = m_world->NextApplyTick(start.tick, start.unit);
            const uint32_t middle = m_world->ViewVolume().cellsPerSide / 2;
            const render::CellCoordinate center = m_lastPokedCell.value_or(
                render::CellCoordinate{.x = middle, .y = middle, .z = middle});
            const auto below = [](uint32_t cell) {
                return cell - std::min(cell, TRACE_KEY_RADIUS_CELLS);
            };
            const std::array<uint32_t, 3> cellMin = {below(center.x), below(center.y), below(center.z)};
            const std::array<uint32_t, 3> cellMax = {
                center.x + TRACE_KEY_RADIUS_CELLS + 1, center.y + TRACE_KEY_RADIUS_CELLS + 1,
                center.z + TRACE_KEY_RADIUS_CELLS + 1};  // 格子の外は切り詰められる

            const gpu::GraphTraceFilter filter = sim::ProbeTraceFilterForCells(
                tickBegin, tickBegin + TRACE_KEY_TICKS, cellMin, cellMax, TRACE_CAPACITY_PER_FRAME);
            const fs::path path = m_options.traceDirectory /
                                  std::format(L"trace-t{}-cell{}_{}_{}.txt", tickBegin, center.x, center.y, center.z);

            if (m_probe == nullptr) {
                Log(Channel::Sim, Level::Warning, "トレースは仮の世界だけ(新しい世界では止めた)");
                return;
            }

            m_probe->Probe().SetTraceFilter(filter);
            m_traceCapture.emplace_back(path, filter);
            Log(Channel::Sim, Level::Info, "トレースを始める: セル ({}, {}, {}) ±{}・刻み [{}, {}) → {}", center.x,
                center.y, center.z, TRACE_KEY_RADIUS_CELLS, tickBegin, tickBegin + TRACE_KEY_TICKS,
                ToUtf8(path.wstring()));
        }

        // 読み戻した記録を足す。範囲の刻みを全部読んだら書いて、GPU の範囲を無効に戻す(使っていない間の費用は 0。docs/perf.md)
        void FrameLoop::CollectTrace(const sim::ProbeFrameReadback& readback) {
            if (m_traceCapture.empty())
                return;

            TraceCapture& capture = m_traceCapture.front();
            capture.Add(readback.trace, readback.droppedTraceCount);
            if (!capture.IsComplete(m_latestHash.tick))
                return;

            const auto written = capture.Write();
            if (!written) {
                Log(Channel::Sim, Level::Error, "{}", written.error());
                m_traceWriteFailed = true;
            }

            m_traceCapture.clear();
            if (m_probe != nullptr)
                m_probe->Probe().SetTraceFilter({});
        }

        // 終わるときに、集めている途中のトレース(--trace の終わりの無い範囲・終わっていない T)を書く
        bool FrameLoop::FinishTrace() {
            if (!m_traceCapture.empty()) {
                const auto written = m_traceCapture.front().Write();
                m_traceCapture.clear();
                if (!written) {
                    Log(Channel::Sim, Level::Error, "{}", written.error());
                    return false;
                }
            }

            return !m_traceWriteFailed;
        }

        // 記録に反応表を残す: 起動時の表と、記録したコマンドの差し替えの印の版の表(版の昇順。T-0170・T-0193・ADR-0050)。
        // 中身(TableBytes)があるので、再生はパッケージのフォルダが無くても同じ表で世界を進められる
        void AttachReplayTables(save::ReplayFile& replay, const TableHotReload& tables) {
            std::set<uint64_t> versions{tables.InitialVersion()};
            for (const sim::Command& command : replay.commands) {
                if (command.type == sim::WORLD_COMMAND_TYPE_TABLE)
                    versions.insert(sim::TableCommandVersion(command));
            }

            replay.tableVersion = tables.InitialVersion();
            for (const uint64_t version : versions) {
                const auto table = tables.Find(version);
                if (!table) {
                    Log(Channel::Sim, Level::Warning, "記録: 反応表の版 {:016x} の中身を持っていない(再生で止まる)",
                        version);
                    continue;
                }

                replay.tables.push_back({.version = version,
                                         .loadOrder = table->loadOrder,
                                         .modifiedWorld = table->modifiedWorld,
                                         .content = table->tableBytes});
            }
        }

        // 記録を書き、再生の結果を出す。記録を書けない・再生が合わない(終わっていない)なら false
        bool FrameLoop::FinishReplay() {
            bool passed = true;
            if (!m_options.recordPath.empty()) {
                save::ReplayFile replay = m_recorder.Build();
                AttachReplayTables(replay, m_tableReload);
                const auto written = save::WriteReplayFile(m_options.recordPath, replay);
                if (written) {
                    Log(Channel::Sim, Level::Info, "記録: {}(コマンド {} 個、ハッシュ {} 個、反応表 {} 個)",
                        ToUtf8(m_options.recordPath.wstring()), replay.commands.size(), replay.tickHashes.size(),
                        replay.tables.size());
                } else {
                    Log(Channel::Sim, Level::Error, "記録を書けない: {}", written.error());
                    passed = false;
                }
            }

            if (m_replay.empty())
                return passed;

            const save::ReplayPlayer& player = m_replay.front();

            Log(Channel::Sim, player.Passed() ? Level::Info : Level::Error,
                "再生: {}(ハッシュ 一致 {} / 不一致 {} / 全部 {}、間に合わなかったコマンド {}{})",
                player.Passed() ? "OK" : "FAILED", player.Matches(), player.Mismatches(), player.HashCount(),
                player.LateCommands(), player.Finished() ? "" : "、最後まで進む前に終わった");
            if (player.Drifted()) {
                Log(Channel::Sim, Level::Warning,
                    "再生: ティック {} からずれた(ずれたハッシュ {} 個。機械の指紋が違うので失敗にしない。T-1516)",
                    player.DriftTick(), player.DriftedHashes());
            }

            return passed && player.Passed();
        }

    }  // namespace

    namespace {

        // 1 つの世界を窓で動かす。世界を作り直す依頼で終わったら、rebuild に窓と GPU と今の表を入れる(T-0453)
        int RunWorld(const FrameLoopOptions& options, FrameLoopParts&& parts, std::vector<LoopRebuild>& rebuild) {
            FrameLoop loop(options, std::move(parts));
            if (!loop.CreateFrameSlots()) {
                Log(Channel::Gpu, Level::Error, "描画のフレームの枠を作れない");
                return 1;
            }

            if (!loop.CreateEditor() || !loop.CreateSavePoints())
                return 1;

            const int result = loop.Run();
            if (result == 0 && loop.RebuildRequested())
                rebuild.push_back(loop.ReleaseForRebuild());

            return result;
        }

    }  // namespace

    int RunFrameLoop(const FrameLoopOptions& requested) {
        FrameLoopOptions options = requested;  // 世界の種類は再生ファイルで決まることがある
        auto parts = CreateParts(options);
        for (uint32_t rebuilds = 1;; ++rebuilds) {
            if (!parts) {
                Log(Channel::Core, Level::Error, "フレームのループを始められない: {}", parts.error());
                return 1;
            }

            std::vector<LoopRebuild> rebuild;  // 作り直す依頼で終わったら 1 つ(std::optional は tidy の警告が多い)
            const int result = RunWorld(options, std::move(*parts), rebuild);
            if (rebuild.empty())
                return result;

            parts = CreateRebuiltParts(options, std::move(rebuild.front()), rebuilds);
        }
    }

    std::expected<std::shared_ptr<const script::LoadedReactionTable>, std::string> LoadLoopReactionTable(
        const FrameLoopOptions& options) {
        return LoadWorldReactionTable(options);
    }

    sim::GpuWorldOptions NewWorldOptions(const sim::BakedReactionTable& reactionTable) {
        return {.shape = {.rootsX = NEW_WORLD_ROOTS_PER_AXIS,
                          .rootsY = NEW_WORLD_ROOTS_PER_AXIS,
                          .rootsZ = NEW_WORLD_ROOTS_PER_AXIS,
                          .refineBlocks = 0},
                .viewSpecies = sim::ProbeViewSpecies(reactionTable),
                .start = sim::GpuWorldStart::Layout,
                .boxOriginCells = {NEW_WORLD_BOX_ORIGIN_CELLS, NEW_WORLD_BOX_ORIGIN_CELLS, NEW_WORLD_BOX_ORIGIN_CELLS},
                .viewCellsPerSide = NEW_WORLD_VIEW_CELLS};
    }

}  // namespace bicameral::frame
