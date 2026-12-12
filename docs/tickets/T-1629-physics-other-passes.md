# T-1629 物の物理の解き以外のパス(1000 個で 1.55 ms)を縮める

- Status: Todo
- 種類: 工学
- PC: 必須
- マイルストーン: D-746(物の物理の 1 ティックの目安 4 ms)
- 前: T-1627

## 目的
丸めた凸 1000 個の山で、色ごとの解と広域の選別の外のパス 1.55 ms(UpdateDuals 0.34・ConvexNarrowphase 0.31・PeelRound 0.28〔17 パス〕・ConvexRecollide 0.13・BuildManifolds 0.12・ColorRound 0.10〔24 回〕・Recollide 0.08・PrepareManifolds 0.06・CollectHeat 0.06 ほか)を 1 ms 未満へ。

## 案(見積もり・未確認)
- 剥がし(PeelRound 17 パス)と彩色の回(ColorRound 24 回)を、残りが無くなったら間接の Dispatch で 0 グループにする(T-1627 の ComputeList と同じ形)。
- UpdateDuals・Recollide・凸の 2 パスを、点のある枠だけの一覧で起動する(今は全部の枠 = 物 × 16)。

## 完了条件
- [ ] 前後の測り(docs/perf.md)・結果のハッシュが同じ・gpu_physics_* が通る
