// Bicameral Engine — ランタイムの入口。
//
// 引数が無ければ窓を開いてフレームのループを回す(frame/frame_loop.h。T-0004・T-0012)。
//   bicameral --caps                 GPU の対応状況を表示して終了
//   bicameral --measure-metrics      窓を開かずに遊びの指標(パッケージの分類 play_metrics)を全部測り、前の版との差を出して終了
//                                    (--packages・--mix・--world・--no-physics・--warp が効く。T-0432・ADR-0206)
//   --metrics-baseline <file>        前の版の値のファイル(--measure-metrics と。無いファイルは「前の版なし」)
//   --metrics-save                   測った値で --metrics-baseline を書き直す
//   bicameral --slope-gauge <刻み>   窓を開かずに遊びの指標の場面を新しい世界の CPU の参照で流し、反応が坂を上った量を刻みごとに数えて
//                                    ログに出して終了(開発ビルドの坂の計器。場面ごとに <刻み> まで。T-0518・ADR-0230)
//   --frames <n>                     n フレームで終える(自動の確認用。既定は窓を閉じるまで)
//   --no-vsync                       垂直同期を待たずに Present する
//   --latency <2|3>                  CPU が GPU より先に進めるフレームの数(既定 2)
//   --target-fps <f>                 重いときに描画が保つ fps(ADR-0011。30〜1000、既定 60)。予算 = 1000 / f − 描画 − 余裕
//   --sim-lead <n>                   静かなフレームにシミュを現実の時間より n ティック先まで進める(0〜2、既定 2。描画はティックの間を
//                                    補間する。先に進めた分は入力の遅れになる。結果は変えない。T-1575・D-745)
//   --sim-load <n>                   重さの試験: 刻みに結果に入らない計算を n 回足す(世界が遅くなるのを見る。D-202)
//   --sim-split <k>                  重さの試験を k 個の単位に分ける(1 フレームに予算ぶんの単位だけ投げる。既定 1)
//   --sim-load-period <p>            重さの試験を p ティックごとの山にする(tick % p < --sim-load-burst のティックだけ重い。既定 0 = 毎ティック。
//   --sim-load-burst <b>             仮の世界だけ。割れた瞬間のような山をならせるかの測り。T-1593。b の既定 1)
//   --render-quality <n>             描画の質の段を固定する(0 = いちばん良い。既定は重い時だけ自動で下げて戻す。T-1576・D-745。
//                                    --screenshot-tick の時の既定は 0 に固定 = 写す絵が重さで変わらない。T-1625)
//   --render-load <n>                試験用の描画の負荷: 見る体積の読んだセルごとに n 回の計算を足す(絵は変えない。段を下げると減る)
//   --render-load-frames <n>         その負荷を最初の n フレームだけ掛ける(負荷が去ると段が戻るかの確かめ。0 = ずっと)
//   --quality-mode                   画質優先のモード: 描画 30 fps・シミュ 60 Hz(1 フレーム 2 ティック。--target-fps 30 も含む。D-745)
//   --render-normal                  描画のキューの優先度を NORMAL にする(既定 HIGH。比較用)
//   --sim-on-direct                  シミュと描画を GPU の上で重ねない(2 つのキューを交互に待たせる。重なりの計器と比べる用。
//                                    結果は変えない。T-1643・ADR-0645)
//   --sim-first                      シミュを先に投げてから描画を投げる(前の順。既定は描画を先に。比べる用。T-1644・ADR-0651)
//   --sim-budget-stretched           シミュの予算を前の読み方で(描画と重なって伸びた単位の時間も見積もりに使い、描画の陰で進む分を
//                                    予算に足さない。比べる用。結果は変えない。T-1644・ADR-0651)
//   --world-speed <x>                作り手が決める世界の時間の速さ(0 = 止める・0.25 = スロー・2 = 早送り。0 か 1/64〜16。既定 1。
//                                    結果は変えない。早送りは 1 ティックの予算が ÷ 速さになる。T-1578・D-754)
//   --auto-click                     決まった場所を自動でクリックする(人がいない確認でイベントの流れを通す)
//   --auto-push                      60 フレーム目に積み木の 5 段目を押す(人がいない確認で押すコマンドの流れを通す。T-0098)
//   --auto-ignite                    最初のフレームに木箱の壁に 1 回だけ火をつける(最初の刻みに載るので、どの実行でも同じ世界。
//                                    --screenshot-tick の画像の比較用。T-0025)
//   --no-physics                     仮の世界に物理(積み木)を入れない(既定は入れる。窓では Shift + 左クリックで押す。T-0098)
//   --check-physics                  CPU の物理を並べて走らせ、刻みごとの物のハッシュを突き合わせる(調べる用)
//   --physics-compute                物理の広域の選別を Compute で(既定は Work Graph。比べる用)
//   --record <path>                  窓の操作(コマンド)と刻みごとのハッシュを再生ファイルに書く(終わるとき。save/replay_file)
//   --replay <path>                  再生ファイルのコマンドで世界を進め、刻みごとのハッシュを突き合わせる。
//                                    最後のハッシュまで確かめたら終わる(全部一致で 0、違えば 1)。窓のクリックは無視する。
//                                    版 3 の記録(T-1516)は記録した機械の指紋を持ち、今の機械と違えばずれを失敗にせず
//                                    「ティック t からずれた」を出す(0 で終わる。D-709)。世界の作り(--new-world)も記録から決まる
//   --replay-strict                  --replay で、機械の指紋が違っても今まで通りハッシュのずれを失敗にする(T-1516)
//   --view <volume|mip|slice>        最初のデバッグ表示(既定 volume。窓では 1・2・3 で切り替え。render/debug_view_controller.h)
//   --camera <yaw>,<pitch>,<距離>    最初のカメラ(度・度・セル。既定 35,25,150。0,0,80 で z = 32 の面を正面から)
//   --screenshot <path>              最後のフレームを BMP に書く(--frames と一緒に使う。render/screenshot.h)
//   --screenshot-tick <t>            刻み t の始めで世界を止め、S(t) を描いた画面を --screenshot に書いて終える(決まった画面。
//                                    画像の比較用。--frames はそこまでの上限。tools/image_compare。T-0025)
//   --trace <path>                   伝導の連鎖のトレースを刻みごとの木にして、終わるときに書く(sim/probe_trace.h。T-0087)
//   --trace-ticks <始め>:<終わり>    トレースする刻み [始め, 終わり)(既定: 全部)
//   --trace-cells <x,y,z>:<x,y,z>    トレースするセルの箱 [最小, 最大)(既定: 全部。そのセルを含むブロックを記録する)
//   --trace-dir <path>               窓の T で集めたトレースを書くフォルダ(既定: exe の横の traces/。T-0088)
//   --auto-trace                     30 フレーム目に T を押す(人がいない確認で T の流れを通す。--auto-click と一緒に)
//   --editor                         エディタの殻(ImGui の時間の操作・状態の表示)を重ねる(T-0023)。起動は止まった編集の状態
//                                    (F5 / Space = プレイ・Esc = やめる〔プレイ前の世界へ戻る〕・プレイ中の Space = 一時停止・N = 1 刻み。
//                                    再生〔--replay〕はプレイのまま。T-0497・D-491)
//   --play                           起動してすぐプレイを押す(--editor で世界を動かしたい時・窓の試験。T-0497)
//   --auto-play-table                --auto-play の表の手順(--packages の写しの表を書き換える。表の差し替えを編集として扱う。T-0548)
//   --auto-play                      編集の状態で置く → 元に戻す・やり直す → プレイ → プレイ中に置く → やめるで戻るかを確かめる
//                                    (--editor と --world sample と一緒に。--record と使い、--replay でハッシュ列を確かめる。T-0497)
//   --auto-time                      決まったフレームで止める・1 刻み・速さを操作し、止まった・1 刻みずつ進んだかを確かめる(T-0023)
//   --auto-world-speed               決まったフレームで世界の時間の速さを 0 → 0.25 → 2 → 1 と変え、止めている間ティックが進まないかを
//                                    確かめる(--replay と一緒なら、速さを変えてもハッシュ列が同じかも。T-1578)
//   --save-points <n>                巻き戻しの保存点の数(--editor の既定は 6。0 なら巻き戻さない。1 つ約 33 MiB の VRAM。T-0143)。
//                                    1 以上なら刻み 0 の保存点を別に 1 つ足す(捨てない。起動直後の筆の運びも戻せる。T-0411)
//   --save-interval <t>              保存点へ写す間隔(刻み。既定 120)
//   --auto-rewind                    保存点が 2 つできたら、古い方(刻み 0)へ 1 回巻き戻す(人がいない確認。--replay と一緒にハッシュ列を確かめる。
//                                    --auto-reload となら最初に反応表を差し替えた後の保存点へ。T-0299)。保存点の無い世界(--new-world)では、
//                                    筆の元に戻すと巻き戻しを頼み、理由つきで断られるかを確かめる(T-1501)
//   --world <blank|sample>           どの世界で起動するか(T-0371・D-455・D-456。既定は blank)。blank = ブランクの世界
//                                    (セルは全部空・積み木なし・表は --packages が無ければ空)。sample = サンプルの世界(空気の中の木箱・積み木・
//                                    試験の表 combustion_test)。木箱・積み木・試験の表を使う --auto-* は sample と一緒に使う。
//                                    --replay のときは再生ファイルの世界(引数は見ない)
//   --new-world                      新しい世界(sim/gpu_world。仮の名前。R-7・T-1500)で動かす。中身は --world のまま(組み立てから)。
//                                    箱 32³ セルを世界のセル 16〜47 に置き、見る体積は箱そのもの(32³。T-1501)。
//                                    反応 + 熱の伝導だけ(流れ・物はまだ。保存点・巻き戻し・元に戻すは R-8a・T-1512 から)。
//                                    版 3 の再生ファイルは世界の作りを持つので、--replay の時は要らない(T-1516。版 1・2 の記録は付ける)
//   --new-world-objects              --new-world に物(表の世界の組み立ての積み木。sim/gpu_physics)を持たせる(仮。T-1685 = T-1641 段 a・
//                                    ADR-0659)。物は刻む単位で 1 刻み進み、ハッシュ・セーブポイント・早送りに入る。押す・重力の差し替え・
//                                    物とセルの間はまだ(段 b・c)。再生ファイルは世界の作り(新しい世界 + 物)を持つ
//   --packages <path>                反応表のパッケージのフォルダ(直下のフォルダが 1 つずつパッケージ。sample の既定: exe の横の
//                                    data/packages)。ゲーム本体はマニフェストに game = true と書いたもの(sample は必須・blank は
//                                    無ければ全部 Mod。T-0557)。場面は --packages data/scenes/<場面>(ADR-0240)。
//                                    読めない・検査で落ちたら起動しない。script/reaction_table_loader.h。T-0157)
//   --mix <name,...>                 標準パッケージ(exe の横の data/standard)を世界に足す(環境ミキサーと同じ。依存も書く。
//                                    例 real_elements,real_matter,real_reactions,earth_environment,earth_air。T-0373・D-457)
//   --auto-lab                       実験室の箱に木を置いて火を付け、GPU と CPU の一致と記録の再生を確かめる(--editor と一緒に。T-0142)
//   --auto-lab-compare               実験室の計器のグラフが CPU の値と一致し、保存点から条件を 1 つ足した 2 つの実験を比べられるか
//                                    確かめる(--editor と一緒に。T-0221)
//   --auto-reload                    --packages の写しの反応表を壊す → 古い表のまま → 直す → 差し替わる → 30 刻みで終える
//   --species-remap                  --auto-reload で、物質を足す・消す表の段(オゾンを足す・消す)も確かめる(T-0242。ホットリロードは
//                                    エディタでも通常の起動でも既定で物質を足す・消す表も当てる。D-438・T-0266)
//                                    (--auto-reload は --editor なしでもよい〔T-0243〕。--record と使い、--replay でハッシュ列を確かめる。T-0195)
//   --auto-reload-environment        --auto-reload で、速度を直す時に環境の重力も月の値にする(差し替えの刻みから物理の重力が替わる。
//                                    --check-physics と一緒に。T-0444)
//   --auto-place                     筆で置く・足す・はみ出す・当たらない値を投げて火を付け、当たるはずの置くコマンドが全部
//                                    当たったかを確かめる(--editor と一緒に。T-0222)
//   --auto-table-edit                反応表のパネルで --packages の写しの木の燃焼の速さを書き戻す → 当たる → 戻す → 元の版で終える
//                                    (--editor と一緒に。T-0219)
//   --auto-mixer                     環境ミキサーで標準パッケージを全部足す → 当たる → 元素を外す(全部外れる)→ 初めの表で終える
//                                    (--editor と一緒に。ブランクの世界で。T-0452)
//   --auto-rebuild                   環境ミキサーで空気で満たす(と依存)を足す → 当たる → 世界を作り直す → 作り直した世界が
//                                    --mix で起動したのと同じ表で 60 刻み進んだら終える(--editor と一緒に。--record は作り直した所から。T-0453)
//   --auto-copy                      刻み 60 で世界の写しを取り 600 刻み早送りして、写しのハッシュが本物と同じかを確かめる
//                                    (--editor と一緒に。T-0412)
//   --auto-metrics                   エディタの遊びの指標が起動の初めに表の指標を全部測り終え、全部測れたかを確かめる
//                                    (--editor と一緒に。T-0432)
//   --warp                           WARP(ソフトウェアの D3D12)で走らせる
//   --log-dir <path>                 ログファイルの置き場所(既定: exe の横の logs/。ADR-0006)
//   --log-level <trace|debug|info|warning|error|fatal>
//                                    これより軽いログを捨てる(既定: Debug ビルドは debug、Release は info)
//
// 引数は wmain で UTF-16 のまま受け取る(main の char** は ANSI コードページなので日本語のパスが壊れる)。
// 終わるときは必ず SingletonFinalizer::Finalize() を通す(ログを最後に閉じ、ファイルへ書き出すため)。
#include <crtdbg.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <span>
#include <string_view>

#include "common/probe_sim.hlsli"
#include "core/aliases.h"
#include "core/log.h"
#include "core/log_sinks.h"
#include "core/paths.h"
#include "core/singleton.h"
#include "core/unicode.h"
#include "frame/frame_loop.h"
#include "frame/play_metric_cli.h"
#include "frame/sim_scheduler.h"
#include "frame/slope_gauge_cli.h"
#include "frame/world_speed.h"
#include "platform/caps.h"
#include "script/standard_packages.h"
#include "sim/probe_trace.h"

namespace {

    using namespace bicameral;

    struct Options {
        bool runCaps = false;
        bool measureMetrics = false;   // --measure-metrics(T-0432)
        uint32_t slopeGaugeTicks = 0;  // --slope-gauge <刻み>(0 = しない。T-0518)
        frame::PlayMetricCommandOptions metrics;
        frame::FrameLoopOptions frameLoop;
        fs::path logDirectory;  // 空なら DefaultLogDirectory()
        Level logLevel = Level::Info;
        bool hasLogLevel = false;

        // --- 連鎖のトレースの範囲(--trace-ticks・--trace-cells。ParseOptions の最後に frameLoop.trace にする)---
        std::array<uint64_t, 2> traceTicks = {0, UINT64_MAX};
        std::array<uint64_t, 6> traceCells = {
            0, 0, 0, sim::PROBE_GRID_SIZE, sim::PROBE_GRID_SIZE, sim::PROBE_GRID_SIZE};
    };

    // --- コマンドライン ---

    // 10 進の整数。範囲外・数でなければ std::nullopt
    std::optional<uint32_t> ParseCount(std::wstring_view text, uint32_t maximum) {
        uint32_t value = 0;
        const std::string utf8 = ToUtf8(text);
        const auto [end, error] = std::from_chars(utf8.data(), utf8.data() + utf8.size(), value);
        if (error != std::errc{} || end != utf8.data() + utf8.size() || value > maximum)
            return std::nullopt;

        return value;
    }

    // 世界の時間の速さ(--world-speed。10 進の小数。0 か frame::MIN_WORLD_SPEED〜MAX_WORLD_SPEED。T-1578)
    std::optional<double> ParseWorldSpeed(std::wstring_view text) {
        double value = 0.0;
        const std::string utf8 = ToUtf8(text);
        const auto [end, error] = std::from_chars(utf8.data(), utf8.data() + utf8.size(), value);
        if (error != std::errc{} || end != utf8.data() + utf8.size() || !frame::IsValidWorldSpeed(value))
            return std::nullopt;

        return value;
    }

    // "a:b" や "x,y,z:x,y,z" のような 10 進の整数の並び(区切りは , か :)。数が N 個でなければ std::nullopt
    template <size_t N>
    std::optional<std::array<uint64_t, N>> ParseNumbers(std::wstring_view text) {
        const std::string utf8 = ToUtf8(text);
        std::array<uint64_t, N> values{};
        const char* cursor = utf8.data();
        const char* end = utf8.data() + utf8.size();

        for (size_t index = 0; index < N; ++index) {
            const auto [next, error] = std::from_chars(cursor, end, values[index]);
            if (error != std::errc{})
                return std::nullopt;

            const bool last = index + 1 == N;
            if (last ? next != end : (next == end || (*next != ',' && *next != ':')))
                return std::nullopt;

            cursor = next + 1;
        }

        return values;
    }

    // トレースの範囲の引数(--trace-ticks・--trace-cells)
    std::expected<void, std::string> ParseTraceRange(std::wstring_view argument, std::wstring_view text,
                                                     Options& options) {
        if (argument == L"--trace-ticks") {
            const auto ticks = ParseNumbers<2>(text);
            if (!ticks || (*ticks)[0] >= (*ticks)[1])
                return std::unexpected(std::format("--trace-ticks の値が不正: {}(例: 10:20)", ToUtf8(text)));

            options.traceTicks = *ticks;

            return {};
        }

        const auto cells = ParseNumbers<6>(text);
        const bool ordered = cells && (*cells)[0] < (*cells)[3] && (*cells)[1] < (*cells)[4] &&
                             (*cells)[2] < (*cells)[5];
        if (!ordered)
            return std::unexpected(std::format("--trace-cells の値が不正: {}(例: 0,0,28:64,64,36)", ToUtf8(text)));

        options.traceCells = *cells;

        return {};
    }

    // --trace のときだけ、範囲をフレームのループのトレースの範囲にする(セルの箱 → ブロックの座標の箱)
    void ApplyTraceRange(Options& options) {
        if (options.frameLoop.tracePath.empty())
            return;

        const auto cell = [&options](size_t index) {
            return static_cast<uint32_t>(std::min<uint64_t>(options.traceCells[index], sim::PROBE_GRID_SIZE));
        };

        options.frameLoop.trace = sim::ProbeTraceFilterForCells(
            options.traceTicks[0], options.traceTicks[1], {cell(0), cell(1), cell(2)}, {cell(3), cell(4), cell(5)},
            frame::TRACE_CAPACITY_PER_FRAME);
    }

    // "yaw,pitch,距離"(小数でよい)。距離は正
    std::optional<render::OrbitCameraState> ParseCamera(std::wstring_view text) {
        const std::string utf8 = ToUtf8(text);
        std::array<float, 3> values{};
        const char* cursor = utf8.data();
        const char* end = utf8.data() + utf8.size();

        for (size_t index = 0; index < values.size(); ++index) {
            const auto [next, error] = std::from_chars(cursor, end, values[index]);
            if (error != std::errc{})
                return std::nullopt;
            const bool last = index + 1 == values.size();
            if (last ? next != end : (next == end || *next != ','))
                return std::nullopt;

            cursor = next + 1;
        }

        if (!(values[2] > 0.0f))
            return std::nullopt;

        render::OrbitCameraState camera;
        camera.yawDegrees = values[0];
        camera.pitchDegrees = values[1];
        camera.distance = values[2];

        return camera;
    }

    // --world <blank|sample>(T-0371。既定 blank = D-455)
    std::expected<save::ReplayWorld, std::string> ParseWorld(std::wstring_view text) {
        if (text == L"blank")
            return save::ReplayWorld::Blank;

        if (text == L"sample")
            return save::ReplayWorld::Sample;

        return std::unexpected(std::format("--world は blank か sample: {}", ToUtf8(text)));
    }

    // 表示の引数(--view・--camera・--screenshot)
    std::expected<void, std::string> ParseViewOption(std::wstring_view argument, std::wstring_view text,
                                                     frame::FrameLoopOptions& loop) {
        if (argument == L"--screenshot") {
            loop.screenshotPath = text;
            return {};
        }

        if (argument == L"--view") {
            if (render::ParseDebugViewMode(ToUtf8(text), loop.view.mode))
                return {};
            return std::unexpected(std::format("--view の値が不正: {}(volume・mip・slice)", ToUtf8(text)));
        }

        const auto camera = ParseCamera(text);
        if (!camera)
            return std::unexpected(std::format("--camera の値が不正: {}(例: 35,25,150)", ToUtf8(text)));

        loop.camera = *camera;

        return {};
    }

    // 描画の質の段と試験用の描画の負荷の上限(T-1576。段は frame/render_quality の数より大きければ最後の段)
    constexpr uint32_t MAX_RENDER_QUALITY = 15;
    constexpr uint32_t MAX_RENDER_LOAD = 100000;

    // 目標 fps の範囲(ADR-0011: 30 より下げない)
    constexpr uint32_t MIN_TARGET_FPS = 30;
    constexpr uint32_t MAX_TARGET_FPS = 1000;

    // フレームのループの値つきの引数(--frames・--latency・--target-fps・--sim-lead・--sim-load・--sim-split・--screenshot-tick)
    std::expected<void, std::string> ParseFrameLoopCount(std::wstring_view argument, std::wstring_view text,
                                                         frame::FrameLoopOptions& loop) {
        const uint32_t maximum = argument == L"--latency"          ? 3u
                                 : argument == L"--target-fps"     ? MAX_TARGET_FPS
                                 : argument == L"--sim-lead"       ? frame::MAX_LEAD_TICKS
                                 : argument == L"--sim-load"       ? sim::PROBE_BUSY_ITERATIONS_LIMIT
                                 : argument == L"--sim-split"      ? sim::PROBE_MAX_BUSY_PIECES
                                 : argument == L"--render-quality" ? MAX_RENDER_QUALITY
                                 : argument == L"--render-load"    ? MAX_RENDER_LOAD
                                                                   : UINT32_MAX;
        const auto value = ParseCount(text, maximum);

        if (!value || (argument == L"--latency" && *value < 2) || (argument == L"--sim-split" && *value == 0) ||
            (argument == L"--target-fps" && *value < MIN_TARGET_FPS)) {
            return std::unexpected(std::format("{} の値が不正: {}", ToUtf8(argument), ToUtf8(text)));
        }

        if (argument == L"--frames")
            loop.frameLimit = *value;

        if (argument == L"--latency")
            loop.maxFrameLatency = *value;

        if (argument == L"--target-fps")
            loop.targetFps = *value;

        if (argument == L"--sim-lead")
            loop.simLeadTicks = *value;

        if (argument == L"--sim-load")
            loop.simLoad = *value;

        if (argument == L"--sim-split")
            loop.simSplit = *value;

        if (argument == L"--sim-load-period")
            loop.simLoadPeriod = *value;

        if (argument == L"--sim-load-burst")
            loop.simLoadBurst = *value;

        if (argument == L"--render-quality")
            loop.renderQuality = static_cast<int32_t>(*value);

        if (argument == L"--render-load")
            loop.renderLoad = *value;

        if (argument == L"--render-load-frames")
            loop.renderLoadFrames = *value;

        if (argument == L"--screenshot-tick")
            loop.screenshotTick = *value;

        if (argument == L"--save-points")
            loop.savePoints = *value;

        if (argument == L"--save-interval")
            loop.saveIntervalTicks = std::max(*value, 1u);

        return {};
    }

    // フレームのループの値なしの引数。当てはまらなければ false
    bool ParseFrameLoopFlag(std::wstring_view argument, frame::FrameLoopOptions& loop) {
        if (argument == L"--no-vsync")
            loop.vsync = false;
        else if (argument == L"--auto-click")
            loop.autoClick = true;
        else if (argument == L"--auto-trace")
            loop.autoTrace = true;
        else if (argument == L"--auto-push")
            loop.autoPush = true;
        else if (argument == L"--auto-ignite")
            loop.autoIgnite = true;
        else if (argument == L"--auto-world-speed")
            loop.autoWorldSpeed = true;
        else if (argument == L"--new-world")
            loop.newWorld = true;
        else if (argument == L"--new-world-objects") {
            loop.newWorld = true;
            loop.newWorldObjects = true;
        } else if (argument == L"--no-physics")
            loop.physics = false;
        else if (argument == L"--check-physics")
            loop.checkPhysics = true;
        else if (argument == L"--physics-compute")
            loop.physicsComputeBroadphase = true;
        else if (argument == L"--warp")
            loop.adapter = gpu::AdapterKind::Warp;
        else if (argument == L"--render-normal")
            loop.renderHighPriority = false;
        else if (argument == L"--sim-on-direct")
            loop.simOnDirect = true;
        else if (argument == L"--sim-first")
            loop.simFirst = true;
        else if (argument == L"--sim-budget-stretched")
            loop.simBudgetStretched = true;
        else if (argument == L"--quality-mode") {
            loop.qualityMode = true;  // 画質優先のモード: 描画 30 fps・シミュ 60 Hz(D-745・T-1576)
            loop.targetFps = 30;
        } else if (argument == L"--editor")
            loop.editor = true;
        else if (argument == L"--auto-time")
            loop.autoTime = true;
        else if (argument == L"--auto-rewind")
            loop.autoRewind = true;
        else if (argument == L"--auto-lab")
            loop.autoLab = true;
        else if (argument == L"--auto-lab-compare")
            loop.autoLabCompare = true;
        else if (argument == L"--auto-reload")
            loop.autoReload = true;
        else if (argument == L"--species-remap")
            loop.speciesRemap = true;
        else if (argument == L"--auto-reload-environment")
            loop.autoReloadEnvironment = true;
        else if (argument == L"--auto-table-edit")
            loop.autoTableEdit = true;
        else if (argument == L"--auto-mixer")
            loop.autoMixer = true;
        else if (argument == L"--auto-rebuild")
            loop.autoRebuild = true;
        else if (argument == L"--auto-copy")
            loop.autoCopy = true;
        else if (argument == L"--auto-metrics")
            loop.autoMetrics = true;
        else if (argument == L"--auto-place")
            loop.autoPlace = true;
        else if (argument == L"--play")
            loop.play = true;
        else if (argument == L"--auto-play")
            loop.autoPlay = true;
        else if (argument == L"--auto-play-table") {
            loop.autoPlay = true;
            loop.autoPlayTable = true;
        } else
            return false;

        return true;
    }

    std::expected<Options, std::string> ParseOptions(std::span<wchar_t*> arguments) {
        Options options;
        for (size_t i = 1; i < arguments.size(); ++i) {
            const std::wstring_view argument = arguments[i];
            const bool hasValue = i + 1 < arguments.size();
            if (argument == L"--caps")
                options.runCaps = true;
            else if (argument == L"--measure-metrics")
                options.measureMetrics = true;
            else if (argument == L"--slope-gauge" && hasValue) {
                constexpr uint32_t MAX_SLOPE_GAUGE_TICKS = 10000000;
                const auto ticks = ParseCount(arguments[++i], MAX_SLOPE_GAUGE_TICKS);
                if (!ticks || *ticks == 0)
                    return std::unexpected("--slope-gauge には 1 以上の刻みの数を書く");

                options.slopeGaugeTicks = *ticks;
            } else if (argument == L"--metrics-save")
                options.metrics.saveBaseline = true;
            else if (argument == L"--metrics-baseline" && hasValue)
                options.metrics.baselinePath = arguments[++i];
            else if (ParseFrameLoopFlag(argument, options.frameLoop))
                continue;
            else if ((argument == L"--frames" || argument == L"--latency" || argument == L"--target-fps" ||
                      argument == L"--sim-lead" || argument == L"--sim-load" || argument == L"--sim-split" ||
                      argument == L"--sim-load-period" || argument == L"--sim-load-burst" ||
                      argument == L"--render-quality" || argument == L"--render-load" ||
                      argument == L"--render-load-frames" || argument == L"--screenshot-tick" ||
                      argument == L"--save-points" || argument == L"--save-interval") &&
                     hasValue) {
                const auto parsed = ParseFrameLoopCount(argument, arguments[++i], options.frameLoop);
                if (!parsed)
                    return std::unexpected(parsed.error());
            } else if ((argument == L"--view" || argument == L"--camera" || argument == L"--screenshot") && hasValue) {
                const auto parsed = ParseViewOption(argument, arguments[++i], options.frameLoop);
                if (!parsed)
                    return std::unexpected(parsed.error());
            } else if ((argument == L"--trace-ticks" || argument == L"--trace-cells") && hasValue) {
                const auto parsed = ParseTraceRange(argument, arguments[++i], options);
                if (!parsed)
                    return std::unexpected(parsed.error());
            } else if (argument == L"--trace" && hasValue)
                options.frameLoop.tracePath = arguments[++i];
            else if (argument == L"--trace-dir" && hasValue)
                options.frameLoop.traceDirectory = arguments[++i];
            else if (argument == L"--record" && hasValue)
                options.frameLoop.recordPath = arguments[++i];
            else if (argument == L"--replay" && hasValue)
                options.frameLoop.replayPath = arguments[++i];
            else if (argument == L"--replay-strict")
                options.frameLoop.replayStrict = true;
            else if (argument == L"--world-speed" && hasValue) {
                const auto speed = ParseWorldSpeed(arguments[++i]);
                if (!speed) {
                    return std::unexpected(std::format("--world-speed の値が不正: {}(0 か {:g}〜{:g})",
                                                       ToUtf8(arguments[i]), frame::MIN_WORLD_SPEED,
                                                       frame::MAX_WORLD_SPEED));
                }

                options.frameLoop.worldSpeed = *speed;
            } else if (argument == L"--packages" && hasValue)
                options.frameLoop.packageRoot = arguments[++i];
            else if (argument == L"--mix" && hasValue) {
                auto mix = script::ParseMixList(ToUtf8(arguments[++i]));
                if (!mix)
                    return std::unexpected(mix.error());

                options.frameLoop.mix = std::move(*mix);
            } else if (argument == L"--world" && hasValue) {
                const auto world = ParseWorld(arguments[++i]);
                if (!world)
                    return std::unexpected(world.error());

                options.frameLoop.world = *world;
            } else if (argument == L"--log-dir" && hasValue)
                options.logDirectory = arguments[++i];
            else if (argument == L"--log-level" && hasValue) {
                const std::string name = ToUtf8(arguments[++i]);
                options.hasLogLevel = ParseLevel(name, options.logLevel);
                if (!options.hasLogLevel)
                    return std::unexpected(std::format("知らないログの重大度: {}", name));
            } else
                return std::unexpected(std::format("知らない引数: {}", ToUtf8(argument)));
        }

        ApplyTraceRange(options);
        if (options.frameLoop.traceDirectory.empty())
            options.frameLoop.traceDirectory = ExecutableDirectory() / L"traces";

        return options;
    }

    // --- 本体 ---

    int Run(std::span<wchar_t*> arguments) {
        const auto options = ParseOptions(arguments);
        Logger& logger = GetLogger();
        if (!options) {
            Log(Channel::Core, Level::Error, "{}(使い方は main.cpp の先頭)", options.error());
            return 2;
        }

        if (options->hasLogLevel)
            logger.SetMinLevel(options->logLevel);

        const fs::path logDirectory = options->logDirectory.empty() ? DefaultLogDirectory() : options->logDirectory;
        if (const auto logFile = OpenLogFile(logger, logDirectory))
            Log(Channel::Core, Level::Info, "Bicameral Engine  ログ: {}", ToUtf8(logFile->wstring()));
        else
            Log(Channel::Core, Level::Warning, "ログのファイルなしで続ける: {}", logFile.error());

        if (options->runCaps)
            return RunCapsProbe();

        if (options->slopeGaugeTicks != 0)
            return frame::RunSlopeGaugeCommand(options->frameLoop, options->slopeGaugeTicks);

        if (options->measureMetrics) {
            if (options->metrics.saveBaseline && options->metrics.baselinePath.empty()) {
                Log(Channel::Core, Level::Error, "--metrics-save には --metrics-baseline <file> が要る");
                return 2;
            }

            return frame::RunPlayMetricCommand(options->frameLoop, options->metrics);
        }

        return frame::RunFrameLoop(options->frameLoop);
    }

    // 人がいない確認(--auto-*)では、debug の CRT の検査(assert・STL の反復子の検査・abort)をダイアログでなく標準エラーへ出す。
    // ダイアログは押す人がいないので窓のアプリが止まったまま時間切れになり、ログも書き出されずに残らない(T-0350)
    void ReportCrtFailuresToStderrWhenAutomatic(std::span<wchar_t*> arguments) {
        const bool automatic = std::ranges::any_of(
            arguments, [](const wchar_t* argument) { return std::wstring_view(argument).starts_with(L"--auto"); });
        if (!automatic)
            return;

#ifdef _DEBUG
        for (const int reportType : {_CRT_ASSERT, _CRT_ERROR}) {
            _CrtSetReportMode(reportType, _CRTDBG_MODE_FILE);
            _CrtSetReportFile(reportType, _CRTDBG_FILE_STDERR);
        }
#endif
    }

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::span arguments(argv, static_cast<size_t>(argc));
    ReportCrtFailuresToStderrWhenAutomatic(arguments);
    const int exitCode = Run(arguments);
    bicameral::SingletonFinalizer::Finalize();  // ログは最初に作られるので最後に壊れる(作った順の逆)

    return exitCode;
}
