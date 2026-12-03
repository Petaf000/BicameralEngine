# T-1532 R-12 実験室を新しい世界(GpuWorld)の箱の形へ

- Status: Done(残りは T-1533)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(残りは T-1533)
- マイルストーン: R(付け替え。docs/design/25-reset/design-rehome.md §3 の R-12)
- 設計: design-rehome.md §2.3・§3 の R-12 の行(同期をやめる・CPU との並べ比べはボタンで許容誤差・window_lab* を新しい世界で)/ 決定: D-709 / ADR-0589

## 目的(1〜2 行)
新しい世界(`--new-world`)の実験室を、世界と同じ sim::GpuWorld の「箱の形・輪なし」で動かす。1 ティックずつ待たずに枠で投げ、
CPU とは毎ティックのビット一致ではなく、ボタン(と試験)で許容誤差つきで比べる(D-709)。

## 完了条件(チェックできる形で)
- [x] sim::LabWorldSession(GpuWorld を持つ・枠に数ティックずつ投げて待たない・Poll / Finish・CompareWithCpu・記録と再生のハッシュの列)
- [x] 実験室のパネル: `--new-world` なら新しい世界の側(置く・温度・進める・流し続ける・CPU と比べる・記録から別の箱で流し直す・セルの中身)
- [x] window_lab_newworld(sample・根 1 と 2×2×2 で火 → CPU と許容の内・隅の窒素そのまま・再生が同じ)・window_lab_newworld_blank(空の箱)
- [x] 仮の世界の window_lab・window_lab_blank・window_lab_compare は今まで通り(LabSession は R-13 まで残す)
- [x] release ビルド警告 0・dxil_alloca_check・float_check 系・gpu_world 系・archmap --check

## メモ・参考
- 一旦の決定(仮・ユーザー未確認。ADR-0589): LabSession(仮の世界の箱・毎ティック同期・ビット一致)を書き換えず、新しい世界の実験室を別の型
  LabWorldSession として足し、パネルは `--new-world` の時だけそちらを使う(design-rehome §3.1「R-7〜R-12 で新しい世界の版を足し、R-13a で仮の世界の版を消す」)。
  LabSession の残りの機能(表の差し替えと物質の付け替え・細かくする・根が立方体に並ばない箱・断面・計器と比べる画面・BLAB のファイル)は
  GpuWorld の側に無いか足りないので T-1533 に分けた。
- 触った GpuWorld の共通部分: なし(GpuWorld の公開の口だけを使う: RecordFrame / ReadFrame / ReadState / FreeCommandSlots)。frame_loop は
  CreateEditor の 1 行(`Lab().UseNewWorld(m_options.newWorld)`)。wt6(R-8b)・wt3(C-3)とは重ならない見込み。
- 許容の値は gpu_world_reference_test と同じ(エネルギー 1000 mJ・量 1000 µmol・値の 1/1000 の大きい方)= この段の一旦の決定。
- 箱を作るたびに gpu::Queue を作る。仮の世界の実験室は NVIDIA でキューを作り直すと E_OUTOFMEMORY になったので
  PooledImmediateQueue で使い回した(T-0351)。新しい世界の箱で同じことが起きるかは未確認(起きたら同じ使い回しにする)。

## 分けたもの
- T-1533 新しい世界の実験室の残り: 表の差し替え(GpuWorld の WorldTableSwap = 物質の一覧が同じ表)と物質の付け替え(GpuWorld が R-8 で持つまで)・
  細かくする(GpuWorld は LAB_COMMAND_TYPE_REFINE を当てない)・根が立方体に並ばない箱・断面の絵(読み戻しの頻度を決める)・計器(lab_gauge)と
  比べる画面(window_lab_compare の新しい世界版)・BLAB のファイル(版 6 = ハッシュの種類〔GpuWorld の要約〕と機械の指紋。R-10 と同じ扱い)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: LabWorldSession(GpuWorld を枠で進める・CompareWithCpu・記録と再生)と lab_world_panel(--new-world の実験室・--auto-lab)を足した。
  release 警告 0・RTX 3070 Ti で window_lab_newworld(3.0 s)・window_lab_newworld_blank・window_lab・window_lab_blank・window_lab_compare・gpu_world・
  gpu_world_reference・float_check_source_* が通った。dxil_alloca_check はこのブランチの元の main で落ちていた(T-1531 で直した。rebase の後に確かめる)。
