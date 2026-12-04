# T-1538 新しい世界の遊びの指標の CPU の参照(許容誤差つき)

- Status: Done(wt6 2026-12-04。ブランチ t-1538-metrics-cpu-ref)
- 種類: 工学(許容の値は一旦の決定 = ADR-0599 Proposed)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-9 の残り / 前: T-1537
- 設計: docs/design/25-reset/design-rehome.md §3.1 の 3・4・§4・§5 / 決定: D-709・ADR-0599

## 目的(1〜2 行)
新しい世界(GpuWorld)で測った遊びの指標を、CPU の参照と許容誤差で比べる(D-709。ビット一致は求めない)。
GpuWorld の世界の長さのコマンド(つつく・置く → 箱のセル)を CPU の箱の刻みへ当てる道を作る。

## 完了条件(チェックできる形で)
- [x] 世界の長さ → 箱のセルの直し方を GpuWorld から出す(`ToGpuWorldBoxCommand(command, options)`。GpuWorld も同じ関数を通す)
- [x] CPU の 1 刻み `StepGpuWorldReference`(当てる段 = gpu_world.hlsl の GwApplyBoxCellCommand と同じ式・同じ順 → 根をつつく → StepNest)
- [x] 問い合わせの答え `AnswerGpuWorldQueries`(GpuWorld::AnswerQueries と同じ関数)
- [x] `MeasurePlayMetricNewWorldReference`・許容の検査 `CheckPlayMetricTolerance`(PlayMetricTolerance。ADR-0599)
- [x] play_metric: 許容の検査の内・外の例(量・止めた刻み・着いた・読み戻しの刻み・最高温度)
- [x] gpu_play_metric: 新しい世界の fire_prefix・fire_peak が CPU の参照と許容の内・わざとずらした値は外・状態のハッシュの合った数をログに
- [x] release 警告 0・play_metric・gpu_play_metric・gpu_world・gpu_world_reference・gpu_world_copy・world_port・window_metrics_*・window_newworld_*・dxil_alloca_check・float_check_*・archmap

## メモ・参考
- 仮の世界の指標(MeasurePlayMetricReference)は今まで通り CPU とビット一致(R-13a で仮の世界ごと消える)。
- sealed_fire_out は新しい世界では 36000 ティックの上限まで走るので CPU では追わない(fire_prefix・fire_peak の 60 ティックだけ)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt6): GpuWorld::ToBoxCommand を options だけで決まる ToGpuWorldBoxCommand に出し、AnswerQueries の中身を AnswerGpuWorldQueries に分けた
  (GpuWorld はこの 2 つを呼ぶだけ = 動作は同じ)。CPU の 1 刻み StepGpuWorldReference(engine/src/sim/gpu_world_reference.cpp)は
  gpu_world.hlsl の ApplyWorldCommands と同じ順(1 つずつ当てる → 当てた根の木をつつく → StepNest(LabStepOptions))。
- MeasurePlayMetricNewWorldReference・CheckPlayMetricTolerance(既定の許容: 量は max(1 K / セル 1 個 125,000,000 mm³ / 1 mmol, 1 %)・
  止めた刻みは読み戻し 1 回分)。ADR-0599(Proposed)。
- 試験(release・警告 0・rebase 後の main d2e6a14f の上): play_metric・world_port・float_check_*(5)・dxil_alloca_check・gpu_world・
  gpu_world_reference・gpu_world_copy・gpu_play_metric(53 秒)・window_metrics_*(2)・window_newworld_*(9)合格。archmap OK。
- 結果: 新しい世界の fire_prefix(125,000,000 mm³)・fire_peak(4,969,365 mK)は CPU の参照と**ビット一致**・状態のハッシュも 60/60 ティックで同じ
  (今の段は CPU と GPU が同じ関数)。CPU の参照は release で 1 指標 約 2 秒(32³ セル × 60 ティック)。

## 分けたもの・気付いたこと
- **T-1547(工学・測り)**: T-1546 で分けた「2 ティックを 1 回にまとめた時の固定費の減り」。番号とチケットのファイルだけ作った(着手していない)。
- 凸の作りの GPU 版の測り・本番の整数の当たりの測り(T-1546 で分けた残り 2 つ)は番号を付けていない(司令塔へ)。
- 許容の値(ADR-0599)は今は使われていない(ビット一致)。新しいセルの法則(C の列)が入って差が出始めた時に、1 % が広すぎないか見直す。
