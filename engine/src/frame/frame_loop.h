// frame_loop.h — 窓を開き、毎フレーム「コマンドを渡して投げて Present する」だけのループを回す(T-0004・T-0012、06 §4)。
//
// CPU は View と Controller(D-107): 窓の入力をコマンドにし、記録済みのリストを投げ、Present する。世界の状態には触れない。
//   - シミュは compute キュー、描画は direct キュー。キューの間の同期は GPU のフェンスだけ(Queue::GpuWait)。
//   - シミュは 1 フレームの予算ぶんの「単位」だけを投げ、その後ろに描画を投げる(ADR-0011)。刻みはフレームをまたいでよい。
//     単位の数は SimScheduler が、読み戻した単位ごとの GPU 時間と描画の GPU 時間から決める(重いと世界が遅くなる。D-202)。
//   - 描画のリストは作るときに 1 度だけ記録して使い回す。シミュのリストはフレームの枠ごとに毎フレーム記録する(sim/probe_sim)。
//   - GPU → CPU は待たない読み戻し(イベント・刻みごとの状態のハッシュ・デバッグの出力・タイムスタンプ)。フェンスが進んでいた分だけ読む。
//   - 窓の操作はコマンド(適用する刻みつき)になり、GPU のコマンドキューで自分の刻みまで待つ(06 §3)。
//     --record でコマンドの列と刻みごとのハッシュを再生ファイルに書き、--replay でそれを流して同じハッシュ列になるかを確かめる(15 §2)。
// 窓の入力は render/debug_view_controller がカメラ・表示の切り替え・つつくセル・トレースの依頼(T)に振り分ける(T-0015・T-0088)。
// カメラとトレースは世界に入らない。
// 今の世界は仮のもの(sim/probe_sim。クリックした所が熱くなって広がる)。中身は T-0005 以降で本物に。
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "core/aliases.h"
#include "gpu/device.h"
#include "gpu/graph_trace.h"
#include "render/debug_view_controller.h"
#include "save/replay_file.h"
#include "script/reaction_table_loader.h"

namespace bicameral::sim {
    struct GpuWorldOptions;
}  // namespace bicameral::sim

namespace bicameral::frame {

    // 連鎖のトレースの容量(1 フレームに GPU が書ける記録。1 MiB)。範囲を実行中に変えるので、いつも確保しておく(T-0088)
    inline constexpr uint32_t TRACE_CAPACITY_PER_FRAME = 1u << 16;

    // FrameLoopOptions::savePoints の既定(--editor なら DEFAULT_EDITOR_SAVE_POINTS、でなければ 0)
    inline constexpr uint32_t AUTO_SAVE_POINTS = UINT32_MAX;
    inline constexpr uint32_t DEFAULT_EDITOR_SAVE_POINTS = 6;
    inline constexpr uint32_t MAX_SAVE_POINTS = 64;
    // 刻み 0 の保存点の番号(T-0411・D-474)。保存点を使うなら、--save-points の数とは別に 1 つ足し、捨てない
    // (起動直後の筆の運びも元に戻せる。巻き戻しのパネルから最初の状態へも戻れる)。反応表を差し替えると、ほかと同じく捨てる
    inline constexpr uint32_t TICK_ZERO_SAVE_SLOT = 0;
    // --editor の生の起動(再生でない)は、プレイを始めた刻みの保存点をもう 1 つ足す(最後の番号。やめるとここへ戻る。T-0497・D-491)

    struct FrameLoopOptions {
        // --- フレームの進め方 ---
        uint32_t frameLimit = 0;         // 0 なら窓を閉じるまで。自動の確認(job.py run)では有限にする
        bool vsync = true;               // false なら待たずに Present(対応していれば tearing)
        uint32_t maxFrameLatency = 2;    // CPU が GPU より先に進めるフレームの数(2〜3)
        uint32_t targetFps = 60;         // 重いときに描画が保つ fps(ADR-0011。30 以上)
        bool renderHighPriority = true;  // 描画のキューの優先度を HIGH にする
        // シミュと描画を GPU の上で重ねない(--sim-on-direct。2 つのキューを交互に待たせる = 同じキューに積むのと同じ並び。
        // 重なりの計器と比べる用。世界の結果は変えない。T-1643・ADR-0645)
        bool simOnDirect = false;
        // 前の投げ方・読み方に戻す(比べる用。世界の結果は変えない。T-1644・ADR-0651):
        // simFirst = シミュを先に投げてから描画(--sim-first。既定は描画を先に)・
        // simBudgetStretched = 単位の時間を描画と重なったかを見ずに見積もりへ・予算に描画の陰の分を足さない(--sim-budget-stretched)
        bool simFirst = false;
        bool simBudgetStretched = false;
        // 静かなフレームにシミュを現実の時間より先に進めてよいティックの数(--sim-lead。0〜2・既定 2。描画はティックの間を補間する。
        // 先に進めた分は入力の遅れになる。世界の結果は変えない。T-1575・D-745・ADR-0621)
        uint32_t simLeadTicks = 2;

        // --- 世界の時間の速さ(作り手が決める。T-1578・D-754・frame/world_speed.h)---
        // 起動の時の速さ(--world-speed。0 = 止める・< 1 = スロー・> 1 = 早送り)。世界の結果は変えない(ティックの中身は同じ)
        double worldSpeed = 1.0;
        // 決まったフレームで速さを 0 → 0.25 → 2 → 1 と変え、止めている間ティックが進まないかを確かめる(--auto-world-speed。
        // --replay と一緒に流せば、速さを変えてもハッシュ列が記録と同じかも確かめる)
        bool autoWorldSpeed = false;

        // --- 重さの試験(R-LOOP-2)---
        uint32_t simLoad = 0;   // 1 刻みに足す繰り返し(0 なら無し)
        uint32_t simSplit = 1;  // 何個の単位に分けるか
        // 重さを足すティックを間引く(T-1593。山を作る): 0 なら毎ティック・P なら tick % P < simLoadBurst のティックだけ(仮の世界だけ)
        uint32_t simLoadPeriod = 0;
        uint32_t simLoadBurst = 1;

        // --- 描画の質(T-1576・D-745。frame/render_quality)---
        int32_t renderQuality = -1;     // 段を固定する(--render-quality <n>。比べる時。-1 = 重い時だけ自動で下げる)
        uint32_t renderLoad = 0;        // 試験用の描画の負荷(--render-load <n>。見る体積の読んだセルごとに n 回の計算)
        uint32_t renderLoadFrames = 0;  // その負荷を掛けるフレームの数(--render-load-frames。0 = ずっと)
        // 画質優先のモード(--quality-mode): 描画 30 fps・シミュ 60 Hz(1 フレーム 2 ティック。D-745)。targetFps も 30 にする
        bool qualityMode = false;

        // --- 入力・記録・再生 ---
        bool autoClick = false;  // 自動でクリックを入れる(人がいない自動の確認でイベントの流れを通す)
        bool autoPush = false;   // 決まったフレームで積み木を押す(人がいない確認で押すコマンドの流れを通す。T-0098)
        // 最初のフレームに 1 回だけ木箱の壁に火をつける。最初に投げる刻み(0)に載るので、どの実行でも世界が同じ(T-0025)
        bool autoIgnite = false;
        fs::path recordPath;  // 空でなければ、終わるときに再生ファイルを書く
        fs::path replayPath;  // 空でなければ、この再生ファイルのコマンドで進めてハッシュを突き合わせる
        // 機械の指紋が違う記録でもハッシュのずれを失敗にする(--replay-strict。既定は知らせるだけ。T-1516・D-709)
        bool replayStrict = false;
        fs::path screenshotPath;  // 空でなければ、最後のフレーム(frameLimit)か screenshotTick の画面を BMP に書く
        // あれば、その刻みの始めで世界を止め、S(その刻み) を描いたフレームを写して終える(決まった画面。画像の比較。T-0025)。
        // frameLimit はそこまでの上限になる(届かなければ失敗)
        std::optional<uint64_t> screenshotTick;

        // --- 連鎖のトレース(T-0087・T-0088。frame/trace_capture.h)---
        // 空でなければ、起動時から trace の範囲を集め、範囲の刻みが終わったら(終わりが無ければ終わるときに)刻みごとの木にして書く
        fs::path tracePath;
        gpu::GraphTraceFilter
            trace;                // その範囲(場所の箱はブロックの座標。main が --trace-ticks・--trace-cells から作る)
        fs::path traceDirectory;  // 窓の T で集めたトレースを書くフォルダ(main の既定は exe の横の traces/)
        bool autoTrace = false;   // 決まったフレームで T を押す(人がいない確認で T の流れを通す)

        // --- 物理(T-0098)---
        bool physics =
            true;  // 表の世界の組み立ての物〔積み木。sim::MakeLayoutPhysicsScene〕を入れる。Shift + 左クリックで押す
        // CPU の物理(sim::PhysicsWorld)を並べて走らせ、刻みごとの物のハッシュを突き合わせる(--check-physics。調べる用)
        bool checkPhysics = false;
        bool physicsComputeBroadphase = false;  // 広域の選別を Compute で(--physics-compute。比べる用)

        // --- エディタ(T-0023。editor/)---
        bool editor = false;  // 窓に ImGui のパネル(時間の操作・状態の表示)を重ねる(--editor)
        bool autoTime =
            false;  // 決まったフレームで止める・1 刻み・速さを操作し、止まったか・1 刻みずつ進んだかを確かめる(--auto-time)

        bool
            autoLab = false;  // 実験室で木を置いて火を付け、GPU と CPU の一致と記録の再生を確かめる(--auto-lab。T-0142)
        // 実験室の計器のグラフが CPU の値と一致・保存点から条件を 1 つ足した 2 つの実験を比べる(--auto-lab-compare。T-0221)
        bool autoLabCompare = false;
        // パッケージ(--packages の写し)の反応表を壊す → 古い表のまま → 直す → 差し替わる → 30 刻み流して終える(--auto-reload。
        // --editor なしでもよい〔T-0243〕。--record で記録し、別の起動の --replay でハッシュ列を確かめる。frame/auto_reload。T-0195)
        bool autoReload = false;
        // --auto-reload で、速度の書き換えの後にオゾンを足す・消す段も確かめる(--species-remap。T-0242)。エディタのホットリロードは
        // これと関係なく、物質を足す・消す表も名前で付け替えて当てる(既定で Remap。T-0266・ADR-0065)
        bool speciesRemap = false;
        // --auto-reload で、速度を直す時に環境(combustion_test/environment.luau)の重力も月の値にする(環境の値のホットリロード。
        // 差し替えの刻みから物理の重力が替わる。--check-physics と一緒に。T-0444)
        bool autoReloadEnvironment = false;
        // 反応表のパネルで木の燃焼の速さを書き戻す → 当たる → 戻す → 元の版に戻って終える(--auto-table-edit。--editor と
        // --packages の写しと一緒に。editor/reaction_table_panel。T-0219)
        bool autoTableEdit = false;
        // 環境ミキサーで標準パッケージを全部足す → 当たる → 元素を外す → 初めの表に戻って終える(--auto-mixer。--editor と
        // ブランクの世界で。editor/mixer_panel。T-0452)
        bool autoMixer = false;
        bool autoRebuild = false;  // 環境ミキサーで足して世界を作り直す確かめ(--auto-rebuild。T-0453)
        // 刻み 60 で今の世界の写しを取り 600 刻み早送りし、写しの刻みごとのハッシュが本物と同じかを確かめる(--auto-copy。
        // --editor と一緒に。--record で記録し、別の起動の --replay で本物が変わらないことを確かめる。T-0412)
        bool autoCopy = false;
        // エディタの遊びの指標が起動の初めに表の指標を全部測り終え、全部測れたかを確かめる(--auto-metrics。--editor と一緒に。
        // --record で記録し、別の起動の --replay で本物が変わらないことを確かめる。T-0432)
        bool autoMetrics = false;
        // 筆で木を置く・木炭を足す・格子からはみ出す・当たらない値を投げ、木に火を付ける。当たるはずの置くコマンドが全部 GPU で
        // 当たったかを確かめる(--auto-place。--editor と一緒に。--record で記録し、別の起動の --replay でハッシュ列を確かめる。T-0222)
        bool autoPlace = false;
        // 起動してすぐプレイを押す(--play。--editor の起動は止まった編集の状態から始まる。窓の試験で世界を動かす時に。T-0497・D-491)
        bool play = false;
        // 編集の状態で置く → 元に戻す・やり直す → プレイ → プレイ中に置く → やめるでプレイ前の世界に戻るかを確かめる
        // (--auto-play。--editor と --world sample と一緒に。--record で記録し、別の起動の --replay でハッシュ列を確かめる。T-0497)
        bool autoPlay = false;
        // --auto-play の表の手順(--auto-play-table。--packages の写しの表を編集の状態とプレイ中に書き換え、表の差し替えを編集として
        // 扱えているか〔時間を進めずに当たる・元に戻す・やめるとファイルの表〕を確かめる。T-0548)
        bool autoPlayTable = false;
        // 編集の状態で置く → 元に戻す・やり直す → プレイ → プレイ中に置く → やめるでプレイ前の世界に戻るかを確かめる
        // (--auto-play。--editor と --world sample と一緒に。--record で記録し、別の起動の --replay でハッシュ列を確かめる。T-0497)

        // --- 巻き戻し(保存点 + 再生。T-0143・ADR-0036)---
        // 保存点の数(VRAM に 1 つ約 33 MiB。0 なら巻き戻さない)。1 以上なら刻み 0 の保存点を別に 1 つ足す(T-0411)
        uint32_t savePoints = AUTO_SAVE_POINTS;
        uint64_t saveIntervalTicks = 120;  // 何刻みごとに写すか(その倍数の刻みの境界で写す)
        bool autoRewind = false;           // 保存点が 2 つできたら古い方へ 1 回戻す(人がいない確認。--auto-rewind)

        // --- 世界のデータ(T-0157・ADR-0033)---
        // どの世界で起動するか(--world。T-0371): 既定はブランクの世界(D-455。セルは全部空・積み木なし・表は --packages が無ければ空)。
        // サンプルの世界(D-456)は空気の中の木箱と積み木と試験の表(combustion_test)。--replay のときは再生ファイルの世界にする
        save::ReplayWorld world = save::ReplayWorld::Blank;
        // 新しい世界(sim/gpu_world。--new-world・仮。R-7・T-1500)で動かす。中身(world)とは別の軸。
        // --replay のときは版 3 の再生ファイルの世界の作りにする(T-1516。版 1・2 の記録はこの値のまま)
        bool newWorld = false;
        // 新しい世界に物(表の世界の組み立ての積み木)を持たせる(--new-world-objects・仮。T-1685 = T-1641 段 a・ADR-0659)。
        // 既定は持たない(段 b で押す・重力の差し替えが入るまで。物の無い新しい世界のハッシュは前と同じ)
        bool newWorldObjects = false;
        // 反応表のパッケージのフォルダ(直下のフォルダが 1 つずつパッケージ。--packages)。サンプルの世界は空なら exe の横の data/packages
        // (ゲーム本体が要る)。ブランクの世界は空なら何も読まない(空の表)、渡せば全部を読む。どちらもゲーム本体は
        // マニフェストに game = true と書いたパッケージ(ブランクでは無くてもよい = 全部 Mod。T-0557・ADR-0250)
        fs::path packageRoot;
        // 足す標準パッケージ(--mix・環境ミキサー。exe の横の data/standard の名前。依存も書く。T-0373・ADR-0183)。
        // 世界の表は packageRoot のもの(ブランクで --packages が無ければ無し)にこれを足して読む
        std::vector<std::string> mix;

        // --- 表示と GPU ---
        render::DebugViewSettings view;   // 最初のデバッグ表示(T-0015)
        render::OrbitCameraState camera;  // 最初のカメラ
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
    };

    // 終了コード: 0 = 正常、1 = 失敗(作れない・デバイスの喪失・debug layer のエラー・再生のハッシュの不一致・記録を書けない)
    int RunFrameLoop(const FrameLoopOptions& options);

    // 世界の反応表を --packages・--mix・--world から読む(フレームのループが起動時に読むのと同じ。--measure-metrics も使う。T-0432)
    [[nodiscard]] std::expected<std::shared_ptr<const script::LoadedReactionTable>, std::string> LoadLoopReactionTable(
        const FrameLoopOptions& options);

    // 新しい世界(--new-world)の形(窓の世界・スナップショットの写し・遊びの指標・坂の計器 --slope-gauge が同じ形を使う。T-1529・T-1608)。
    // 型は sim/gpu_world.h(呼ぶ側が読む)
    [[nodiscard]] sim::GpuWorldOptions NewWorldOptions(const sim::BakedReactionTable& reactionTable);

}  // namespace bicameral::frame
