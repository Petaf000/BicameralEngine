# T-1557 GpuWorld で細かくする(実験室の LAB_COMMAND_TYPE_REFINE)

- Status: Todo
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1〜2 回分
- マイルストーン: R(R-12 の続き。R-13a で LabSession を消す前に要る)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589・ADR-0603 / 前: T-1533・T-1542

## 目的(1〜2 行)
新しい世界の実験室(LabWorldSession)で、仮の世界の実験室と同じく箱の一部を細かくできるようにする(GpuWorld が細かくする枠を持つ箱と印を受ける)。

## 完了条件(チェックできる形で)
- [ ] GpuWorld::Create が細かくする枠を持つ箱(LabBoxShape::refineBlocks)を受け、刻みの段は LabStepOptions(陰解法)で進める
- [ ] 当てる段が細かくする印を木の要求の組にする(今は GpuLabBox::RecordTickFromBuffer が CPU の写しのコマンドから作る。GpuWorld は
      リングのコマンドを CPU に持たない → 印だけ CPU に控えるか、GPU で要求に積むかを決める。ADR-0603 の次の番号で)
- [ ] 見る体積の段(gpu_world.hlsl の ExtractWorldView・固い物の印)が細かいブロックを読む(親の値か平均か。見る体積の段に触る = T-1441 と同じ所)
- [ ] LabWorldSession::SupportsShape・パネルの箱の形の選び・CPU の参照(StepLabBox は既に細かくする)と許容の内の試験(gpu_lab_world に足す)
- [ ] release 警告 0・dxil_alloca_check・float_check 系・gpu_world 系・gpu_lab_world・window_lab_newworld*・archmap --check

## メモ・参考
- T-1542 で残った確かめ(どちらかのチケットで): 眠ったブロックが表の差し替え・付け替えで起きないことがあるか / 相が変わる表の試験 /
  見る物質を名前で追う試験 / R-13a での BLAB 版 6 までの記録の扱い(ADR-0595 の未決)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
