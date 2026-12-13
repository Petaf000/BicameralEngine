// queue_overlap.h — 2 つのキュー(シミュの COMPUTE キューと描画の DIRECT キュー)が GPU の上でどれだけ重なったかを数える計器
// (T-1643・ADR-0645。ADR-0641 = 非同期 compute を条件付きで採る、の測り)。
//
// データの流れ: 窓(frame/frame_loop)がシミュのリストの始めと終わりのタイムスタンプ(WorldFrameReadback)と描画のリストの始めと終わりを、
//   キューごとの GetClockCalibration で CPU の時計(QPC の ms)に揃え(QueueClock)→ AddSim / AddRender → 1 秒ごとに Advance が
//   「両方のキューで確かになった所まで」を数えて QueueOverlapWindow に足す → ログ(1 秒ごと・全体)。
// GPU を知らない純粋な計算(CPU だけの試験 tests/queue_overlap_test.cpp)。世界の結果には入らない(測るだけ)。
//
// 読み違えの計器(T-1644 の前提): 重ねるとシミュのタイムスタンプは描画の間ずっと伸びる(試作 alu × chain: 単独 3.5 → 重ねて 12.2 ms。
//   ADR-0641)。SimScheduler の単位ごとの GPU 時間はこの伸びた長さを重さと読む。そこで、描画と重ならなかった投入と重なった投入とで
//   「単位あたりの GPU 時間」を分けて出す(重なった ÷ 重ならなかった = 伸びの倍率)。
// 予算の読み方(T-1644・ADR-0651): 投入ごとに「描画と重ならなかったか・重なった長さ」を SimVerdict で返す。窓はそれで、
//   重ならなかった投入の単位の時間だけを SimScheduler の見積もりに使い、重なった投入からは「描画の陰で進んだ分」を予算に足す。
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace bicameral::frame {

    // 描画と重ならなかったと見なす重なり: 長さのこの割合か決まった長さ以下(2 つのキューの時計の揃えの揺れ〔GetClockCalibration の組ごとに
    // 数 µs〕とタイムスタンプの切れ目を重なりと数えない)。投入ごとと単位ごとの分け方に使う(T-1643・T-1644)
    inline constexpr double ALONE_OVERLAP_RATIO = 0.01;
    inline constexpr double ALONE_OVERLAP_MILLISECONDS = 0.02;

    [[nodiscard]] inline bool OverlapCountsAsAlone(double overlapMilliseconds, double lengthMilliseconds) {
        return overlapMilliseconds <= (lengthMilliseconds * ALONE_OVERLAP_RATIO > ALONE_OVERLAP_MILLISECONDS
                                           ? lengthMilliseconds * ALONE_OVERLAP_RATIO
                                           : ALONE_OVERLAP_MILLISECONDS);
    }

    // キューのタイムスタンプ → CPU の時計の ms(GetClockCalibration の 1 組。T-1594 の試作の ReadInterval と同じ揃え方)
    struct QueueClock {
        uint64_t gpuFrequency = 0;  // キューのタイムスタンプの 1 秒あたりの刻み
        uint64_t cpuFrequency = 0;  // QueryPerformanceFrequency
        uint64_t gpuReference = 0;  // GetClockCalibration の GPU の時刻
        uint64_t cpuReference = 0;  // 同じ瞬間の QPC

        [[nodiscard]] bool Valid() const { return gpuFrequency > 0 && cpuFrequency > 0; }
        // GPU の時刻を CPU の時計の ms へ(揃えた瞬間より前の時刻は負の差で戻す)
        [[nodiscard]] double Milliseconds(uint64_t gpuTimestamp) const;
        // QPC の値を同じ ms の物差しへ
        [[nodiscard]] double CpuMilliseconds(uint64_t qpc) const;
    };

    // 区切りの間に数えた量(1 秒ごと・全体)。ms はすべて CPU の時計に揃えた GPU の上の時間
    struct QueueOverlapWindow {
        // --- 長さ(区切りの中に切り取った分)---
        double spanMilliseconds = 0.0;     // 数えた区間の長さ(壁の時間)
        double renderMilliseconds = 0.0;   // 描画のリストが動いていた時間
        double simMilliseconds = 0.0;      // シミュのリストが動いていた時間
        double overlapMilliseconds = 0.0;  // 両方が同時に動いていた時間
        double busyMilliseconds = 0.0;     // どちらかが動いていた時間(= 描画 + シミュ − 重なり)

        // --- 回数と 1 回の最大(終わりが区切りに入ったもの)---
        uint64_t renderCount = 0;  // 描画のフレーム
        uint64_t simCount = 0;     // シミュの投入
        double renderMaxMilliseconds = 0.0;
        double simMaxMilliseconds = 0.0;
        double busyPerFrameMaxMilliseconds = 0.0;  // 1 フレームあたりの busy の最大(1 秒の区切りごとの平均のうち最大)

        // --- 単位あたりのシミュの GPU 時間(読み違えの計器)---
        uint64_t aloneSubmissions = 0;  // 描画と重ならなかった投入(重なりが長さの 1 % か 0.02 ms 以下)
        uint64_t aloneUnits = 0;
        double aloneUnitMilliseconds = 0.0;  // その投入の単位の GPU 時間の和
        uint64_t overlappedSubmissions = 0;
        uint64_t overlappedUnits = 0;
        double overlappedUnitMilliseconds = 0.0;

        void Add(const QueueOverlapWindow& other);
        // 区切り(1 秒・全体)を閉じる: 1 フレームあたりの busy をその区切りの平均で最大に足す(Advance は毎フレーム呼ぶので、そこでは見ない)
        void CloseInterval();

        [[nodiscard]] double BusyPerFrameMilliseconds() const;
        [[nodiscard]] double AloneMillisecondsPerUnit() const;
        [[nodiscard]] double OverlappedMillisecondsPerUnit() const;
    };

    // 数え終えたシミュの投入 1 つの分け方(AddSim の id で返す。T-1644)
    struct SimVerdict {
        uint64_t id = 0;
        bool alone = false;                // 描画と重ならなかった(重なりが長さの 1 % か 0.02 ms 以下)
        double lengthMilliseconds = 0.0;   // リストの始めから終わりまで
        double overlapMilliseconds = 0.0;  // そのうち描画と重なった長さ
        // 単位ごとの、描画と重なった長さ(AddSim に単位の終わりを渡した時だけ。単位 i はリストの始めか単位 i − 1 の終わりから)
        std::vector<double> unitOverlapMilliseconds;
    };

    class QueueOverlapMeter {
    public:
        // 終わったリストの始めと終わり(CPU の時計の ms)。キューごとに投げた順に届く(キューは 1 本ずつ流す)
        void AddRender(double beginMilliseconds, double endMilliseconds);
        // units: その投入の単位の数・unitMilliseconds: 単位の GPU 時間の和(SimScheduler が読むのと同じ測り)・
        // id: 数え終えた時に SimVerdict で返す印(呼ぶ側の読み戻しと組にする)・
        // unitEndsMilliseconds: 単位ごとの終わり(単位はリストの始めから続けて並ぶ。単位ごとの重なりを返す時だけ)
        void AddSim(double beginMilliseconds, double endMilliseconds, uint32_t units, double unitMilliseconds,
                    uint64_t id = 0, std::span<const double> unitEndsMilliseconds = {});

        // 両方のキューで確かになった所まで(この後に届く区間はそこより後に始まる)を数えて window に足す。
        // simIdleFromMilliseconds: シミュのリストが GPU に 1 つも無い時の「今」(この後のシミュは今より後に始まる)。
        // シミュが止まっている間も描画の分を進めるため(無ければ最後に届いたシミュの終わりで止まる)。
        // verdicts があれば、数え終えたシミュの投入の分け方を届いた順に後ろへ足す(T-1644)
        void Advance(QueueOverlapWindow& window, std::optional<double> simIdleFromMilliseconds = std::nullopt,
                     std::vector<SimVerdict>* verdicts = nullptr);

        // 数えずに残っている区間の数(試験と見張り)
        [[nodiscard]] size_t PendingCount() const { return m_render.size() + m_sim.size(); }

    private:
        struct RenderInterval {
            double begin = 0.0;
            double end = 0.0;
            bool counted = false;  // 回数と最大に数えた
        };

        struct SimInterval {
            double begin = 0.0;
            double end = 0.0;
            uint32_t units = 0;
            double unitMilliseconds = 0.0;
            uint64_t id = 0;
            std::vector<double> unitEnds;
        };

        [[nodiscard]] double OverlapWithRender(double begin, double end) const;
        void CountClipped(QueueOverlapWindow& window, double from, double to) const;
        void ClassifySims(QueueOverlapWindow& window, double horizon, std::vector<SimVerdict>* verdicts);
        void DropFinished(double horizon);

        std::vector<RenderInterval> m_render;
        std::vector<SimInterval> m_sim;
        std::optional<double> m_renderLatestEnd;
        std::optional<double> m_simLatestEnd;
        std::optional<double> m_counted;  // ここまで数えた(CPU の時計の ms)
    };

}  // namespace bicameral::frame
