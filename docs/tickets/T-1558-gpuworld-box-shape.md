# T-1558 GpuWorld の根が立方体に並ばない箱

- Status: Todo
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(R-12 の続き。R-13a で LabSession を消す前に要る)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589 / 前: T-1533・T-1542

## 目的(1〜2 行)
新しい世界の実験室で、仮の世界の実験室と同じく根を x・y・z で違う数だけ並べた箱(例 4×1×2)を使えるようにする。

## 完了条件(チェックできる形で)
- [ ] GpuWorld::Create の形の制限を外す(rootsX = rootsY = rootsZ)・BoxCellsPerSide / ViewCellsPerSide の立方体の前提を x・y・z 別に
- [ ] 見る体積が箱と同じ時の大きさ(今は N³)と段の定数(1 辺 8 bit)・WorldViewVolume の口(cellsPerSide が 1 つ)をどうするか決める
      (箱を囲む立方体にする案なら口は変えずに済む。作り手から見た違い = 見る体積の外の所が空で描かれる)
- [ ] LabWorldSession::SupportsShape・パネルの箱の形の選び・gpu_lab_world に 4×1×2 の箱(CPU と許容の内・再生)
- [ ] release 警告 0・dxil_alloca_check・float_check 系・gpu_world 系・gpu_lab_world・window_lab_newworld*・window_newworld_*・archmap --check

## メモ・参考

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
