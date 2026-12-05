// render_quality.cpp — 描画の質の段を決める(T-1576)。考え方は render_quality.h。
#include "frame/render_quality.h"

#include <algorithm>
#include <array>

namespace bicameral::frame {
    namespace {

        // 今の描画(見る体積の光線)の段。読む間隔を広げるほど、細い(1〜数セル幅の)濃さの変化が粗く・ぼやけて見える。
        // 解像度と間接光の欄は描画の研究(M7)が中身を入れる(順は「間接光の追従 → 解像度 → 細部」の予定。10 §7)
        constexpr std::array<RenderQualityLevel, 4> DEBUG_VIEW_LEVELS = {{
            {.name = "全部", .marchStride = 1},
            {.name = "見る体積を 2 セルごと(1 セル幅の縞が見えにくい)", .marchStride = 2},
            {.name = "見る体積を 3 セルごと", .marchStride = 3},
            {.name = "見る体積を 4 セルごと(薄い煙の縁が段になる)", .marchStride = 4},
        }};

        constexpr double MAX_UPPER_RATIO = 8.0;  // 1 段上げた時の費用の比の上限(測りの揺れで極端な値を覚えない)

        double Blend(double average, double sample, double weight) {
            return average <= 0.0 ? sample : average + (sample - average) * weight;
        }

    }  // namespace

    std::span<const RenderQualityLevel> DebugViewQualityLevels() {
        return DEBUG_VIEW_LEVELS;
    }

    RenderQualityGovernor::RenderQualityGovernor(std::span<const RenderQualityLevel> levels,
                                                 const RenderQualitySettings& settings)
        : m_levels(levels.begin(), levels.end()), m_settings(settings) {
        if (m_levels.empty())
            m_levels.push_back({.name = "全部"});

        m_levelMilliseconds.assign(m_levels.size(), 0.0);
        m_upperRatio.assign(m_levels.size(), 0.0);
    }

    void RenderQualityGovernor::Fix(uint32_t level) {
        m_fixed = true;
        ChangeLevel(std::min(level, LevelCount() - 1));
    }

    void RenderQualityGovernor::ChangeLevel(uint32_t level) {
        if (level == m_level)
            return;

        // 下げた時は、下げる前の段の時間と下げた後の最初の時間から、1 つ上の段の費用の比を覚える(上げる時の見積もり)
        m_ratioFromMilliseconds = level > m_level ? m_levelMilliseconds[m_level] : 0.0;
        m_level = level;
        m_overFrames = 0;
        m_underFrames = 0;
        m_settle = m_settings.settleFrames;
        ++m_changes;
    }

    void RenderQualityGovernor::Report(uint32_t measuredLevel, double renderMilliseconds, double simMilliseconds) {
        if (measuredLevel >= LevelCount() || renderMilliseconds <= 0.0)
            return;

        m_levelMilliseconds[measuredLevel] = Blend(m_levelMilliseconds[measuredLevel], renderMilliseconds,
                                                   m_settings.smoothing);
        if (m_fixed)
            return;

        // 段を変えた後、前の段で描いたフレームの時間が届く間は数えない
        if (m_settle > 0 || measuredLevel != m_level) {
            m_settle -= m_settle > 0 ? 1 : 0;
            return;
        }

        if (m_ratioFromMilliseconds > 0.0) {
            m_upperRatio[m_level] = std::clamp(m_ratioFromMilliseconds / renderMilliseconds, 1.0, MAX_UPPER_RATIO);
            m_ratioFromMilliseconds = 0.0;
        }

        const double line = m_settings.frameMilliseconds - m_settings.marginMilliseconds;

        // --- 下げる(速く)---
        const bool over = renderMilliseconds + simMilliseconds > line;
        m_overFrames = over ? m_overFrames + 1 : 0;
        if (over && m_overFrames >= m_settings.downFrames && m_level + 1 < LevelCount()) {
            ChangeLevel(m_level + 1);
            return;
        }

        // --- 上げる(ゆっくり)。1 つ上の段の時間 = 今の時間 × 下げた時に測った費用の比(まだ無ければ 2 倍と見なす)。
        // 上の段の古い平均そのものは使わない(重かった時の値のままで、負荷が去っても上がれなくなる)
        if (m_level == 0)
            return;

        const double ratio = m_upperRatio[m_level] > 0.0 ? m_upperRatio[m_level] : 2.0;
        const bool fits = renderMilliseconds * ratio + simMilliseconds <= line * m_settings.upHeadroom;
        m_underFrames = fits ? m_underFrames + 1 : 0;
        if (m_underFrames >= m_settings.upFrames)
            ChangeLevel(m_level - 1);
    }

}  // namespace bicameral::frame
