# T-1406 frame_loop の投げる・読み戻す・重さの見張りを世界の口へ(付け替えの列 R-2)

- Status: Todo
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(frame_loop.cpp 3195 行。2 時間を超えたら関数の束で分ける = design-rehome §3 の注)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(フレームの芯の行)・§3(R-2)/ 決定: D-726・ADR-0547 / 前: T-1405(R-1)/ 次: R-3

## 目的(1〜2 行)
frame_loop の SubmitSim・CollectSimSubmissions・ReportSimReadback・ReportEvents・WatchWeight と sim/tick_cost が、ProbeSim でなく `sim::World` だけを見る。
仮の世界は `ProbeWorld` の裏のまま(中身は変えない)。

## 完了条件(チェックできる形で)
- [ ] FrameLoopParts が `std::unique_ptr<sim::World>`(今は ProbeWorld)を持つ。まだ口に載らない所(覗き窓・面に沿って・写しの早送り・指標・保存点・表の差し替え = R-3〜R-5・R-8 以降)は `ProbeWorld::Probe()` から
- [ ] SubmitSim は `WorldFrameInput` で記録(覗き窓と面に沿っての抽出の後のフックは `SetProbeExtractHook` へ)
- [ ] 読み戻しは `WorldFrameReadback`(`m_latestHash` は `WorldTickSummary`・再生のハッシュは `WorldHash()`)。伝導のグラフのカウンタ・トレースは `LastProbeReadback()`
- [ ] ReportEvents は `WorldEvent`(ログの文は今と同じ: 場所のセルは `detail` の語から。または見る体積の `CellOf(place)`)
- [ ] tick_cost(`TickCostAccumulator`)と WatchWeight は `WorldTickSummary`・`WorldFrameReadback` を受ける(weight_check の試験を直す)
- [ ] `ProbeSim::NextApplyTick`(static)の呼び出しを `World::NextApplyTick` に
- [ ] **合格: window_replay_*・window_play_*・window_blank_* のハッシュ列が前と同じ**(試験の期待を書き換えない)・weight_check・world_port・gpu_world_copy が通る

## 引き継ぎ(T-1405 の作業役から)
- `SIM_SLOT_COUNT = ProbeSim::FRAME_SLOT_COUNT`(frame_loop の 68 行あたり)は配列の大きさに使う定数 → 口の `FrameSlotCount()` は実行時の値なので、
  frame_loop 側は「上限の定数(4)+ 起動時に `FrameSlotCount() <= 上限` を確かめる」形が簡単(新しい世界も 4 で始める見込み)。
- `ProbeWorld` は移動できない(`World` が移動を消している)ので `std::make_unique<sim::ProbeWorld>(std::move(*probeSim))` で作る。
- 写しの早送り(world_copy)は別の ProbeSim を写す元として ProbeSim の `adoptFrom` を使う。R-2 では world_copy を触らず、本物の世界を渡す所で `world->Probe()` を渡す(R-8b で口へ)。
- `WorldFrameInput::afterExtract` は RecordFrame の中で同期に呼ばれる(ProbeSim::RecordFrame の 834 行あたり)。包みは仮の世界のフック → 口のフックの順に呼ぶ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
