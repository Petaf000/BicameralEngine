// world_speed.h — 作り手(ゲーム)が決める世界の時間の速さ(T-1578・ADR-0618・D-754・docs/design/06-simulation-loop.md §6)。
//
// 世界の時間の速さ = 世界時間 ÷ 現実の時間。0 = 止める・0 < 速さ < 1 = スロー・1 = 等速・1 < 速さ = 早送り。
// 1 ティックの中身は変えない(現実の時間との比だけが変わる。06 §6)ので、世界の結果(ティックごとのハッシュ)は速さに依らない。
// D-754(「負荷で遅れない」の読み方): 禁じるのは計算が追いつかずに世界が遅くなることだけで、演出として遅らせる・止める・早めるのは
// ゲームの自由。遅らせれば 1 ティックに使ってよい時間が増え(予算 ÷ 速さ)、早めれば減る(早送りの分も予算で数える。frame/weight_check)。
// データの流れ: 作り手(今は起動の引数 --world-speed と FrameLoop::SetWorldSpeed。ゲームの実行時の口〔Luau〕ができたらそこから)
//   → FrameLoop が TimeControl::AdvanceRealTime の gameSpeed に渡す → SimScheduler::AddRealTime(現実の時間 × 60 × 速さ)。
// エディタの速さのボタン(editor/time_control の TIME_SPEEDS)は道具で、これと掛け合わせる(重さの検査はゲームの速さだけを見る)。
#pragma once

namespace bicameral::frame {

    inline constexpr double WORLD_SPEED_PAUSED = 0.0;    // 止める(ティックを始めない。始めたティックは最後まで進む)
    inline constexpr double WORLD_SPEED_NORMAL = 1.0;    // 等速(既定)
    inline constexpr double MIN_WORLD_SPEED = 1.0 / 64;  // いちばん遅いスロー(仮。ADR-0618)
    inline constexpr double
        MAX_WORLD_SPEED = 16.0;  // いちばん速い早送り(仮。1 フレームに 16 ティック = 60 fps で予算 ÷ 16)

    // 作り手が渡してよい速さか(0 か、MIN〜MAX。NaN・負・範囲の外は誤り = 黙って丸めない)
    [[nodiscard]] constexpr bool IsValidWorldSpeed(double speed) {
        return speed == WORLD_SPEED_PAUSED || (speed >= MIN_WORLD_SPEED && speed <= MAX_WORLD_SPEED);
    }

}  // namespace bicameral::frame
