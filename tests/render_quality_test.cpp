// render_quality_test.cpp — frame/render_quality(描画の質を下げてフレームに収める段の決め方。T-1576・D-745)を CPU だけで確かめる。
// GPU の代わりに「段ごとの描画の時間 = 負荷 ÷ 読む間隔 + 決まった分」を決めておき、3 フレーム遅れで報告する(タイムスタンプの遅れ)。
// 失敗すると失敗した条件と行を表示して 1 を返す(ctest が落ちる)。
#include "frame/render_quality.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>

namespace {

    using namespace bicameral;
    using frame::RenderQualityGovernor;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    constexpr double FIXED_MILLISECONDS = 1.0;  // 段に依らない描画の分
    constexpr uint32_t REPORT_DELAY = 3;        // タイムスタンプが届くまでのフレーム

    struct Run {
        uint32_t maxLevel = 0;
        uint64_t overFrames = 0;  // 描画 + シミュが 1 フレームを超えたフレーム(段を決めた後の値で)
    };

    // frames フレーム回す。描画の時間 = load ÷ その段の読む間隔 + 決まった分
    Run RunFrames(RenderQualityGovernor& governor, int frames, double load, double simMilliseconds) {
        Run run;
        std::deque<uint32_t> inFlight;
        for (int frame = 0; frame < frames; ++frame) {
            inFlight.push_back(governor.Level());
            if (inFlight.size() <= REPORT_DELAY)
                continue;

            const uint32_t level = inFlight.front();
            inFlight.pop_front();
            const double render = (load / frame::DebugViewQualityLevels()[level].marchStride) + FIXED_MILLISECONDS;
            if (render + simMilliseconds > 1000.0 / 60.0)
                ++run.overFrames;

            governor.Report(level, render, simMilliseconds);
            run.maxLevel = std::max(run.maxLevel, governor.Level());
        }

        return run;
    }

    // 軽い描画では段を下げない
    void TestLightStays() {
        RenderQualityGovernor governor(frame::DebugViewQualityLevels());
        const Run run = RunFrames(governor, 600, 4.0, 3.0);
        EXPECT(run.maxLevel == 0);
        EXPECT(governor.Changes() == 0);
    }

    // 重い数秒は速く下げてフレームに収め、負荷が去るとゆっくり元の段に戻る(ばたつかない)
    void TestHeavyThenRecover() {
        RenderQualityGovernor governor(frame::DebugViewQualityLevels());
        // 段 0 = 19 ms・段 1 = 10 ms・段 2 = 7 ms(シミュ 2 ms・線 15.7 ms)→ 段 1 で収まる
        const Run heavy = RunFrames(governor, 300, 18.0, 2.0);
        EXPECT(governor.Level() == 1);
        EXPECT(heavy.overFrames <= 10);   // 超えたのは下げるまでの数フレームだけ
        EXPECT(governor.Changes() == 1);  // 上げてまた下げる、を繰り返さない(段 0 の 19 ms は上げても入らない)

        const Run light = RunFrames(governor, 300, 4.0, 2.0);
        EXPECT(governor.Level() == 0);
        EXPECT(light.maxLevel == 1);
        EXPECT(governor.Changes() == 2);
    }

    // とても重い時は何段でも下げる(下げ切っても超えるなら最後の段のまま)
    void TestVeryHeavy() {
        RenderQualityGovernor governor(frame::DebugViewQualityLevels());
        RunFrames(governor, 300, 80.0, 2.0);
        EXPECT(governor.Level() == governor.LevelCount() - 1);
    }

    // 段を固定する(比べる時)と、重くても変えない
    void TestFixed() {
        RenderQualityGovernor governor(frame::DebugViewQualityLevels());
        governor.Fix(2);
        RunFrames(governor, 300, 40.0, 2.0);
        EXPECT(governor.Level() == 2);
        governor.Fix(99);  // 範囲を超えた値は最後の段
        EXPECT(governor.Level() == governor.LevelCount() - 1);
    }

    // 画質優先のモード(30 fps)の線では、60 fps なら下げる重さでも下げない
    void TestQualityMode() {
        RenderQualityGovernor governor(frame::DebugViewQualityLevels(), {.frameMilliseconds = 1000.0 / 30.0});
        RunFrames(governor, 300, 18.0, 2.0);
        EXPECT(governor.Level() == 0);
    }

}  // namespace

int main() {
    TestLightStays();
    TestHeavyThenRecover();
    TestVeryHeavy();
    TestFixed();
    TestQualityMode();
    if (failureCount == 0)
        std::printf("render_quality_test: OK\n");

    return failureCount == 0 ? 0 : 1;
}
