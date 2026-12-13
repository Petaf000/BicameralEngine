// sim_scheduler.h — 1 フレームに投げるシミュの「単位」の数を決める(T-0012、ADR-0011、docs/design/06-simulation-loop.md §4・§4.2)。
//
// 1 刻みは決まった数の単位(Dispatch のまとまり。sim/probe_sim の単位の列)でできている。CPU は毎フレーム、描画を DIRECT キューに投げた後に
// 「そのフレームの予算に入る数の単位」だけを COMPUTE キューに投げる(描画を先に = 描画は単独の長さのまま、シミュが描画の空きに入る。
// T-1644・ADR-0651。前は描画をシミュの後ろに投げていた = R-LOOP-2・T-0085)。
// 刻みはフレームをまたいでよい。ここはその数を決めるだけの純粋な計算(GPU を知らない)で、CPU だけのテスト(tests/sim_scheduler_test.cpp)で確かめる。
//
//   予算(ms)= 1000 / 目標 fps − 描画の GPU 時間 − 余裕 + 重なりの分(下限あり)。目標 fps は設定で既定 60、30 より下げない(ADR-0011・D-201)
//   単位の見積もり = その単位の GPU 時間の平均(数フレーム遅れで届くタイムスタンプ)。まだ測っていない単位は予算いっぱいと見なす。
//   描画と重なった投入の単位の時間は描画の間ずっと伸びる(描画のキューが HIGH で、シミュは描画の隙間でしか進まない。×15〜×513。
//   ADR-0645)ので、窓は描画と重ならなかった投入の単位の時間だけをここへ渡す(T-1644・ADR-0651)。
//   重なりの分 = 重なった投入で、シミュが描画の陰で進めた仕事(単独の見積もりの和 − 描画と重ならずに走った長さ。ReportOverlapCredit)。
//   これを足すと、1 フレームの GPU が動いている時間(描画 + 描画と重ならないシミュ)が「1 フレーム − 余裕」に揃う
//   刻みを始めてよいのは、現実の時間 × 60 刻み/秒 × ゲーム側の速さ(D-409)で「進めてよい刻み」が 1 以上あるときだけ
//   追いつけない分(未処理が上限を超えた分)は捨てる → 世界の時間が遅くなる(D-202)
//   先に進める(T-1575・D-745・ADR-0621): 静かなフレーム(1 ティックの見積もりが丸ごと予算の余りに入る時。この判断だけは平均ではなく
//   単位ごとの最近の山で見る = たまに来る重いティックと重ならない。T-1593・ADR-0623)は、現実の時間より
//   最大 SetLeadTicks(既定 0・窓は 2)ティック先まで始めてよい。重い瞬間はその貯めの分だけ描画が待たずに済む(山をならす)。
//   先に進めた分は入力の遅れになる(コマンドは次の適用のティックに当たる)ので 2 ティックまで(MAX_LEAD_TICKS)
// どう分けて投げても世界の結果は変わらない(06 §1)ので、ここの判断は世界の結果に入らない(View と Controller の仕事。D-107)。
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace bicameral::frame {

    struct SimSchedulerSettings {
        // --- 速さ ---
        double ticksPerSecond = 60.0;  // 世界時間 1 秒 = 60 刻み(06 §1)
        double targetFps = 60.0;       // 重いときに描画が保つ fps(ADR-0011。30 未満は呼ぶ側が拒否する)

        // --- 1 フレームの予算 ---
        double marginMilliseconds = 1.0;     // 予算から引く余裕(見積もりの外れ・フレームの切れ目の隙間)
        double minBudgetMilliseconds = 0.5;  // 描画が重すぎても、これだけはシミュに回す
        double smoothing = 0.1;              // 計測の平均の重み(指数移動平均)
        // 先に進めるティックの見積もりに使う山(単位ごとの最近の最大)の減り方(届いた時間 1 つごとに掛ける。0.97 = 約 23 回 ≈ 0.4 秒で半分)。
        // 平均だと、たまに来る重いティック(割れた瞬間など)を先に進める分として静かなフレームに足してしまい、
        // 1 フレームに 2 ティックの重さが乗って 60 fps を割った(T-1593 の測り。docs/perf.md 2026-12-05)
        double peakDecay = 0.97;

        // --- 上限 ---
        // 未処理の刻みの上限(等速で約 133 ms 分)。超えた分は捨てる(世界が遅くなる)。早送り(速さ > 1)の間は速さを掛ける
        // (速さ 8 で 30 fps なら 1 フレーム 16 刻みが要る = 上限 8 のままだと軽い世界でも捨てて頼んだより遅くなる。T-1578)
        double maxBacklogTicks = 8.0;
        uint32_t maxUnitsPerFrame = 256;  // 1 フレームのリストに積める単位の上限(タイムスタンプの数)
    };

    // 現実の時間より先に始めてよいティックの上限(入力の遅れになるので 2 まで。D-745・ADR-0621)
    inline constexpr uint32_t MAX_LEAD_TICKS = 2;

    // 次に投げる単位の場所
    struct SimCursor {
        uint64_t tick = 0;  // 刻みの番号
        uint32_t unit = 0;  // 刻みの中の単位の番号(0 = 刻みの始め)

        friend bool operator==(const SimCursor&, const SimCursor&) = default;
    };

    class SimScheduler {
    public:
        SimScheduler(uint32_t unitsPerTick, const SimSchedulerSettings& settings = {});

        // 現実の経過時間を足す。speedScale は世界の時間の速さ(作り手の速さ × エディタの速さ。0 = 止める・< 1 = スロー・
        // > 1 = 早送り。D-409・D-754・frame/world_speed.h)。未処理の上限は maxBacklogTicks × max(速さ, 1)
        void AddRealTime(double seconds, double speedScale = 1.0);

        // 時間の操作(エディタ。T-0023): 未処理の刻みを捨てる(止める)・決まった数の刻みを足す(1 刻み進める)。
        // 刻みの途中で止めても、始めた刻みは最後の単位まで進む(TakeUnits は刻みの始めでしか止まらない)。
        // どちらも「いつ投げるか」だけを変え、世界の結果は変えない(06 §1)
        void ClearBacklog() { m_pendingTicks = 0.0; }
        void AddTicks(uint32_t ticks) { m_pendingTicks += static_cast<double>(ticks); }

        // この刻みの始めで止まる(これより先の刻みを始めない。--screenshot-tick。T-0025)。世界の結果は変えない
        void SetStopTick(uint64_t tick) { m_stopTick = tick; }
        [[nodiscard]] bool ReachedStopTick() const { return m_cursor.tick >= m_stopTick && m_cursor.unit == 0; }

        // 巻き戻し(T-0143): 刻みの番号が ticks の倍数の境界で、そのフレームの単位を切る(次のフレームがその境界から始まり、
        // 先頭で保存点へ写せる)。0 なら切らない。世界の結果は変えない
        void SetBreakInterval(uint64_t ticks) { m_breakInterval = ticks; }
        // カーソルを刻み tick の境界へ戻す(保存点へ戻した後。未処理の刻みはそのまま)。前の流し直しの行き先は忘れる
        // (残すと、戻した後に古い行き先まで流し直してしまう。プレイをやめて戻る時など。T-0497)
        void Rewind(uint64_t tick) {
            m_cursor = {.tick = tick, .unit = 0};
            m_catchUpTick = 0;
        }
        // 刻み tick までは現実の時間を待たずに進める(筆の元に戻す。巻き戻して今の刻みまで流し直す。T-0278)。
        // 止めている間も進む。1 フレームの予算はそのまま(追いつくのに数フレームかかってよい)。世界の結果は変えない
        void CatchUpTo(uint64_t tick) { m_catchUpTick = std::max(m_catchUpTick, tick); }
        [[nodiscard]] bool CatchingUp() const { return m_cursor.tick < m_catchUpTick; }

        // 編集の状態の止まる場所(T-0509・ADR-0236): カーソルを hold より先へ進めない。hold までは現実の時間を待たずに進め、
        // hold の刻みの境界でフレームを切る(次のフレームがその境界から始まり、先頭で保存点へ写せる)。置いたものを時間を進めずに
        // 当てる時は {E, 1}(刻み E の適用の単位だけ)、置いたものが無ければ {E, 0}。いつ投げるかだけを変え、世界の結果は変えない
        void HoldAt(SimCursor hold) { m_hold = hold; }
        void ClearHold() { m_hold.reset(); }
        [[nodiscard]] std::optional<SimCursor> Hold() const { return m_hold; }
        [[nodiscard]] bool BeforeHold() const {
            return m_hold &&
                   (m_cursor.tick < m_hold->tick || (m_cursor.tick == m_hold->tick && m_cursor.unit < m_hold->unit));
        }

        // 先に進めてよいティックの数(0〜MAX_LEAD_TICKS。超えた値は MAX_LEAD_TICKS)。時間が流れている時だけ呼ぶ側が 0 より大きくする
        // (止めている・編集の状態・流し直し・止まる刻みでは 0。T-1575)。いつ投げるかだけを変え、世界の結果は変えない(06 §1)
        void SetLeadTicks(uint32_t ticks) { m_leadTicks = std::min(ticks, MAX_LEAD_TICKS); }
        [[nodiscard]] uint32_t LeadTicks() const { return m_leadTicks; }

        // 現実の時間のティック(端数つき) = 始めたティックの数 + 未処理。先に進めている間は始めたティックより小さい。
        // 描画が「表示する時刻」を決めるのに使う(T-1575)
        [[nodiscard]] double RealTimeTick() const {
            const uint64_t started = m_cursor.tick + (m_cursor.unit > 0 ? 1 : 0);
            return static_cast<double>(started) + m_pendingTicks;
        }

        // 現実の時間より先に始めているティックの数(端数つき。0 = 先に進めていない)。入力の遅れの計器(T-1575)
        [[nodiscard]] double AheadTicks() const { return std::max(-m_pendingTicks, 0.0); }

        // 終わった単位の GPU の時間(数フレーム遅れで届く)。unit は刻みの中の番号
        void ReportUnitTime(uint32_t unit, double gpuMilliseconds);

        // 終わった描画の GPU の時間
        void ReportRenderTime(double gpuMilliseconds);

        // 描画と重なった投入 1 つで、シミュが描画の陰で進めた仕事の時間(単独の見積もりで。0 = 陰で進まなかった。T-1644)。
        // 予算に足す(描画の時間までに止める)。重ならなかった投入も 0 として渡す(陰が無い場面で予算を戻す)
        void ReportOverlapCredit(double hiddenMilliseconds);
        [[nodiscard]] double OverlapCreditMilliseconds() const;

        // 今のフレームで投げる単位の数(0 もある)。カーソルと未処理の刻みを進める。
        // 刻みの途中なら、見積もりが予算を超えても 1 つは進める(世界を止めない。遅くなるだけ)
        [[nodiscard]] uint32_t TakeUnits();

        [[nodiscard]] SimCursor Cursor() const { return m_cursor; }
        [[nodiscard]] uint32_t UnitsPerTick() const { return m_unitsPerTick; }

        // --- 見積もり(ログと確認用)---
        [[nodiscard]] double BudgetMilliseconds() const;

        // 最後の TakeUnits で予算から余った時間(見積もり。写しの早送りがこの中で回る。T-0412・D-468)
        [[nodiscard]] double SpareMilliseconds() const {
            return std::max(BudgetMilliseconds() - m_lastUsedMilliseconds, 0.0);
        }
        [[nodiscard]] double UnitMilliseconds(uint32_t unit) const { return m_unitMilliseconds[unit]; }  // 0 = 未計測
        [[nodiscard]] double UnitPeakMilliseconds(uint32_t unit) const { return m_unitPeakMilliseconds[unit]; }
        // 1 ティックの全部の単位の GPU 時間の平均の和(まだ測っていない単位は 0。描画の質の段の判断。T-1576)
        [[nodiscard]] double TickMilliseconds() const {
            double sum = 0.0;
            for (const double unit : m_unitMilliseconds)
                sum += unit;

            return sum;
        }
        [[nodiscard]] double RenderMilliseconds() const { return m_renderMilliseconds; }
        [[nodiscard]] double PendingTicks() const { return m_pendingTicks; }
        [[nodiscard]] uint64_t DroppedTicks() const { return m_droppedTicks; }  // 追いつけず捨てた刻み(世界が遅れた分)

    private:
        [[nodiscard]] double EstimateMilliseconds(uint32_t unit, double budgetMilliseconds) const;
        [[nodiscard]] double EstimateTickMilliseconds(double budgetMilliseconds) const;

        SimSchedulerSettings m_settings;
        uint32_t m_unitsPerTick = 1;

        // --- 進み ---
        SimCursor m_cursor;
        uint64_t m_stopTick = UINT64_MAX;  // この刻みより先を始めない(既定: 止まらない)
        uint64_t m_breakInterval = 0;      // この倍数の刻みの境界でフレームを切る(0 = 切らない)
        uint64_t m_catchUpTick = 0;        // この刻みまでは現実の時間を待たない(CatchUpTo)
        std::optional<SimCursor> m_hold;   // ここより先へ進めない(編集の状態。HoldAt)
        double m_pendingTicks = 0.0;       // 先に進めている間は負(−m_leadTicks まで)
        uint32_t m_leadTicks = 0;          // 先に進めてよいティックの数(SetLeadTicks)
        uint64_t m_droppedTicks = 0;
        double m_lastUsedMilliseconds = 0.0;  // 最後の TakeUnits が予算から使った見積もり

        // --- 計測の平均 ---
        double m_renderMilliseconds = 0.0;
        double m_overlapCreditMilliseconds = 0.0;  // 重なりの分の平均(ReportOverlapCredit。0 からの指数移動平均)
        std::vector<double> m_unitMilliseconds;    // 刻みの中の単位ごとの GPU 時間の平均
        std::vector<double>
            m_unitPeakMilliseconds;  // 単位ごとの最近の最大(peakDecay で減る。先に進めるかの判断だけ。T-1593)
    };

}  // namespace bicameral::frame
