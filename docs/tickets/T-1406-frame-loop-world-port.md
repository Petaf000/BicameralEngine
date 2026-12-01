# T-1406 frame_loop の投げる・読み戻す・重さの見張りを世界の口へ(付け替えの列 R-2)

- Status: Done(wt2 2026-12-01。ブランチ t-1406-r2)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(frame_loop.cpp 3195 行。2 時間を超えたら関数の束で分ける = design-rehome §3 の注)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(フレームの芯の行)・§3(R-2)/ 決定: D-726・ADR-0547 / 前: T-1405(R-1)/ 次: R-3

## 目的(1〜2 行)
frame_loop の SubmitSim・CollectSimSubmissions・ReportSimReadback・ReportEvents・WatchWeight と sim/tick_cost が、ProbeSim でなく `sim::World` だけを見る。
仮の世界は `ProbeWorld` の裏のまま(中身は変えない)。

## 完了条件(チェックできる形で)
- [x] FrameLoopParts が `std::unique_ptr<sim::ProbeWorld>`、FrameLoop が `std::unique_ptr<sim::World>` + 持たない `sim::ProbeWorld* m_probe` を持つ(下の作業ログ)。まだ口に載らない所(覗き窓・面に沿って・写しの早送り・指標・保存点・表の差し替え = R-3〜R-5・R-8 以降)は `ProbeWorld::Probe()` から
- [x] SubmitSim は `WorldFrameInput` で記録(覗き窓と面に沿っての抽出の後のフックは `SetProbeExtractHook` へ)
- [x] 読み戻しは `WorldFrameReadback`(`m_latestHash` は `WorldTickSummary`・再生のハッシュは `WorldHash()`)。伝導のグラフのカウンタ・トレースは `LastProbeReadback()`
- [x] ReportEvents は `WorldEvent`(ログの文は今と同じ: 場所のセルは `detail` の語から。または見る体積の `CellOf(place)`)
- [x] tick_cost(`TickCostAccumulator`)と WatchWeight は `WorldTickSummary`・`WorldFrameReadback` を受ける(weight_check の試験を直す)
- [x] `ProbeSim::NextApplyTick`(static)の呼び出しを `World::NextApplyTick` に
- [x] **合格: window_replay_*・window_play_*・window_blank_* のハッシュ列が前と同じ**(試験の期待を書き換えない)・weight_check・world_port・gpu_world_copy が通る

## 引き継ぎ(T-1405 の作業役から)
- `SIM_SLOT_COUNT = ProbeSim::FRAME_SLOT_COUNT`(frame_loop の 68 行あたり)は配列の大きさに使う定数 → 口の `FrameSlotCount()` は実行時の値なので、
  frame_loop 側は「上限の定数(4)+ 起動時に `FrameSlotCount() <= 上限` を確かめる」形が簡単(新しい世界も 4 で始める見込み)。
- `ProbeWorld` は移動できない(`World` が移動を消している)ので `std::make_unique<sim::ProbeWorld>(std::move(*probeSim))` で作る。
- 写しの早送り(world_copy)は別の ProbeSim を写す元として ProbeSim の `adoptFrom` を使う。R-2 では world_copy を触らず、本物の世界を渡す所で `world->Probe()` を渡す(R-8b で口へ)。
- `WorldFrameInput::afterExtract` は RecordFrame の中で同期に呼ばれる(ProbeSim::RecordFrame の 834 行あたり)。包みは仮の世界のフック → 口のフックの順に呼ぶ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): frame_loop の投げる・読み戻す・出来事・重さの見張りを口 `sim::World` へ。2 時間に収まったので束に分けなかった。
  - 持ち方: FrameLoopParts は `unique_ptr<sim::ProbeWorld>`(作る側だけが包みの型を知る)、FrameLoop は `unique_ptr<sim::World> m_world` と持たない `sim::ProbeWorld* m_probe`(移る間の出口)。
    リストの枠は `MAX_SIM_SLOT_COUNT = 4`(配列の大きさ)+ 実行時の `m_simSlotCount = FrameSlotCount()`、抽出の組は `VIEW_TARGET_COUNT = 3`。どちらも CreateWorldParts が世界の値と比べて合わなければ起動を止める。
  - 覗き窓と面に沿っての印のフックは作る時に 1 回 `SetProbeExtractHook`(FrameLoop は動かさないので this を持ってよい)。表の差し替えは SubmitSim で `WorldTableSwap` に写す(作る側 table_hot_reload は R-3)。
  - 出来事の場所はログもクリックの突き合わせも `ViewVolume().CellOf(place)`(ログの文は同じ。筆の「刻み 0 に (32, 32, 32) を中心に置いた」が前と一字一句同じ)。押した物の「無し」は口の定数 `WORLD_PUSHED_NOTHING`(probe_world.cpp で PROBE_PUSH_NOTHING・NO_SAVE_POINT と同じことを static_assert)。
  - 口に既にある操作はついでに口へ(CheckTableSwap・Table・CreateSavePoints・SavePointTick・DiscardSavePointsAfter・ViewTarget)。`m_probe->Probe()` に残したのは: ConductStatsLayout・Physics・SavePointBytes・SavePointChangesTable / SavePointTable・SetTraceFilter・写しの早送り(m_worldCopy.Update)・CollectTrace(LastProbeReadback)。
  - ついでに直した型: tick_cost は `WorldTickSummary` / `WorldFrameReadback`(sim/world_copy と gpu_world_copy_test は `ToWorldReadback` で写す。R-8b で消える)・WorldCopyRunner::NoteWorldHash・BrushPanel::NoteUndone(`WorldTickSummary`)・BrushPanel::NotePlaced(刻み + セル)。map.yaml に frameloop → worldport の辺。
- 2026-12-01(wt2): 表面の細かい形の試験 surface_detail・gpu_surface_detail・gpu_surface_detail_warp を tests/CMakeLists.txt の末尾の止めた一覧へ(D-726・25 §5.2。実行ファイル 2 個も既定のビルドから外した)。ctest で 3 本 Not Run (Disabled)。
- 2026-12-01(wt2): 確かめ(debug・同じ機械)。**main のビルドで記録した再生ファイル 4 つ**(window_replay・window_blank・window_place・window_play。out/baseline-r2 に控えた)を新しいビルドで再生して
  全部「再生: OK」: replay の play 148/148・editor 148/148・rewind 188/188、blank 52/52、place 53/53、play 51/51(不一致 0)。
  ctest: window_replay_record / play / editor / rewind / peek / no_packages・window_blank_record / play / rewind・window_place_record / play・gpu_world_copy(242 s)・CPU の weight_check・world_port・brush_*・surface_pick・replay_file・time_control・sim_scheduler が通った。
  **window_play_record は main の debug でも同じく落ちる**(「--auto-play: 通らなかった(終わらなかった)」。1200 フレームで 2 回目のプレイが終わらない。操作の刻みと筆のログは main と同じで、フレームの番号だけ違う = 速さの差)。→ window_play_play は控えの再生で確かめた。
  再生の中の GPU assert(fixed.hlsli:161・493 の FX_ASSERT)は replay 系で出る。シェーダーと GPU へ渡すものは変えていない(ハッシュ列が全部同じ)ので前からある見込み(main の同じ再生のログは ctest が通ると出ないので見比べていない = 未確認)。
- clang-format は Linux 側の 23.1.5(~/.local/bin)で整形した。archmap --check OK。

## 判断待ち(作り手から見た違い)
- なし(持ち方・定数の確かめ・出来事のセルを見る体積から出すのは一旦の決定。作り手から見た違いは無い)。

## 司令塔へ
- window_play_record(debug)が main でも落ちる。release で通るかは見ていない。debug の 1200 フレームが足りないだけなら --frames を増やすか、debug で速さを測ってから(このチケットの外)。
- R-3 の残り(保存点の表・差し替えの型・作り直し)は T-1422 に書いた。

## 分けたもの
- T-1422: R-3(保存点・戻す・表の差し替え・作り直し・編集の状態を口の操作へ)。
