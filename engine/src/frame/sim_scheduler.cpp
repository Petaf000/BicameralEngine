// sim_scheduler.cpp — 1 フレームに投げるシミュの単位の数(T-0012、ADR-0011)。考え方は sim_scheduler.h。
#include "frame/sim_scheduler.h"

#include <algorithm>
#include <cmath>

namespace bicameral::frame {
    namespace {

        double Blend(double average, double sample, double weight) {
            return average <= 0.0 ? sample : average + (sample - average) * weight;
        }

    }  // namespace

    SimScheduler::SimScheduler(uint32_t unitsPerTick, const SimSchedulerSettings& settings)
        : m_settings(settings),
          m_unitsPerTick(std::max(unitsPerTick, 1u)),
          m_unitMilliseconds(m_unitsPerTick, 0.0),
          m_unitPeakMilliseconds(m_unitsPerTick, 0.0) {}

    void SimScheduler::AddRealTime(double seconds, double speedScale) {
        if (seconds <= 0.0)
            return;

        const double speed = std::max(speedScale, 0.0);
        m_pendingTicks += seconds * m_settings.ticksPerSecond * speed;

        // 未処理が上限を超えたら、超えた分は捨てる(追いつこうとして重くなり続けるのを防ぐ。世界が遅くなる。D-202)。
        // 早送りの間は上限に速さを掛ける(上限は現実の時間で約 133 ms 分のまま。T-1578)
        const double backlogLimit = m_settings.maxBacklogTicks * std::max(speed, 1.0);
        if (m_pendingTicks > backlogLimit) {
            const double dropped = std::floor(m_pendingTicks - backlogLimit);
            m_droppedTicks += static_cast<uint64_t>(dropped);
            m_pendingTicks -= dropped;
        }
    }

    void SimScheduler::ReportUnitTime(uint32_t unit, double gpuMilliseconds) {
        if (unit >= m_unitsPerTick)
            return;

        // 山は 0 の時間(何も投げなかった単位)でも減る(でないと、たまに重い単位の山が減らずに先に進めなくなる)
        m_unitPeakMilliseconds[unit] = std::max(gpuMilliseconds, m_unitPeakMilliseconds[unit] * m_settings.peakDecay);
        if (gpuMilliseconds <= 0.0)
            return;

        m_unitMilliseconds[unit] = Blend(m_unitMilliseconds[unit], gpuMilliseconds, m_settings.smoothing);
    }

    void SimScheduler::ReportRenderTime(double gpuMilliseconds) {
        if (gpuMilliseconds <= 0.0)
            return;

        m_renderMilliseconds = Blend(m_renderMilliseconds, gpuMilliseconds, m_settings.smoothing);
    }

    void SimScheduler::ReportOverlapCredit(double hiddenMilliseconds) {
        const double sample = std::max(hiddenMilliseconds, 0.0);
        m_overlapCreditMilliseconds += (sample - m_overlapCreditMilliseconds) * m_settings.smoothing;
    }

    // 描画の陰で進む分は描画の時間を超えない(描画が動いている間しか陰は無い)
    double SimScheduler::OverlapCreditMilliseconds() const {
        return std::min(m_overlapCreditMilliseconds, m_renderMilliseconds);
    }

    double SimScheduler::BudgetMilliseconds() const {
        const double frameMilliseconds = 1000.0 / m_settings.targetFps;
        return std::max(
            frameMilliseconds - m_renderMilliseconds - m_settings.marginMilliseconds + OverlapCreditMilliseconds(),
            m_settings.minBudgetMilliseconds);
    }

    // まだ測っていない単位は予算いっぱいと見なす(1 フレームに 1 つだけ投げて、測ってから増やす)
    double SimScheduler::EstimateMilliseconds(uint32_t unit, double budgetMilliseconds) const {
        const double measured = m_unitMilliseconds[unit];
        return measured > 0.0 ? measured : budgetMilliseconds;
    }

    // 1 ティックの全部の単位の見積もり(先に進めるティックが丸ごと予算に入るか。T-1575)。平均ではなく最近の山で見る
    // (たまに来る重いティックを先に進める分として足さない。T-1593)
    double SimScheduler::EstimateTickMilliseconds(double budgetMilliseconds) const {
        double sum = 0.0;
        for (uint32_t unit = 0; unit < m_unitsPerTick; ++unit)
            sum += std::max(EstimateMilliseconds(unit, budgetMilliseconds), m_unitPeakMilliseconds[unit]);

        return sum;
    }

    uint32_t SimScheduler::TakeUnits() {
        const double budget = BudgetMilliseconds();
        double used = 0.0;
        double usedPeak = 0.0;  // 同じ単位を最近の山で見積もった和(先に進めるかの判断だけ。T-1593)
        uint32_t count = 0;

        while (count < m_settings.maxUnitsPerFrame) {
            const bool startsTick = m_cursor.unit == 0;
            // 編集の状態の止まる場所(T-0509): そこで止まる。そこまでは流し直しと同じく現実の時間を待たない
            if (m_hold && !BeforeHold())
                break;

            if (startsTick && count > 0 && m_hold && m_cursor.tick == m_hold->tick)
                break;

            const bool catchingUp = CatchingUp() || BeforeHold();
            // 現実の時間より先へは m_leadTicks までしか進めない(流し直して追いつく間は別)
            if (startsTick && !catchingUp && m_pendingTicks < 1.0 - static_cast<double>(m_leadTicks))
                break;

            // 止まる刻みに着いた(--screenshot-tick)
            if (startsTick && m_cursor.tick >= m_stopTick)
                break;

            // 保存点を写す境界(巻き戻し。次のフレームの先頭で写す)
            if (startsTick && count > 0 && m_breakInterval > 0 && m_cursor.tick % m_breakInterval == 0)
                break;

            const double estimate = EstimateMilliseconds(m_cursor.unit, budget);
            if (count > 0 && used + estimate > budget)
                break;

            // 先に進めるティック(現実の時間ではまだ始めなくてよい)は、ティックの全部の単位が予算の余りに収まる静かなフレームだけ。
            // このフレームに積んだ単位も先に進めるティックも、平均ではなく最近の山で見る(重いティックと重なって 60 fps を割らない。T-1593)
            // (まだ測っていない単位は予算いっぱいと見なす = 測るまでは先に進めない。T-1575)
            const bool ahead = startsTick && !catchingUp && m_pendingTicks < 1.0;
            if (ahead && usedPeak + EstimateTickMilliseconds(budget) > budget)
                break;

            if (startsTick && !catchingUp)
                m_pendingTicks -= 1.0;

            used += estimate;
            usedPeak += std::max(estimate, m_unitPeakMilliseconds[m_cursor.unit]);
            ++count;
            if (++m_cursor.unit == m_unitsPerTick) {
                m_cursor.unit = 0;
                ++m_cursor.tick;
            }
        }

        m_lastUsedMilliseconds = used;

        return count;
    }

}  // namespace bicameral::frame
