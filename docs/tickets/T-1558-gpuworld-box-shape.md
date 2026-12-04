# T-1558 GpuWorld の根が立方体に並ばない箱

- Status: Done
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(R-12 の続き。R-13a で LabSession を消す前に要る)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589 / 前: T-1533・T-1542

## 目的(1〜2 行)
新しい世界の実験室で、仮の世界の実験室と同じく根を x・y・z で違う数だけ並べた箱(例 4×1×2)を使えるようにする。

## 完了条件(チェックできる形で)
- [x] GpuWorld::Create の形の制限を外す(根は軸ごとに 1〜4・細かくする枠はまだ)。BoxCellsPerSide を外して GpuWorldBoxCells(軸ごと)。
      gpu_world.hlsl の見る体積の段・つつく・置く・出来事、CPU の参照(gpu_world_reference)・世界の長さのコマンドの変換・問い合わせも軸ごと
- [x] 見る体積を決めない時は箱を囲む立方体(1 辺 = 箱の一番長い辺。段の定数・WorldViewVolume の口は変えない。箱の外は活性の印 0・空のセル)
- [x] LabWorldSession::SupportsShape・パネルの箱の形(2×1×1・4×1×2・4×4×1 を足した)・置く範囲と断面を軸ごと・
      gpu_lab_world に 4×1×2 の箱(根の境をまたいで燃やし CPU と許容の内・遠い角の窒素・再生が同じ)・
      gpu_world の世界の長さのコマンドの場面を 2×1×2 の箱に(箱の上の外のセルと活性の印が 0)
- [x] release 警告 0・マージの試験(作業ログ)・archmap --check

## 判断(仮で進めたもの。【エンジン】作り手から見た違い)
- 見る体積を決めない(viewCellsPerSide = 0)立方体でない箱の世界では、見る体積は箱を囲む立方体(例 4×1×2 なら 32³ で、y の 8 より上は空)。
  口(WorldViewVolume.cellsPerSide が 1 つ)を変えないので描画・筆はそのまま。代案: 口を x・y・z 別にする(描画・筆・抽出の段・
  セーブの見る体積に触る。メモリは箱の大きさだけ)。おすすめ: 今は囲む立方体(新しい世界の本体の箱は立方体 = frame_loop の
  NEW_WORLD_ROOTS_PER_AXIS。立方体でない箱を使うのは実験室だけで、実験室は見る体積を使わない)。

## メモ・参考
- 新しい世界の本体(frame_loop)の箱は立方体のまま。実験室の箱を描く時が来たら見る体積の口を見直す。
- gpu_world_reference_test の箱は 2×2×2 のまま(世界の長さのコマンドの CPU の参照〔ApplyBoxCellCommand〕の立方体でない形は試験していない。
  実験室の箱の CPU の参照は gpu_lab_world の CPU との比べ、GPU の段は gpu_world で見ている)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: GpuWorld の箱を軸ごとに(Create・GpuWorldBoxCells・gpu_world.hlsl の見る体積の段・つつく・置く・出来事・CPU の参照・問い合わせ)。
  見る体積を決めない時は箱を囲む立方体。実験室の箱の形に 2×1×1・4×1×2・4×4×1。release 警告 0(rebase の後も)。RTX 3070 Ti でマージの試験:
  dxil_alloca_check・float_check 系 5 本・world_port・lab_box・gpu_lab_box・gpu_world(2×1×2 の場面)・gpu_world_reference・gpu_lab_world(4×1×2)・
  gpu_world_copy・gpu_play_metric・window_lab* 5 本・window_newworld_* 9 本・archmap --check が通った
  (1 回目の GPU の組は他の作業ツリーのビルドと重なり gpu_world 202 s・gpu_play_metric 118 s。重ならない回は 4.8 s・56 s)。
