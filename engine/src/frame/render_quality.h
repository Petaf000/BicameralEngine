// render_quality.h — 描画の質を下げてフレームに収める調整(T-1576・D-745・ADR-0612。docs/design/10-rendering.md §7)。
//
// 絵は 60 fps に固定し、重い数秒だけ描画の質を決まった順で下げ、落ち着いたら戻す。ここはその段を決めるだけの純粋な計算
// (GPU を知らない)で、CPU だけの試験(tests/render_quality_test.cpp)で確かめる。データの流れ:
//   描画の GPU の時間(フレームごとのタイムスタンプ。SimScheduler::ReportRenderTime と同じ測り)と、シミュが 1 フレームに要る時間
//   (1 ティックの見積もり × 1 フレームのティックの数)→ Report → 次のフレームの段(Current)→ 描画の定数(render/debug_view)
// 段を下げる: 描画 + シミュが「1 フレーム − 余裕」を続けて downFrames フレーム超えたら 1 段(速く)。
// 段を上げる: 1 つ上の段の描画の時間の見積もり(今の時間 × 下げた時に測った費用の比。まだ無ければ 2 倍)+ シミュが、上げる余裕を持って入るフレームが
//   upFrames 続いたら 1 段(ゆっくり)= 上げてすぐ超えて下げる、のばたつきを防ぐ。段を変えた後 settleFrames は数えない(タイムスタンプが遅れて届く)。
// 描画は世界を書き換えないので、段は世界の結果に入らない(ハッシュは段に依らない)。シミュの側の収め方(セルを粗くする D-725・
// 先に進めて山をならす T-1575)とは独立 = どちらも遅れない(D-468)。
#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace bicameral::frame {

    // 描画の質の 1 段。段 0 がいちばん良く、番号が大きいほど「絵として気にならない所から」削る(D-652)。
    // 描画の研究(M7)が欄を足していく。今の描画(render/debug_view = 見る体積の光線)が読むのは resolutionPercent と marchStride
    struct RenderQualityLevel {
        std::string_view name;  // ログ用(何が見えなくなるか)
        uint32_t resolutionPercent =
            100;  // 描く解像度(縦横それぞれの %。1〜100。小さい的に描いて引き伸ばす。T-1599・ADR-0630)
        uint32_t indirectInterval = 1;  // 間接光の解き直しの間隔(フレーム)。今の描画は間接光が無い(M7 で足す)
        uint32_t
            marchStride = 1;  // 見る体積の光線がセルを読む間隔(1 = 毎セル。k = k セルごとに読んで間を同じ値で埋める)
    };

    // 今の描画の段(順と、段ごとに何が見えなくなるか。T-1576・T-1599 のチケットと 10 §7)
    [[nodiscard]] std::span<const RenderQualityLevel> DebugViewQualityLevels();

    // 段の一覧に出てくる解像度(%)を重ねずに小さい順で(描画のリストを解像度ごとに前もって記録する。frame/frame_loop)
    [[nodiscard]] std::vector<uint32_t> ResolutionPercents(std::span<const RenderQualityLevel> levels);

    struct RenderQualitySettings {
        double frameMilliseconds = 1000.0 / 60.0;  // 絵の 1 フレーム(D-745 = 60 fps。画質優先のモードは 30 fps)
        double marginMilliseconds = 1.0;           // 見積もりの外れ・フレームの切れ目の隙間
        uint32_t downFrames = 2;                   // 超えたフレームがこれだけ続いたら下げる
        uint32_t upFrames = 90;                    // 上げても入るフレームがこれだけ続いたら上げる(60 fps で 1.5 秒)
        double upHeadroom = 0.85;                  // 上げる時は「1 フレーム − 余裕」のこの割合に入ること
        uint32_t settleFrames = 4;                 // 段を変えた後に数えないフレーム
        double smoothing = 0.2;                    // 段ごとの描画の時間の平均の重み
    };

    class RenderQualityGovernor {
    public:
        RenderQualityGovernor(std::span<const RenderQualityLevel> levels, const RenderQualitySettings& settings = {});

        // 終わったフレームの描画の GPU の時間(その時の段 measuredLevel で描いたもの)と、シミュが 1 フレームに要る時間
        void Report(uint32_t measuredLevel, double renderMilliseconds, double simMilliseconds);
        // 段を固定する(--render-quality <n>。比べる時)/ 自動に戻す
        void Fix(uint32_t level);
        void Release() { m_fixed = false; }

        [[nodiscard]] uint32_t Level() const { return m_level; }
        [[nodiscard]] const RenderQualityLevel& Current() const { return m_levels[m_level]; }
        [[nodiscard]] uint32_t LevelCount() const { return static_cast<uint32_t>(m_levels.size()); }
        [[nodiscard]] uint64_t Changes() const { return m_changes; }
        [[nodiscard]] const RenderQualitySettings& Settings() const { return m_settings; }
        [[nodiscard]] double LevelMilliseconds(uint32_t level) const { return m_levelMilliseconds[level]; }

    private:
        void ChangeLevel(uint32_t level);

        std::vector<RenderQualityLevel> m_levels;
        RenderQualitySettings m_settings;
        std::vector<double> m_levelMilliseconds;  // 段ごとの描画の時間の平均(0 = まだ測っていない。ログ用)
        std::vector<double> m_upperRatio;         // 段ごとの「1 つ上の段の費用 ÷ この段の費用」(0 = まだ測っていない)
        double m_ratioFromMilliseconds = 0.0;     // 下げる前の段の時間(下げた後の最初の時間で比を覚えるまで)
        uint32_t m_level = 0;
        bool m_fixed = false;
        uint32_t m_overFrames = 0;   // 続けて超えたフレーム
        uint32_t m_underFrames = 0;  // 続けて上げても入ったフレーム
        uint32_t m_settle = 0;       // 段を変えた後に数えない残りのフレーム
        uint64_t m_changes = 0;
    };

}  // namespace bicameral::frame
