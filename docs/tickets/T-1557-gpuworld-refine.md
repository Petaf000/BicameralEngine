# T-1557 GpuWorld で細かくする(実験室の LAB_COMMAND_TYPE_REFINE)

- Status: Done(2026-12-04 wt2。ADR-0614 Proposed)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1〜2 回分
- マイルストーン: R(R-12 の続き。R-13a で LabSession を消す前に要る)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589・ADR-0603 / 前: T-1533・T-1542

## 目的(1〜2 行)
新しい世界の実験室(LabWorldSession)で、仮の世界の実験室と同じく箱の一部を細かくできるようにする(GpuWorld が細かくする枠を持つ箱と印を受ける)。

## 完了条件(チェックできる形で)
- [x] GpuWorld::Create が細かくする枠を持つ箱(LabBoxShape::refineBlocks)を受け、刻みの段は LabStepOptions(陰解法)で進める
- [x] 当てる段が細かくする印を木の要求の組にする(今は GpuLabBox::RecordTickFromBuffer が CPU の写しのコマンドから作る。GpuWorld は
      リングのコマンドを CPU に持たない → 印だけ CPU に控えるか、GPU で要求に積むかを決める。ADR-0603 の次の番号で)
- [x] 見る体積の段(gpu_world.hlsl の ExtractWorldView・固い物の印)が細かいブロックを読む(親の値か平均か。見る体積の段に触る = T-1441 と同じ所)
- [x] LabWorldSession::SupportsShape・パネルの箱の形の選び・CPU の参照(StepLabBox は既に細かくする)と許容の内の試験(gpu_lab_world に足す)
- [x] release 警告 0・dxil_alloca_check・float_check 系・gpu_world 系・gpu_lab_world・window_lab_newworld*・archmap --check

## メモ・参考
- T-1542 で残った確かめ(どちらかのチケットで): 眠ったブロックが表の差し替え・付け替えで起きないことがあるか / 相が変わる表の試験 /
  見る物質を名前で追う試験 / R-13a での BLAB 版 6 までの記録の扱い(ADR-0595 の未決)。

## 判断(仮で進めたもの・ADR-0614。【エンジン】作り手から見た違い)
- 細かくする印は CPU に控える(代案: GPU のリングから当てる段が要求に積む。組を GPU で作る段と間接起動が要る)。世界の細かくする向きは
  輪と状態の種(D-706・D-721)の別の道なので、実験室の印は「研究の道具」(design-rehome §2.3)として CPU に控える形で足りる。
- 見る体積は葉の体積の平均(温度も体積の平均。熱容量の重みは付けない = 見るだけ)。固い物の印は体積の半分以上。

## 残り・司令塔へ
- **要約の energy・liquidAmount が細かくした箱では細かい所を 8^レベル 倍に数える**(T-1435 の要約の段は本物のブロックのセルの数を
  そのまま足す。CPU の SummarizeGpuWorldNest も同じ)。直すなら要約の段(帳簿の共通部分)で、ブロックのレベルで割って足す。ADR-0614 の未決。
- T-1558(根が立方体に並ばない箱)とは rebase で合わせた(細かくする枠を持つ箱も LabShapeValid の形なら受ける。見る体積の段は
  軸ごとの箱の大きさ = GwBoxCells)。立方体でない箱を細かくする試験はまだ(gpu_lab_box の 2×1×1 の細かくできる箱は仮の世界の側だけ)。
  T-1558 の残り(世界の長さのコマンドの CPU の参照 ApplyBoxCellCommand の立方体でない形の試験)もまだ。
- 細かくなるのは八分の一(箱のセル 4³)ごと(仮の世界の実験室と同じ LabRefineRounds)。箱のセルの範囲が八分の一の境をまたぐと、
  根 1 の箱ではほぼ全部が細かくなる(隅のセルも覆われる。--auto-lab の隅の窒素は隅を含む葉で見るようにした)。
- T-1542 から持ち越しの確かめ(眠ったブロックが表の差し替えで起きないか・相が変わる表・見る物質を名前で追う試験・BLAB 版 6 の扱い)はまだ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2(t-1557-lab-refine。t-1543-lab-panels の先頭から): ADR-0614(仮)。細かくする印は GpuWorld が CPU に控え、当てる単位の頭
  (表の差し替えの後・コマンドの前)で LabRefineRounds の組にして要求の段へ。写しの元は枠ごと(GpuMultires::RecordRequestsFrom)。
  見る体積・固い物の印は覆われたセルを葉の体積の平均で(GwLoadViewValues)。LabWorldSession::Refine・CPU との比べに細かいブロック・
  パネルに細かくできる箱 2 つと「n 段細かく」。release 警告 0。RTX 3070 Ti で gpu_world(細かくする場面: 穴なし・窒素が同じ・固い物の印・
  2 回同じ)・gpu_lab_world(細かくしたブロック 16 個・CPU との差 0・再生が同じ)ほか(下の判断の後ろ)が通った。
- 同日 続き: パネルで細かいセルを選んで置く・細かい断面の z(仮の世界の実験室と同じ選び方)・選んだセルは葉を見せる。
  --auto-lab --new-world に「4 m 角・細かくできる」(火を付けたティックに木の周りを 2 段細かく → CPU と許容の内・記録から同じ)。
  gpu_world の細かくする場面は八分の一 1 つ(細かくした空気と細かくしない角の窒素が同じ)。通った試験: dxil_alloca_check・
  float_check 系 5 本・world_port・lab_box・gpu_lab_box・gpu_world・gpu_world_reference・gpu_lab_world・gpu_world_copy・gpu_play_metric・
  window_lab* 6 本・window_newworld_* 9 本・archmap --check。
- 同日 rebase(main = t-1543・t-1558 を入れた後): 衝突は箱の形の約束(Create・SupportsShape = LabShapeValid だけ)・見る体積の段
  (GwBoxCells と葉の平均)・パネルの箱の一覧(8 つ。--auto-lab の細かくできる箱は添字 6)・試験(T-1558 の RunLongBox と並べた)。
  rebase の後に release 警告 0・dxil_alloca_check・float_check 系 5 本・world_port・lab_box・gpu_lab_box・gpu_world・gpu_world_reference・
  gpu_lab_world・gpu_world_copy・gpu_play_metric・window_lab* 6 本・window_newworld_* 9 本・archmap --check が通った。
