# T-1537 R-9 遊びの指標を新しい世界で(場面を世界の mm で・窓と同じ作りの世界で測る)

- Status: Doing(wt6 2026-12-04。ブランチ t-1537-r9-metrics)
- 種類: 工学(場面の書き方は【エンジン】の判断 = 下の表。仮で進めた)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-9 / 前: T-1529(問い合わせの口)/ 次: T-1538(新しい世界の指標の CPU の参照)
- 設計: docs/design/25-reset/design-rehome.md §2.2(場面は世界の長さで)・§3 の R-9

## 目的(1〜2 行)
遊びの指標の場面(つつきの場所・量を測る範囲)を世界の mm で書く形にし、指標を窓と同じ作りの世界(--new-world なら GpuWorld)で測る。
window_metrics_* を新しい世界で戻す(DISABLED を外す)。

## 完了条件(チェックできる形で)
- [ ] パッケージ play_metrics: つつき at_mm・範囲 min_mm / size_mm・量 volume_at_or_above(mm³)。サンプルと grass_fire_river を書き直す
- [ ] PlayMetricMeasurer: 元の世界・写しを口の世界で(仮の世界 = Create・新しい世界 = CreateNewWorld)。つつきは世界の長さのコマンド
- [ ] frame_loop: UpdatePlayMetrics の「仮の世界だけ」を外し、新しい世界は同じ形の GpuWorld で測る
- [ ] gpu_play_metric: 仮の世界は今まで通り CPU とビット一致・新しい世界でも測れ 2 回で同じ値
- [ ] window_metrics_record / play を新しい世界で(DISABLED を外す)
- [ ] release 警告 0・play_metric・gpu_play_metric・gpu_world_copy・window_metrics_*・window_copy_*・window_newworld_*・dxil_alloca_check・archmap

## 【エンジン】場面の書き方(仮で進めた。ユーザー未確認)
作り手(play_metrics のパッケージを書く人)から見た違い:
| 問い | 案 | 作り手から見て | おすすめ |
|---|---|---|---|
| つつき・範囲の場所 | A 世界の mm の整数(at_mm・min_mm・size_mm。world_cells の物の position_mm と同じ書き方)/ B m の小数の文字列 / C 今のセルの番号 | A・B は世界の作り・セルの大きさ・輪が変わっても書き直さない。A は今の型(size_mm・height_mm)と揃う。C は新しい世界(箱 32³ の原点がずれる)で書き直しが要る | **A(仮)** |
| 「しきい値以上」の量 | A 体積 mm³(volume_at_or_above)/ B セルの数(cells_at_or_above) | A はセルの大きさによらず同じ意味(0.5 m のセル 1 個 = 125,000,000 mm³)。at_most = 0 のような書き方はどちらでも同じ | **A(仮)**。T-1529 の問い合わせの口と同じ |
| 前の書き方(min_cell・size_cells・cell・cells_at_or_above) | 読まない(誤り)/ しばらく両方読む | 読まない方が「どちらの単位か」で迷わない。パッケージは 2 つだけなので書き直した | 読まない(仮) |
- 世界の外の点・範囲はベイクで落とさない(世界ごとに大きさが違う)。外のつつきは当たらず、外の範囲は 0 を測る。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)

## 分けたもの・気付いたこと
