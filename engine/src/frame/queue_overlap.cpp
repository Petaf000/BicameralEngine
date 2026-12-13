// queue_overlap.cpp — 2 つのキューの重なりを数える(T-1643・ADR-0645)。考え方は queue_overlap.h。
#include "frame/queue_overlap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace bicameral::frame {
    namespace {

        double Clip(double begin, double end, double from, double to) {
            return std::max(0.0, std::min(end, to) - std::max(begin, from));
        }

        double Divide(double sum, uint64_t count) {
            return count > 0 ? sum / static_cast<double>(count) : 0.0;
        }

    }  // namespace

    // --- QueueClock ---

    double QueueClock::Milliseconds(uint64_t gpuTimestamp) const {
        if (!Valid())
            return 0.0;

        // 差は符号付きで(揃えた瞬間より前に終わったリストもある)
        const double delta = gpuTimestamp >= gpuReference ? static_cast<double>(gpuTimestamp - gpuReference)
                                                          : -static_cast<double>(gpuReference - gpuTimestamp);

        return CpuMilliseconds(cpuReference) + (delta * 1000.0 / static_cast<double>(gpuFrequency));
    }

    double QueueClock::CpuMilliseconds(uint64_t qpc) const {
        if (cpuFrequency == 0)
            return 0.0;

        return static_cast<double>(qpc) * 1000.0 / static_cast<double>(cpuFrequency);
    }

    // --- QueueOverlapWindow ---

    void QueueOverlapWindow::Add(const QueueOverlapWindow& other) {
        spanMilliseconds += other.spanMilliseconds;
        renderMilliseconds += other.renderMilliseconds;
        simMilliseconds += other.simMilliseconds;
        overlapMilliseconds += other.overlapMilliseconds;
        busyMilliseconds += other.busyMilliseconds;

        renderCount += other.renderCount;
        simCount += other.simCount;
        renderMaxMilliseconds = std::max(renderMaxMilliseconds, other.renderMaxMilliseconds);
        simMaxMilliseconds = std::max(simMaxMilliseconds, other.simMaxMilliseconds);
        busyPerFrameMaxMilliseconds = std::max(busyPerFrameMaxMilliseconds, other.busyPerFrameMaxMilliseconds);

        aloneSubmissions += other.aloneSubmissions;
        aloneUnits += other.aloneUnits;
        aloneUnitMilliseconds += other.aloneUnitMilliseconds;
        overlappedSubmissions += other.overlappedSubmissions;
        overlappedUnits += other.overlappedUnits;
        overlappedUnitMilliseconds += other.overlappedUnitMilliseconds;
    }

    void QueueOverlapWindow::CloseInterval() {
        busyPerFrameMaxMilliseconds = std::max(busyPerFrameMaxMilliseconds, BusyPerFrameMilliseconds());
    }

    double QueueOverlapWindow::BusyPerFrameMilliseconds() const {
        return Divide(busyMilliseconds, renderCount);
    }

    double QueueOverlapWindow::AloneMillisecondsPerUnit() const {
        return Divide(aloneUnitMilliseconds, aloneUnits);
    }

    double QueueOverlapWindow::OverlappedMillisecondsPerUnit() const {
        return Divide(overlappedUnitMilliseconds, overlappedUnits);
    }

    // --- QueueOverlapMeter ---

    void QueueOverlapMeter::AddRender(double beginMilliseconds, double endMilliseconds) {
        if (endMilliseconds < beginMilliseconds)
            return;

        m_render.push_back({.begin = beginMilliseconds, .end = endMilliseconds});
        m_renderLatestEnd = std::max(m_renderLatestEnd.value_or(endMilliseconds), endMilliseconds);
    }

    void QueueOverlapMeter::AddSim(double beginMilliseconds, double endMilliseconds, uint32_t units,
                                   double unitMilliseconds, uint64_t id, std::span<const double> unitEndsMilliseconds) {
        if (endMilliseconds < beginMilliseconds)
            return;

        m_sim.push_back({.begin = beginMilliseconds,
                         .end = endMilliseconds,
                         .units = units,
                         .unitMilliseconds = unitMilliseconds,
                         .id = id,
                         .unitEnds = {unitEndsMilliseconds.begin(), unitEndsMilliseconds.end()}});
        m_simLatestEnd = std::max(m_simLatestEnd.value_or(endMilliseconds), endMilliseconds);
    }

    void QueueOverlapMeter::Advance(QueueOverlapWindow& window, std::optional<double> simIdleFromMilliseconds,
                                    std::vector<SimVerdict>* verdicts) {
        if (!m_renderLatestEnd)
            return;

        // シミュの側の確かな所: 届いた最後の終わり。GPU に 1 つも無ければ「今」まで(この後のシミュは今より後に始まる)
        std::optional<double> simBound = m_simLatestEnd;
        if (simIdleFromMilliseconds)
            simBound = std::max(simBound.value_or(*simIdleFromMilliseconds), *simIdleFromMilliseconds);
        if (!simBound)
            return;

        const double horizon = std::min(*m_renderLatestEnd, *simBound);
        double from = m_counted.value_or(std::numeric_limits<double>::max());
        if (!m_counted) {  // 最初: いちばん早い始まりから
            for (const RenderInterval& render : m_render)
                from = std::min(from, render.begin);
            for (const SimInterval& sim : m_sim)
                from = std::min(from, sim.begin);
        }
        if (horizon <= from)
            return;

        CountClipped(window, from, horizon);

        // 終わりが確かな所に入った描画: 回数と最大
        for (RenderInterval& render : m_render) {
            if (render.counted || render.end > horizon)
                continue;

            render.counted = true;
            ++window.renderCount;
            window.renderMaxMilliseconds = std::max(window.renderMaxMilliseconds, render.end - render.begin);
        }

        ClassifySims(window, horizon, verdicts);
        DropFinished(horizon);
        m_counted = horizon;
    }

    // 描画の区間と [begin, end) が重なった長さ(残っている描画の区間すべてと)
    double QueueOverlapMeter::OverlapWithRender(double begin, double end) const {
        double overlap = 0.0;
        for (const RenderInterval& render : m_render)
            overlap += Clip(render.begin, render.end, begin, end);

        return overlap;
    }

    // [from, to) に切り取った長さ・重なり・busy を足す(キューごとの区間は重ならない = 1 本ずつ流れる)
    void QueueOverlapMeter::CountClipped(QueueOverlapWindow& window, double from, double to) const {
        double render = 0.0;
        for (const RenderInterval& interval : m_render)
            render += Clip(interval.begin, interval.end, from, to);

        double sim = 0.0;
        double overlap = 0.0;
        for (const SimInterval& interval : m_sim) {
            sim += Clip(interval.begin, interval.end, from, to);
            const double begin = std::max(interval.begin, from);
            const double end = std::min(interval.end, to);
            if (end > begin)
                overlap += OverlapWithRender(begin, end);
        }

        window.spanMilliseconds += to - from;
        window.renderMilliseconds += render;
        window.simMilliseconds += sim;
        window.overlapMilliseconds += overlap;
        window.busyMilliseconds += render + sim - overlap;
    }

    // 終わりが確かな所に入ったシミュの投入: 回数・最大・描画と重なったかで単位あたりの GPU 時間を分ける。
    // その投入と重なり得る描画はもう全部届いている(この後の描画は確かな所より後に始まる)
    void QueueOverlapMeter::ClassifySims(QueueOverlapWindow& window, double horizon,
                                         std::vector<SimVerdict>* verdicts) {
        for (const SimInterval& sim : m_sim) {
            if (sim.end > horizon)
                continue;

            const double length = sim.end - sim.begin;
            const double overlap = OverlapWithRender(sim.begin, sim.end);
            const bool alone = OverlapCountsAsAlone(overlap, length);
            if (verdicts != nullptr) {
                SimVerdict verdict{
                    .id = sim.id, .alone = alone, .lengthMilliseconds = length, .overlapMilliseconds = overlap};
                double unitBegin = sim.begin;
                for (const double unitEnd : sim.unitEnds) {
                    verdict.unitOverlapMilliseconds.push_back(OverlapWithRender(unitBegin, unitEnd));
                    unitBegin = unitEnd;
                }
                verdicts->push_back(std::move(verdict));
            }

            ++window.simCount;
            window.simMaxMilliseconds = std::max(window.simMaxMilliseconds, length);
            if (sim.units == 0)
                continue;  // 抽出だけの投入は単位の重さに入らない

            if (alone) {
                ++window.aloneSubmissions;
                window.aloneUnits += sim.units;
                window.aloneUnitMilliseconds += sim.unitMilliseconds;
            } else {
                ++window.overlappedSubmissions;
                window.overlappedUnits += sim.units;
                window.overlappedUnitMilliseconds += sim.unitMilliseconds;
            }
        }
    }

    // 数え終えた区間を捨てる。描画は、残っているシミュと重なり得る間は持っておく(シミュの分け方に要る)
    void QueueOverlapMeter::DropFinished(double horizon) {
        std::erase_if(m_sim, [horizon](const SimInterval& sim) { return sim.end <= horizon; });

        double keepFrom = horizon;
        for (const SimInterval& sim : m_sim)
            keepFrom = std::min(keepFrom, sim.begin);

        std::erase_if(m_render,
                      [keepFrom](const RenderInterval& render) { return render.counted && render.end <= keepFrom; });
    }

}  // namespace bicameral::frame
