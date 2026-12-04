# T-1543 実験室のパネルの側(計器と比べる画面の新しい世界版)

- Status: Done
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(R-12 の続き。docs/design/25-reset/design-rehome.md §3。R-13a で LabSession を消す前に要る)
- 設計: design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589・ADR-0595・ADR-0608(このチケット。Proposed)/ 前: T-1533・T-1542

## 目的(1〜2 行)
T-1533 の「分けたもの」のパネルの側: 計器(sim/lab_gauge)と比べる画面(window_lab_compare)を新しい世界の実験室(LabWorldSession)でも使えるようにする。

## 完了条件(チェックできる形で)
- [x] LabWorldSession の計器: 読み戻した状態のたびに値を取る(SetGaugeCell・Gauge。表の物質の一覧が変われば捨てる)。
      既定は読めたティックだけ・SetGaugeEveryTick で 1 ティックの枠ごとに読み戻し(置き場は 1 つ)
- [x] 比べる: RunLabComparison(LabWorldSession&)(ティックごとに読んで A → B。保存点までのハッシュは GpuWorld の要約)
- [x] GaugePanel が新しい世界の箱を見る(横軸は刻み・速さは間の刻みの数で割る)。B に足す条件は新しい世界の範囲のコマンド
      (LabPanel::ComposedCommand が新しい世界では m_session を見ない = 前は --new-world で比べるを押すと落ちた)
- [x] CPU とは許容誤差つき(sim::FirstGaugeOutside。D-709)
- [x] window_lab_compare_newworld(新): 仮の世界と同じ実験で、グラフが CPU と許容の内・A は元の実験と同じ・B は刻み 20 から違う
      (RTX 3070 Ti で A のグラフと CPU はビットも同じ。セルロース・最高温度の値は仮の世界の window_lab_compare と同じ)
- [x] lab_box に間の空いた計器の速さ・許容の比べ。release 警告 0・マージの試験(作業ログ)

## 判断(仮で進めたもの・ADR-0608。【エンジン】作り手から見た違い)
- 計器の既定は待たない(読めたティックだけ。流し続けると数ティックおきの値)。ティックごとに要る時はパネルのチェック(遅い = 仮の世界と同じ)。
  代案: GPU に計器の段を足して要約に積む(GpuWorld の共通部分に触るので司令塔へ)/ 既定をティックごとに。
- CPU との許容: 量は LabWorldTolerance と同じ値・温度は 1 K(一旦の決定)。

## 分けたもの・残り
- 細かくする(T-1557)・立方体でない箱(T-1558)の箱では、計器の見るセルの細かさ・形の選びがそのまま効く(BuildCellControls は形から決める)。
- 比べる画面で、印で物質の一覧が変わる記録は計器の値を途中で捨てるので「計器の値が N 個」で失敗する(仮の世界は CPU が流さない = 同じく使えない)。

## メモ
- 触った所: sim/lab_world_session(計器)・sim/lab_comparison(新しい世界の RunLabComparison)・sim/lab_gauge(FirstGaugeOutside・LabGaugeRate の間)・
  editor/gauge_panel(両方の実験室・横軸は刻み)・editor/lab_panel・lab_world_panel(WorldSession・ComposedWorldCommand)・tests。
  GpuWorld には触っていない(読み戻しの口 readBodies・ReadState を使うだけ)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: LabWorldSession の計器(読み戻しのたび・既定は待たない・ティックごとに読む選択)・新しい世界の RunLabComparison・
  GaugePanel の両方の実験室・FirstGaugeOutside。--new-world で比べるを押すと m_session を読んで落ちた所(ComposedCommand)も直した。
  release 警告 0(rebase の後も)。RTX 3070 Ti でマージの試験: lab_box・world_port・float_check 系 5 本・dxil_alloca_check・gpu_lab_box・
  gpu_world・gpu_world_reference・gpu_lab_world・gpu_world_copy・window_lab*(6 本。window_lab_compare_newworld 2.5 s・A のグラフと CPU はビットも同じ)・
  window_newworld_* 9 本・archmap --check が通った。
