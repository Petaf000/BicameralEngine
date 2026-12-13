// sim_scheduler_test.cpp — frame/sim_scheduler(1 フレームに投げる単位の数。ADR-0011・06 §4・D-202)を CPU だけで確かめる。
// GPU の代わりに「単位ごとの GPU 時間」を決めておき、投げた単位の時間をそのまま報告する(数フレームの遅れは無視する)。
// 失敗すると失敗した条件と行を表示して 1 を返す(ctest が落ちる)。
#include "frame/sim_scheduler.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace {

    using namespace bicameral;
    using frame::SimCursor;
    using frame::SimScheduler;
    using frame::SimSchedulerSettings;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

    struct RunTotals {
        uint64_t ticks = 0;  // 終わった刻み(カーソルの刻みの番号の進み)
        uint32_t maxUnitsPerFrame = 0;
        double maxSimMilliseconds = 0.0;  // 1 フレームに投げた単位の GPU 時間の最大
    };

    // frames 回、seconds ずつ時間を進め、毎フレーム TakeUnits して、その単位の時間(unitMilliseconds)を報告する
    RunTotals RunFrames(SimScheduler& scheduler, int frames, double seconds, std::span<const double> unitMilliseconds,
                        double renderMilliseconds = 2.0, double speedScale = 1.0) {
        RunTotals totals;
        const uint64_t firstTick = scheduler.Cursor().tick;
        for (int frame = 0; frame < frames; ++frame) {
            scheduler.AddRealTime(seconds, speedScale);
            SimCursor cursor = scheduler.Cursor();
            const uint32_t count = scheduler.TakeUnits();
            double simMilliseconds = 0.0;

            for (uint32_t index = 0; index < count; ++index) {
                scheduler.ReportUnitTime(cursor.unit, unitMilliseconds[cursor.unit]);
                simMilliseconds += unitMilliseconds[cursor.unit];
                if (++cursor.unit == scheduler.UnitsPerTick())
                    cursor = {.tick = cursor.tick + 1, .unit = 0};
            }

            Expect(cursor == scheduler.Cursor(), "cursor == scheduler.Cursor()", __LINE__);
            scheduler.ReportRenderTime(renderMilliseconds);
            totals.maxUnitsPerFrame = std::max(totals.maxUnitsPerFrame, count);
            if (frame >= 10)
                totals.maxSimMilliseconds = std::max(totals.maxSimMilliseconds, simMilliseconds);
        }

        totals.ticks = scheduler.Cursor().tick - firstTick;

        return totals;
    }

}  // namespace

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

namespace {

    // 軽いときは、フレームレートに関係なく 1 秒 60 刻み(世界と現実が同じ速さ)
    void TestRealTimeRates() {
        const std::vector<double> light = {0.01, 0.02, 0.01};
        SimScheduler at60(3);
        EXPECT(RunFrames(at60, 600, 1.0 / 60.0, light).ticks >= 598);
        EXPECT(at60.DroppedTicks() == 0);

        SimScheduler at165(3);  // 1 フレーム 0 か 1 刻み
        const uint64_t ticks165 = RunFrames(at165, 1650, 1.0 / 165.0, light).ticks;
        EXPECT(ticks165 >= 598 && ticks165 <= 600);

        SimScheduler at30(3);  // 1 フレーム 2 刻み
        const uint64_t ticks30 = RunFrames(at30, 300, 1.0 / 30.0, light).ticks;
        EXPECT(ticks30 >= 598 && ticks30 <= 600);

        SimScheduler slow(3);  // ゲーム側のスロー(速さ 0.5): 1 秒で 30 刻み(D-409)
        const uint64_t ticksSlow = RunFrames(slow, 600, 1.0 / 60.0, light, 2.0, 0.5).ticks;
        EXPECT(ticksSlow >= 298 && ticksSlow <= 300);
    }

    // 作り手の世界の時間の速さ(T-1578・D-754): 0 は刻みを足さない・早送りは未処理の上限も × 速さ
    // (速さ 8 で 30 fps = 1 フレーム 16 刻み。上限 8 のままだと軽い世界でも捨てて頼んだより遅くなっていた)
    void TestWorldSpeed() {
        const std::vector<double> light = {0.01, 0.02, 0.01};
        SimScheduler paused(3);
        paused.AddRealTime(1.0, 0.0);
        EXPECT(paused.PendingTicks() == 0.0 && paused.TakeUnits() == 0);

        SimScheduler fast(3);  // 30 fps・速さ 8・10 秒 = 4800 刻み
        const uint64_t ticksFast = RunFrames(fast, 300, 1.0 / 30.0, light, 2.0, 8.0).ticks;
        EXPECT(ticksFast >= 4750 && ticksFast <= 4800);
        EXPECT(fast.DroppedTicks() == 0);
        EXPECT(fast.PendingTicks() <= 8.0 * 8.0);

        SimScheduler twice(3);  // 60 fps・速さ 2・10 秒 = 1200 刻み
        const uint64_t ticksTwice = RunFrames(twice, 600, 1.0 / 60.0, light, 2.0, 2.0).ticks;
        EXPECT(ticksTwice >= 1195 && ticksTwice <= 1200);
        EXPECT(twice.DroppedTicks() == 0);
    }

    // 予算: 1000 / 目標 fps − 描画 − 余裕(下限あり)
    void TestBudget() {
        SimScheduler scheduler(1, {.targetFps = 60.0, .marginMilliseconds = 1.0});
        EXPECT(scheduler.BudgetMilliseconds() > 15.66 && scheduler.BudgetMilliseconds() < 15.67);
        scheduler.ReportRenderTime(4.0);
        EXPECT(scheduler.BudgetMilliseconds() > 11.66 && scheduler.BudgetMilliseconds() < 11.67);
        scheduler.ReportRenderTime(100.0);  // 描画が重すぎても下限は残す
        EXPECT(scheduler.BudgetMilliseconds() >= 0.5);

        SimScheduler at30(1, {.targetFps = 30.0});
        EXPECT(at30.BudgetMilliseconds() > 32.3 && at30.BudgetMilliseconds() < 32.4);
    }

    // 描画の陰で進む分(T-1644・ADR-0651): 予算 = 1 フレーム − 描画 − 余裕 + 陰の分。陰の分は平均で、描画の時間を超えない
    void TestOverlapCredit() {
        SimScheduler scheduler(1, {.targetFps = 60.0, .marginMilliseconds = 1.0, .smoothing = 0.5});
        scheduler.ReportRenderTime(8.0);
        EXPECT(scheduler.BudgetMilliseconds() > 7.66 && scheduler.BudgetMilliseconds() < 7.67);
        EXPECT(scheduler.OverlapCreditMilliseconds() == 0.0);

        scheduler.ReportOverlapCredit(4.0);  // 0 からの平均(重み 0.5)= 2
        EXPECT(scheduler.OverlapCreditMilliseconds() > 1.99 && scheduler.OverlapCreditMilliseconds() < 2.01);
        EXPECT(scheduler.BudgetMilliseconds() > 9.66 && scheduler.BudgetMilliseconds() < 9.67);

        for (int sample = 0; sample < 60; ++sample)
            scheduler.ReportOverlapCredit(20.0);  // 描画(8 ms)より長い陰は無い
        EXPECT(scheduler.OverlapCreditMilliseconds() > 7.99 && scheduler.OverlapCreditMilliseconds() < 8.01);
        EXPECT(scheduler.BudgetMilliseconds() > 15.66 && scheduler.BudgetMilliseconds() < 15.67);

        for (int sample = 0; sample < 60; ++sample)
            scheduler.ReportOverlapCredit(0.0);  // 陰が無くなれば戻る
        EXPECT(scheduler.BudgetMilliseconds() > 7.66 && scheduler.BudgetMilliseconds() < 7.67);

        // 陰の分だけ 1 フレームに積める単位が増える(単位 1 ms・描画 8 ms: 陰 0 → 7 単位・陰 4 → 11 単位)
        SimScheduler packed(1,
                            {.targetFps = 60.0, .marginMilliseconds = 1.0, .smoothing = 1.0, .maxBacklogTicks = 100.0});
        packed.ReportRenderTime(8.0);
        packed.ReportUnitTime(0, 1.0);
        packed.AddRealTime(1.0);
        EXPECT(packed.TakeUnits() == 7);
        packed.ReportOverlapCredit(4.0);
        EXPECT(packed.TakeUnits() == 11);
    }

    // 重い: 1 刻み = 適用 0.1 + 拡散 0.1 + 重さ 3 ms × 12 + ハッシュ 0.1 ≈ 36 ms(予算より重い)
    // → 刻みはフレームをまたぎ、1 フレームに投げる時間は予算以下(1 単位の分だけ超えうる)、世界は遅くなる
    void TestHeavySpansFrames() {
        std::vector<double> heavy = {0.1, 0.1};
        heavy.insert(heavy.end(), 12, 3.0);
        heavy.push_back(0.1);
        SimScheduler scheduler(static_cast<uint32_t>(heavy.size()));
        const RunTotals totals = RunFrames(scheduler, 600, 1.0 / 60.0, heavy);  // 10 秒・描画 2 ms
        const double budget = scheduler.BudgetMilliseconds();                   // 16.67 − 2 − 1
        EXPECT(totals.maxSimMilliseconds <= budget);
        // 1 フレーム約 12 ms × 600 フレーム / 36.3 ms ≈ 200 刻み(世界は 60 → 約 20 刻み/秒)
        EXPECT(totals.ticks >= 180 && totals.ticks <= 210);
        EXPECT(scheduler.DroppedTicks() > 300);   // 追いつけない分は捨てる(D-202)
        EXPECT(scheduler.PendingTicks() <= 8.0);  // 未処理は上限で頭打ち
    }

    // 1 単位が予算より重くても、1 フレームに 1 つは進める(世界を止めない)
    void TestUnitHeavierThanBudget() {
        const std::vector<double> units = {40.0, 40.0};
        SimScheduler scheduler(2);
        const RunTotals totals = RunFrames(scheduler, 60, 1.0 / 60.0, units);
        EXPECT(totals.maxUnitsPerFrame == 1);
        EXPECT(totals.ticks == 30);
    }

    // まだ測っていない単位は予算いっぱいと見なす: 最初のフレームは 1 単位だけ
    void TestUnmeasuredIsCautious() {
        SimScheduler scheduler(4);
        scheduler.AddRealTime(1.0 / 60.0);
        EXPECT(scheduler.TakeUnits() == 1);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 0, .unit = 1}));
    }

    // 投げられないフレームが続いても(シミュの枠が空いていない)、戻ったら未処理の上限の分だけ取り返す
    void TestCatchUpLimit() {
        SimScheduler scheduler(2);
        for (uint32_t unit = 0; unit < 2; ++unit)
            scheduler.ReportUnitTime(unit, 0.1);

        // 1.25 刻みずつ → 12.5(上限 8 を超えた分は捨てる)
        for (int frame = 0; frame < 10; ++frame)
            scheduler.AddRealTime(1.0 / 48.0);

        EXPECT(scheduler.PendingTicks() < 9.0);
        EXPECT(scheduler.TakeUnits() == 16);  // 8 刻み分(残りは捨てた)
        EXPECT(scheduler.TakeUnits() == 0);
    }

    // 止まる刻み(--screenshot-tick。T-0025): その刻みの始めで止まり、時間が余っても先へ行かない。刻みの途中からでも最後の単位までは進む
    void TestStopTick() {
        SimScheduler scheduler(3);
        for (uint32_t unit = 0; unit < 3; ++unit)
            scheduler.ReportUnitTime(unit, 0.1);

        scheduler.SetStopTick(2);
        EXPECT(!scheduler.ReachedStopTick());
        scheduler.AddRealTime(5.0 / 60.0);
        EXPECT(scheduler.TakeUnits() == 6);  // 刻み 0 と 1 だけ
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 2, .unit = 0}));
        EXPECT(scheduler.ReachedStopTick());

        scheduler.AddRealTime(1.0 / 60.0);
        EXPECT(scheduler.TakeUnits() == 0);
        EXPECT(scheduler.ReachedStopTick());
    }

    // 保存点の境界(巻き戻し。T-0143): 倍数の刻みの境界でフレームを切り、次のフレームはその境界から始まる。戻すとカーソルが境界へ
    void TestBreakIntervalAndRewind() {
        SimScheduler scheduler(3);
        for (uint32_t unit = 0; unit < 3; ++unit)
            scheduler.ReportUnitTime(unit, 0.1);

        scheduler.SetBreakInterval(4);
        scheduler.AddTicks(10);
        EXPECT(scheduler.TakeUnits() == 12);  // 刻み 0〜3(刻み 4 の境界で切る。刻み 0 の境界では切らない)
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 4, .unit = 0}));
        EXPECT(scheduler.TakeUnits() == 12);  // 刻み 4 の境界から始まり、刻み 8 の境界で切る
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 8, .unit = 0}));

        scheduler.Rewind(4);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 4, .unit = 0}));
        EXPECT(scheduler.TakeUnits() == 6);  // 未処理の刻みは残っている分(10 − 8 = 2 刻み)だけ
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 6, .unit = 0}));
    }

    // 筆の元に戻す(T-0278): 巻き戻した後、元の刻みまでは現実の時間を待たずに進む(止めていても)。その先は今まで通り
    void TestCatchUpAfterRewind() {
        SimScheduler scheduler(3);
        for (uint32_t unit = 0; unit < 3; ++unit)
            scheduler.ReportUnitTime(unit, 0.1);

        scheduler.AddTicks(9);
        EXPECT(scheduler.TakeUnits() == 27);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 9, .unit = 0}));

        scheduler.ClearBacklog();  // 止めている
        scheduler.Rewind(4);
        scheduler.CatchUpTo(9);
        scheduler.CatchUpTo(7);  // 小さい方は効かない(2 回続けて戻しても先の目標を忘れない)
        EXPECT(scheduler.CatchingUp());
        EXPECT(scheduler.TakeUnits() == 15);  // 刻み 4〜8。未処理の刻みは使わない
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 9, .unit = 0}));
        EXPECT(!scheduler.CatchingUp());
        EXPECT(scheduler.TakeUnits() == 0);  // 止めているので先へは進まない
        EXPECT(scheduler.PendingTicks() == 0.0);
    }

    // 編集の状態の止まる場所(T-0509): 止めていても止まる場所までは進み、その刻みの境界でフレームを切り、その先へは進まない
    void TestHold() {
        SimScheduler scheduler(3);
        for (uint32_t unit = 0; unit < 3; ++unit)
            scheduler.ReportUnitTime(unit, 0.1);

        scheduler.HoldAt({.tick = 0, .unit = 0});
        EXPECT(scheduler.TakeUnits() == 0);  // 置いたものが無い: 刻み 0 の前で止まる

        scheduler.HoldAt({.tick = 0, .unit = 1});
        EXPECT(scheduler.BeforeHold());
        EXPECT(scheduler.TakeUnits() == 1);  // 適用の単位だけ(現実の時間は要らない)
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 0, .unit = 1}));
        EXPECT(!scheduler.BeforeHold());
        scheduler.AddTicks(5);
        EXPECT(scheduler.TakeUnits() == 0);  // 時間があっても止まる場所の先へは進まない

        // 流し直して止まる場所へ: その刻みの境界でフレームを切る(次のフレームが境界から始まる)
        scheduler.ClearBacklog();
        scheduler.Rewind(0);
        scheduler.HoldAt({.tick = 4, .unit = 1});
        EXPECT(scheduler.TakeUnits() == 12);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 4, .unit = 0}));
        EXPECT(scheduler.TakeUnits() == 1);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 4, .unit = 1}));

        // プレイ: 止まる場所を外すと、刻みの途中から最後の単位まで進む(その先は現実の時間)
        scheduler.ClearHold();
        EXPECT(scheduler.TakeUnits() == 2);
        EXPECT((scheduler.Cursor() == SimCursor{.tick = 5, .unit = 0}));
        EXPECT(scheduler.PendingTicks() == 0.0);
    }

    // 先に進める(T-1575・D-745・ADR-0621): 静かなフレームは現実の時間より最大 2 ティック先まで進め、それを超えない。
    // 1 ティックが予算の余りに丸ごと入らない重さなら先に進めない。止まる刻みも越えない
    void TestLeadTicks() {
        const std::vector<double> light = {0.5, 1.0};
        SimScheduler scheduler(2);
        scheduler.SetLeadTicks(5);  // 上限を超えた値は 2
        EXPECT(scheduler.LeadTicks() == frame::MAX_LEAD_TICKS);

        double maxAhead = 0.0;
        for (int frame = 0; frame < 120; ++frame) {
            scheduler.AddRealTime(1.0 / 60.0);
            SimCursor cursor = scheduler.Cursor();
            const uint32_t count = scheduler.TakeUnits();
            for (uint32_t index = 0; index < count; ++index) {
                scheduler.ReportUnitTime(cursor.unit, light[cursor.unit]);
                if (++cursor.unit == scheduler.UnitsPerTick())
                    cursor = {.tick = cursor.tick + 1, .unit = 0};
            }

            scheduler.ReportRenderTime(2.0);
            const double ahead = static_cast<double>(scheduler.Cursor().tick) - scheduler.RealTimeTick();
            EXPECT(ahead <= 2.0 + 1e-9);
            EXPECT(scheduler.AheadTicks() <= 2.0 + 1e-9);
            maxAhead = std::max(maxAhead, scheduler.AheadTicks());
        }

        EXPECT(maxAhead > 1.0);  // 軽い世界では実際に先へ進んでいる

        // 先に進めない(0)なら、今までどおり現実の時間を越えない
        SimScheduler noLead(2);
        RunFrames(noLead, 120, 1.0 / 60.0, light);
        EXPECT(noLead.AheadTicks() == 0.0);

        // 1 ティックが予算に入らない重さ(10 + 10 ms > 16.7 − 2 − 1)では先に進めない
        const std::vector<double> heavy = {10.0, 10.0};
        SimScheduler heavyLead(2);
        heavyLead.SetLeadTicks(2);
        RunFrames(heavyLead, 120, 1.0 / 60.0, heavy);
        EXPECT(heavyLead.AheadTicks() == 0.0);

        // たまに重いティックが来る(山)なら、平均が軽くても、山が減るまで先に進めない(T-1593)
        SimScheduler spiky(2);
        spiky.SetLeadTicks(2);
        RunFrames(spiky, 120, 1.0 / 60.0, light);
        EXPECT(spiky.AheadTicks() > 1.0);
        spiky.ReportUnitTime(1, 14.0);  // 1 回だけ重い(平均は約 2.3 ms のまま・山 0.5 + 14 > 予算 16.7 − 2 − 1)
        EXPECT(spiky.UnitMilliseconds(1) < 3.0);
        const uint64_t before = spiky.Cursor().tick;
        spiky.AddRealTime(1.0 / 60.0);
        EXPECT(spiky.TakeUnits() == 0);  // 先に進めてあった分を使う(山が減るまで新しいティックを先に足さない)
        EXPECT(spiky.Cursor().tick == before);

        // 止まる刻みは越えない
        SimScheduler stopping(2);
        stopping.SetLeadTicks(2);
        stopping.SetStopTick(10);
        RunFrames(stopping, 120, 1.0 / 60.0, light);
        EXPECT(stopping.Cursor().tick == 10);
    }

}  // namespace

int main() {
    TestRealTimeRates();
    TestWorldSpeed();
    TestBudget();
    TestOverlapCredit();
    TestHeavySpansFrames();
    TestUnitHeavierThanBudget();
    TestUnmeasuredIsCautious();
    TestCatchUpLimit();
    TestStopTick();
    TestBreakIntervalAndRewind();
    TestCatchUpAfterRewind();
    TestHold();
    TestLeadTicks();
    if (failureCount == 0)
        std::printf("sim_scheduler_test: OK\n");

    return failureCount == 0 ? 0 : 1;
}
