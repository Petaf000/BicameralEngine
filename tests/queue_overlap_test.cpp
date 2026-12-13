// queue_overlap_test.cpp — frame/queue_overlap(2 つのキューの重なりを数える計器。T-1643・ADR-0645)を CPU だけで確かめる。
// 描画とシミュの区間を決めておき、重なり・busy・単位あたりの GPU 時間の分け方(重ならなかった / 重なった)と、
// 区間が遅れて届いても二重に数えないこと・シミュが止まっている間も描画の分が進むことを見る。
// 失敗すると失敗した条件と行を表示して 1 を返す(ctest が落ちる)。
#include "frame/queue_overlap.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <vector>

namespace {

    using namespace bicameral;
    using frame::QueueOverlapMeter;
    using frame::QueueOverlapWindow;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    bool Near(double value, double expected) {
        return std::fabs(value - expected) < 1e-9;
    }

    // 重ねない形(--sim-on-direct と同じ並び): シミュ 4 ms → 描画 8 ms を 3 フレーム。重なり 0・busy = 和・全部「重ならなかった」
    void SerialFrames() {
        QueueOverlapMeter meter;
        for (int frame = 0; frame < 3; ++frame) {
            const double start = frame * 20.0;
            meter.AddSim(start, start + 4.0, 2, 3.0);
            meter.AddRender(start + 4.0, start + 12.0);
        }

        QueueOverlapWindow window;
        meter.Advance(window);
        // 確かな所 = 描画とシミュの最後の終わりの小さい方(シミュ 44)。最後の描画(44〜52)は次に回る
        EXPECT(Near(window.spanMilliseconds, 44.0));
        EXPECT(Near(window.simMilliseconds, 12.0));
        EXPECT(Near(window.renderMilliseconds, 16.0));
        EXPECT(Near(window.overlapMilliseconds, 0.0));
        EXPECT(Near(window.busyMilliseconds, 28.0));
        EXPECT(window.renderCount == 2);
        EXPECT(window.simCount == 3);
        EXPECT(window.aloneSubmissions == 3 && window.overlappedSubmissions == 0);
        EXPECT(Near(window.AloneMillisecondsPerUnit(), 1.5));
        EXPECT(Near(window.BusyPerFrameMilliseconds(), 14.0));

        // 次のフレームが届くと、残りの描画が数えられる(二重に数えない)
        meter.AddSim(60.0, 64.0, 2, 3.0);
        meter.AddRender(64.0, 72.0);
        QueueOverlapWindow next;
        meter.Advance(next);
        EXPECT(Near(next.spanMilliseconds, 20.0));
        EXPECT(Near(next.renderMilliseconds, 8.0));
        EXPECT(Near(next.simMilliseconds, 4.0));
        EXPECT(next.renderCount == 1 && next.simCount == 1);
    }

    // 重ねる形: 描画 0〜8 ms・シミュ 2〜14 ms(描画の間に伸びた)。重なり 6・busy 14。単位あたりは「重なった」へ
    void OverlappedFrame() {
        QueueOverlapMeter meter;
        meter.AddRender(0.0, 8.0);
        meter.AddSim(2.0, 14.0, 4, 12.0);
        meter.AddRender(20.0, 28.0);       // 次のフレームの描画(確かな所を 14 まで進める)
        meter.AddSim(30.0, 33.0, 4, 3.0);  // 描画と重ならない投入(単独)

        QueueOverlapWindow window;
        meter.Advance(window);  // 確かな所 = min(28, 33) = 28
        EXPECT(Near(window.overlapMilliseconds, 6.0));
        EXPECT(Near(window.simMilliseconds, 12.0));
        EXPECT(Near(window.renderMilliseconds, 16.0));
        EXPECT(Near(window.busyMilliseconds, 22.0));
        EXPECT(window.overlappedSubmissions == 1 && window.aloneSubmissions == 0);
        EXPECT(Near(window.OverlappedMillisecondsPerUnit(), 3.0));

        meter.AddRender(40.0, 48.0);
        QueueOverlapWindow next;
        meter.Advance(next);  // 確かな所 = 33
        EXPECT(next.aloneSubmissions == 1);
        EXPECT(Near(next.AloneMillisecondsPerUnit(), 0.75));

        // 全体を足すと、伸びの倍率 = 3.0 / 0.75 = ×4(読み違えが見える)
        window.Add(next);
        EXPECT(Near(window.OverlappedMillisecondsPerUnit() / window.AloneMillisecondsPerUnit(), 4.0));
    }

    // シミュが止まっている間(時間を止めた・単位が無い)も、GPU に 1 つも無いと教えれば描画の分が進む
    void SimIdle() {
        QueueOverlapMeter meter;
        meter.AddRender(0.0, 8.0);
        meter.AddRender(16.0, 24.0);

        QueueOverlapWindow stuck;
        meter.Advance(stuck);  // シミュが 1 度も届いていない = 確かな所が無い
        EXPECT(Near(stuck.spanMilliseconds, 0.0));

        QueueOverlapWindow window;
        meter.Advance(window, 30.0);
        EXPECT(Near(window.renderMilliseconds, 16.0));
        EXPECT(Near(window.busyMilliseconds, 16.0));
        EXPECT(window.renderCount == 2);
        EXPECT(meter.PendingCount() == 0);
    }

    // 区切りをまたぐシミュ: 前の区切りで途中まで数え、残りを次で数える(長さの和は 1 本分)
    void SimAcrossWindows() {
        QueueOverlapMeter meter;
        meter.AddRender(0.0, 10.0);
        meter.AddSim(5.0, 25.0, 1, 20.0);
        meter.AddRender(12.0, 15.0);  // 確かな所 = min(15, 25) = 15

        QueueOverlapWindow first;
        meter.Advance(first);
        EXPECT(Near(first.simMilliseconds, 10.0));
        EXPECT(Near(first.overlapMilliseconds, 8.0));
        EXPECT(first.simCount == 0);  // 終わりがまだ確かでない

        meter.AddRender(30.0, 40.0);
        QueueOverlapWindow second;
        meter.Advance(second);  // 確かな所 = 25
        EXPECT(Near(second.simMilliseconds, 10.0));
        EXPECT(Near(second.overlapMilliseconds, 0.0));
        EXPECT(second.simCount == 1 && second.overlappedSubmissions == 1);
    }

    // 投入ごとの分け方(T-1644): id ごとに、重ならなかったか・長さ・描画と重なった長さを届いた順に返す
    void Verdicts() {
        QueueOverlapMeter meter;
        meter.AddRender(0.0, 8.0);
        const std::vector<double> unitEnds{4.0, 8.0, 10.0};
        meter.AddSim(2.0, 10.0, 3, 8.0, 11, unitEnds);  // 描画と 6 ms 重なる(単位ごとに 2・4・0 ms)
        meter.AddSim(10.0, 11.0, 2, 1.0, 12);           // 重ならない
        meter.AddRender(20.0, 28.0);
        meter.AddSim(28.0, 28.01, 0, 0.0, 13);  // 抽出だけ(揺れの 0.02 ms 以下 = 重ならない)

        QueueOverlapWindow window;
        std::vector<frame::SimVerdict> verdicts;
        meter.Advance(window, std::nullopt, &verdicts);  // 確かな所 = min(28, 28.01) = 28
        EXPECT(verdicts.size() == 2);
        EXPECT(verdicts.size() == 2 && verdicts[0].id == 11 && !verdicts[0].alone);
        EXPECT(verdicts.size() == 2 && Near(verdicts[0].lengthMilliseconds, 8.0));
        EXPECT(verdicts.size() == 2 && Near(verdicts[0].overlapMilliseconds, 6.0));
        EXPECT(verdicts.size() == 2 && verdicts[1].id == 12 && verdicts[1].alone);
        EXPECT(verdicts.size() == 2 && verdicts[0].unitOverlapMilliseconds.size() == 3);
        EXPECT(verdicts.size() == 2 && verdicts[0].unitOverlapMilliseconds.size() == 3 &&
               Near(verdicts[0].unitOverlapMilliseconds[0], 2.0) && Near(verdicts[0].unitOverlapMilliseconds[1], 4.0) &&
               Near(verdicts[0].unitOverlapMilliseconds[2], 0.0));
        EXPECT(verdicts.size() == 2 && verdicts[1].unitOverlapMilliseconds.empty());  // 単位の終わりを渡さなければ空
        EXPECT(frame::OverlapCountsAsAlone(0.02, 1.0) && !frame::OverlapCountsAsAlone(0.03, 1.0));
        EXPECT(frame::OverlapCountsAsAlone(0.09, 10.0) && !frame::OverlapCountsAsAlone(0.11, 10.0));

        meter.AddRender(40.0, 48.0);
        meter.AddSim(48.0, 49.0, 1, 1.0, 14);
        meter.Advance(window, std::nullopt, &verdicts);
        EXPECT(verdicts.size() == 3 && verdicts[2].id == 13 && verdicts[2].alone);

        // 区切りを閉じると 1 フレームあたりの busy を最大に足す(Advance では足さない)
        EXPECT(Near(window.busyPerFrameMaxMilliseconds, 0.0));
        window.CloseInterval();
        EXPECT(window.busyPerFrameMaxMilliseconds > 0.0);
    }

    // 時計の揃え: GPU 10 MHz・QPC 10 MHz。揃えた瞬間の前後を符号付きで戻す
    void Clock() {
        const frame::QueueClock clock{.gpuFrequency = 10'000'000,
                                      .cpuFrequency = 10'000'000,
                                      .gpuReference = 1'000'000,
                                      .cpuReference = 5'000'000};
        EXPECT(Near(clock.Milliseconds(1'000'000), 500.0));
        EXPECT(Near(clock.Milliseconds(1'010'000), 501.0));
        EXPECT(Near(clock.Milliseconds(990'000), 499.0));
        EXPECT(Near(clock.CpuMilliseconds(5'010'000), 501.0));
        EXPECT(!frame::QueueClock{}.Valid());
    }

}  // namespace

int main() {
    SerialFrames();
    OverlappedFrame();
    SimIdle();
    SimAcrossWindows();
    Verdicts();
    Clock();

    if (failureCount > 0)
        return 1;

    std::printf("queue_overlap: OK\n");

    return 0;
}
