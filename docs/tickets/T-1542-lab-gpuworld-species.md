# T-1542 実験室の GpuWorld 側(1 本目: 物質の付け替え)

- Status: Done(1 本目の分。残りは T-1557・T-1558)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 3 回分(1 本目 = このチャット。残り 2 本)
- マイルストーン: R(R-12 の続き。docs/design/25-reset/design-rehome.md §3)
- 設計: design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589・ADR-0595・ADR-0603(このチケット。Proposed)

## 目的(1〜2 行)
T-1533 の「分けたもの」= GpuWorld の側が要るもののうち、物質の付け替え(物質の一覧が変わる表への差し替え)を GpuWorld に持たせ、
新しい世界の実験室(LabWorldSession)で物質を足す・消す表に替えられるようにする。細かくすると立方体でない箱は T-1557・T-1558 へ。

## 完了条件(チェックできる形で)
- [x] GpuWorld::CheckTableSwap が物質の一覧の変わる表を受ける(GpuWorld::CheckTableChange: 物質の数が液体の印・見る物質の欄に入り、
      BuildSpeciesRemap が通る)。差し替えのティックのコマンドの前に世界の全部のセルを名前で付け替える(GpuLabBox::RecordSpeciesRemap =
      CPU の RemapLabBox と同じ RxRemapCell)。続く差し替えは 1 つ前の表から確かめる(ValidateInput・Replay)
- [x] 表から決まるもの(GPU の表・要約の液体の印・見る物質)を 1 つの道 GpuWorld::RecordTableChange で替える(差し替え・セーブポイントへ戻す・
      早送りの 3 か所)。相が変わる表も受けるようになった(液体の印を写し直す)。見る物質は名前で追う(消えたら 0 = 無し。GpuWorld::ViewSpecies)
- [x] LabWorldSession: 印のティックに CPU の参照も RemapLabBox・まだ投げていない置く操作の材料を新しい ID に(RemapLabCommand)
- [x] gpu_lab_world(新しい試験): 燃えている箱を水素・オゾンを足してセルロースを消した表へ → CPU と許容の内・水素がある・表の外の ID なし →
      元の表へ戻して許容の内 → 記録を読み直して別の実験室で再生すると同じハッシュの列
- [x] release 警告 0・マージの試験(下の作業ログ)

## 判断(仮で進めたもの・ADR-0603。【エンジン】作り手から見た違い)
- 帳簿(保存量の ledger)の列の数は作った時の表のまま(1 + 作った時の物質の数)。付け替えは帳簿の物質の列を付け替えない
  (付け替えのティックから、列の意味は新しい表の ID。付け替えそのもの〔分けた・捨てた原子・足したエネルギー〕は帳簿に入らない = 仮の世界の実験室と同じ)。
  作った時より物質が増えた表では、新しい ID の物質を置いた改造の行が帳簿の外の数(MR_COUNTER_LEDGER_OUTSIDE)に入る(CPU も同じ)。
  作り手から見て: パッケージで物質を足して表を差し替えながら試すと、その物質の帳簿の行は世界を作り直すまで数えられない。
  代案: (b) 作る時に帳簿の列に余りを持つ(GpuWorldOptions に物質の数の上限)/ (c) 帳簿の列も名前で付け替え、付け替えを帳簿の理由
  (WL_REASON_* に 1 つ足す)として入れる。おすすめ: 今は (a)。D-709 の帳簿(液体・押す物質・体のエネルギー)が表の書き換えをまたいで
  合う必要が出たら (c)(帳簿の共通部分に触るので司令塔へ。CLAUDE.md §1-9)。
- 世界の口の約束を書いた(world.h の CheckTableSwap): 呼ぶ側は差し替えのティックからのコマンドを新しい表の ID で作る(GPU のリングの
  コマンドは付け替えない。仮の世界の ProbeSim と同じ)。

## 分けたもの(順に)
- **T-1557 GpuWorld で細かくする(LAB_COMMAND_TYPE_REFINE)**: 細かくする枠を持つ箱(LabBoxShape::refineBlocks)を GpuWorld::Create が受ける・
  当てる段(ApplyWorldCommands)が細かくする印を木の要求の組にする(今は GpuLabBox::RecordTickFromBuffer が CPU の写しから作る。GpuWorld は
  リングのコマンドを CPU に持たないので、印だけ CPU に控えるか GPU で要求に積む)・刻みの段の LabStepOptions(陰解法)・
  見る体積の段(extract)が細かいブロックを読む(今はレベル 0 のセルだけ。細かいブロックは親の値か平均か = 見る体積の段に触る)・
  CPU の参照(StepLabBox は既に細かくする)。見積もり チャット 1〜2 回分。見る体積の段は wt の固い物の印(T-1441)と同じ所。
- **T-1558 根が立方体に並ばない箱**: GpuWorld::Create の形の制限・BoxCellsPerSide(立方体の前提)・見る体積の大きさ(箱と同じ時の N³ を
  x・y・z 別に)・見る体積の段の定数・LabWorldSession::SupportsShape・パネルの箱の形の選び。見積もり チャット 1 回分。
- 残った確かめ(T-1557 か T-1558 の時に): 眠ったブロックが表の差し替え・付け替えで起きないことがあるか(実験室の箱は LAB_STEP_OPTIONS。
  T-1533 からの持ち越し)/ 相が変わる表(液体の印の写し直し)を試験で通す(試験の表に相の変わる組が無い。今は道だけ)/
  見る物質を名前で追うことの試験(LabWorldSession は見る体積を使わない。frame_loop の新しい世界で)/
  R-13a で仮の世界の実験室を消す時、版 6 までの BLAB の記録を「コマンドだけ流す」読み方にするか捨てるか(ADR-0595 の未決)。

## メモ
- 触った所: sim/gpu_world(CheckTableChange・RecordTableChange・ViewSpecies・ValidateInput の差し替えの続き)・gpu_world_save_point(戻す表)・
  gpu_world_adopt(写す元の表)・gpu_lab_box(RemapBuffers = 付け替えの写しを枠が終わるまで持つ)・world.h(口の約束のコメント)・
  sim/lab_world_session(ChangeTable・CompareWithCpu・Replay)・editor/lab_panel(コメント)・tests/gpu_lab_world_test(新)。
- GpuWorld の共通部分(枠・見る体積の段・コマンドの当て方)には触っていない。触ったのは表の差し替えの道だけ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: GpuWorld の物質の付け替え(CheckTableChange・RecordTableChange = 表・セルの付け替え・液体の印・見る物質を 1 つの道で)と
  LabWorldSession(CPU の参照の RemapLabBox・置く操作の RemapLabCommand・続く印の確かめ)。release 警告 0(rebase の後も)。
  RTX 3070 Ti で gpu_lab_world(新。替えたティック・替えた表で 40 ティック・元へ戻して 20 ティックで CPU との差 0・再生が同じ。単体 1.2 s)・
  gpu_world・gpu_world_reference・gpu_lab_box・gpu_world_copy・window_lab_newworld・window_lab_newworld_blank・window_newworld_record / play /
  rewind / editor_rewind・lab_box・world_port・dxil_alloca_check・float_check 系 8 本・archmap --check が通った。残りは T-1557・T-1558。
