// lab_comparison.cpp — 実験室で 2 つの実験を並べて比べる(lab_comparison.h)。
#include "sim/lab_comparison.h"

#include <format>

namespace bicameral::sim {

    namespace {

        struct BranchResult {
            std::vector<LabGaugeSample> gauge;
            LabRecording recording;
        };

        // 段取りの片方を初めの箱から流す。保存点までのハッシュが元の実験と違う・GPU と CPU が食い違う、は失敗
        std::expected<BranchResult, std::string> RunBranch(LabSession& session, const LabComparisonPlan& plan,
                                                           bool withChange) {
            const char* name = withChange ? "B" : "A";
            if (auto replayed = session.Replay(MakeLabBranchRecording(plan, withChange)); !replayed)
                return std::unexpected(std::format("実験 {} を流せない: {}", name, replayed.error()));

            if (const auto& mismatch = session.Mismatch(); mismatch)
                return std::unexpected(std::format("実験 {} の刻み {} で GPU と CPU が食い違った: {}", name,
                                                   mismatch->tick, mismatch->what));

            if (const auto divergence = session.ReplayDivergence(); divergence)
                return std::unexpected(
                    std::format("実験 {} が保存点までに元の実験と違った(刻み {})", name, *divergence));

            return BranchResult{.gauge = session.Gauge(), .recording = session.Recording()};
        }

        // 新しい世界の側: 待たずに投げた再生を終えるまで待ち、計器が刻み 0 から全部あることを確かめる
        std::expected<BranchResult, std::string> RunBranch(LabWorldSession& session, const LabComparisonPlan& plan,
                                                           bool withChange) {
            const char* name = withChange ? "B" : "A";
            const LabRecording branch = MakeLabBranchRecording(plan, withChange);
            auto replayed = session.Replay(branch);
            if (replayed)
                replayed = session.Finish();

            if (!replayed)
                return std::unexpected(std::format("実験 {} を流せない: {}", name, replayed.error()));

            if (const auto divergence = session.ReplayDivergence(); divergence)
                return std::unexpected(
                    std::format("実験 {} が保存点までに元の実験と違った(ティック {})", name, *divergence));

            const std::vector<LabGaugeSample>& gauge = session.Gauge();
            if (gauge.size() != branch.tickCount || (!gauge.empty() && gauge.front().tick != 0))
                return std::unexpected(std::format("実験 {} の計器の値が {} 個(ティック {} 個ぶん)", name, gauge.size(),
                                                   branch.tickCount));

            return BranchResult{.gauge = gauge, .recording = session.Recording()};
        }

        template <class Session>
        std::expected<LabComparison, std::string> RunBothBranches(Session& session, const LabComparisonPlan& plan) {
            if (plan.tickCount == 0)
                return std::unexpected("流す刻みの数が 0");

            auto a = RunBranch(session, plan, false);
            if (!a)
                return std::unexpected(a.error());

            auto b = RunBranch(session, plan, true);
            if (!b)
                return std::unexpected(b.error());

            LabComparison comparison = {.savePointTick = plan.savePoint.tickCount,
                                        .gaugeCell = session.GaugeCell(),
                                        .a = std::move(a->gauge),
                                        .b = std::move(b->gauge),
                                        .recordingA = std::move(a->recording),
                                        .recordingB = std::move(b->recording)};
            comparison.firstDifference = FirstGaugeDifference(comparison.a, comparison.b);

            return comparison;
        }

    }  // namespace

    std::expected<LabComparison, std::string> RunLabComparison(LabSession& session, const LabComparisonPlan& plan) {
        return RunBothBranches(session, plan);
    }

    std::expected<LabComparison, std::string> RunLabComparison(LabWorldSession& session,
                                                               const LabComparisonPlan& plan) {
        const bool everyTick = session.GaugeEveryTick();
        session.SetGaugeEveryTick(true);
        auto comparison = RunBothBranches(session, plan);
        session.SetGaugeEveryTick(everyTick);

        return comparison;
    }

}  // namespace bicameral::sim
