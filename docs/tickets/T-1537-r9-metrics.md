# T-1537 R-9 遊びの指標を新しい世界で(場面を世界の mm で・窓と同じ作りの世界で測る)

- Status: Done(wt6 2026-12-04。ブランチ t-1537-r9-metrics)。CPU の参照(許容誤差)は T-1538
- 種類: 工学(場面の書き方は【エンジン】の判断 = 下の表。仮で進めた)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-9 / 前: T-1529(問い合わせの口)/ 次: T-1538(新しい世界の指標の CPU の参照)
- 設計: docs/design/25-reset/design-rehome.md §2.2(場面は世界の長さで)・§3 の R-9

## 目的(1〜2 行)
遊びの指標の場面(つつきの場所・量を測る範囲)を世界の mm で書く形にし、指標を窓と同じ作りの世界(--new-world なら GpuWorld)で測る。
window_metrics_* を新しい世界で戻す(DISABLED を外す)。

## 完了条件(チェックできる形で)
- [x] パッケージ play_metrics: つつき at_mm・範囲 min_mm / size_mm・量 volume_at_or_above(mm³)。サンプルと grass_fire_river を書き直す
- [x] PlayMetricMeasurer: 元の世界・写しを口の世界で(仮の世界 = Create・新しい世界 = CreateNewWorld)。つつきは世界の長さのコマンド
- [x] frame_loop: UpdatePlayMetrics の「仮の世界だけ」を外し、新しい世界は同じ形の GpuWorld で測る
- [x] gpu_play_metric: 仮の世界は今まで通り CPU とビット一致・新しい世界でも測れ 2 回で同じ値
- [x] window_metrics_record / play を新しい世界で(DISABLED を外す)
- [x] release 警告 0・play_metric・gpu_play_metric・gpu_world_copy・window_metrics_*・window_copy_*・window_newworld_*・dxil_alloca_check・archmap

## 【エンジン】場面の書き方(仮で進めた。ユーザー未確認)
作り手(play_metrics のパッケージを書く人)から見た違い:
| 問い | 案 | 作り手から見て | おすすめ |
|---|---|---|---|
| つつき・範囲の場所 | A 世界の mm の整数(at_mm・min_mm・size_mm。world_cells の物の position_mm と同じ書き方)/ B m の小数の文字列 / C 今のセルの番号 | A・B は世界の作り・セルの大きさ・輪が変わっても書き直さない。A は今の型(size_mm・height_mm)と揃う。C は新しい世界(箱 32³ の原点がずれる)で書き直しが要る | **A(仮)** |
| 「しきい値以上」の量 | A 体積 mm³(volume_at_or_above)/ B セルの数(cells_at_or_above) | A はセルの大きさによらず同じ意味(0.5 m のセル 1 個 = 125,000,000 mm³)。at_most = 0 のような書き方はどちらでも同じ | **A(仮)**。T-1529 の問い合わせの口と同じ |
| 前の書き方(min_cell・size_cells・cell・cells_at_or_above) | 読まない(誤り)/ しばらく両方読む | 読まない方が「どちらの単位か」で迷わない。パッケージは 2 つだけなので書き直した | 読まない(仮) |
- 世界の外の点・範囲はベイクで落とさない(世界ごとに大きさが違う)。外のつつきは当たらず、外の範囲は 0 を測る。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt6): play_metric.h の PlayMetricPoke = {tick, at(mm)}・PlayMetricRegion = WorldQueryBox・量 VolumeAtOrAbove。読む所(play_metrics_package)は
  at_mm・min_mm・size_mm(±2^40 mm)・volume_at_or_above。ベイクは格子の確かめをやめ、空の範囲だけ落とす。d.luau・2 つのパッケージを書き直した。
- PlayMetricMeasurer::Make(元の世界・写しの World)を芯に、Create(仮の世界)・CreateNewWorld(GpuWorld・Layout)。つつきは MakeWorldPokeCommand、
  量は MakePlayMetricWorldQuery の問い合わせ。CPU の参照(仮の世界)はつつきを ToProbeCommand で直し、量は AnswerProbeQueries(ProbeWorld と同じ足し方)。
  仮の世界のセルの小さな道具(ProbeSpeciesAmount など)は使い手が無くなったので消した。frame_loop は新しい世界なら CreateNewWorld(NewWorldOptions)。
- 試験(release・警告 0): play_metric・world_port・replay_file・dxil_alloca_check・gpu_world・gpu_world_copy・gpu_play_metric・window_copy_*・window_metrics_*(13 秒・13 秒)・
  window_newworld_*(9)合格。gpu_play_metric の仮の世界は CPU とビット一致のまま(fire_prefix 125,000,000 mm³ = 前の 1 セル・fire_peak 3,909,930 mK)。
  新しい世界: fire_peak 4,969,365 mK・fire_prefix 125,000,000 mm³・sealed_fire_out は 36000 ティックの上限まで 1000 K 以上が残る(仮の世界は 5160 で消える)。
- gpu_play_metric の 1 回目は 548 秒(新しい世界の GpuWorld のワークグラフの作成 290 秒 + 68 秒 = この exe でドライバのキャッシュに当たらない)。

## 分けたもの・気付いたこと
- **T-1538(工学)**: 新しい世界の指標の CPU の参照(許容誤差。D-709)。GpuWorld の世界の長さのコマンド(つつく・置く → 箱のセル。GpuWorld::ToBoxCommand は private)を
  CPU の箱の刻み(StepLabBox)へ当てる道が無い。ToBoxCommand を CPU から使える形に出し、MeasurePlayMetricReference の新しい世界版を作って gpu_play_metric で比べる。
- 【ゲームの中身へ】サンプルの密室の火(sealed_fire_out)は新しい世界では 600 秒で消えない(流れ・物が無く、法則が反応 + 熱の伝導だけ)。値の違いは世界の法則の違いで、
  指標の仕組みの誤りではない(仮の世界は 5160 ティック)。新しいセルの法則(C の列)が入ったら値を見直す。
- play_metric_cli(--measure-metrics)は仮の世界のまま(Create)。--new-world を受けるかは使う時に(今は試験が無い)。
