# T-1588 R-13a-4: 世界に依らない機能の CPU の試験を、仮の世界の ProbeReference から新しい世界の CPU の参照へ

- Status: Done(2026-12-05 wt6・t-1588-r13a-4。main〔a07265a3 = Merge t-1575 の後〕へ rebase 済み)
- 種類: 工学(試験の乗り換え。エンジンの機能は変えない)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-4)
- 設計: docs/design/25-reset/design-rehome.md §3・§3.1 / 決定: D-513(仮の世界を退かせる)・D-709(CPU と GPU のビット一致は捨てた。決定性は同じ機械・同じ入力まで)

## 目的(1〜2 行)
表の読み方・再生ファイルの表・ブランクの世界・遊びの指標の形のように「世界の作りに依らない機能」の CPU の試験を、仮の世界の
ProbeReference(64³ の CPU の刻み)から新しい世界の CPU の参照(StepGpuWorldReference。T-1538)へ載せ替え、R-13b(仮の世界を消す)で消える物に頼らないようにする。

## 段の選び方
- T-1563 の表(main の版)で R-13a-3(T-1587)の次。CPU の試験だけを替える段なので、D-750(既定の世界の切り替えは気体・液体・物が新しい世界に入ってから =
  引数なしは古い世界のまま)にも、D-751(版 1・2 の再生ファイルを古い世界を退かせた後に読めなくしてよい = R-13b-1)にも当たらない
  (窓の既定の世界・再生ファイルの読み方は変えない)。窓のハッシュ・前の実行ファイルの再生ファイルの一致は変わらない(エンジンの中で動かしたのは表の差し替えの印を作る関数の置き場だけ)。

## 完了条件
- [x] 試験の部品 tests/new_world_reference.h: 窓の --new-world と同じ箱(根 4 × 4 × 4 = 32³・世界のセル 16 から・表の世界の組み立て)を作り、
      刻みごとに 表の差し替えの印 → 物質の一覧が変われば箱の全部のセルを名前で付け替える(RemapLabBox = GpuWorld::RecordTableChange の CPU の参照)
      → その刻みのコマンドを当てて刻む(StepGpuWorldReference)。要約は SummarizeGpuWorldNest(GpuWorld の刻みの要約と同じ関数)
- [x] blank_world: 世界の組み立ての無い表(空の表・試験の表から組み立てを外した表)で、要約の区画のハッシュ(ブロックの見出しの区画 blocks を除く)・エネルギー・液体の量が刻み 0 のまま・どの物質も 0
- [x] reaction_package_scene: ランタイムの表と試験の表で、新しい世界の箱の燃える場面(窓の --auto-ignite と同じ壁 = 世界のセル (28, 32, 32))の要約が毎刻み同じ・炭と水蒸気ができる。
      `--distribution`(T-0163 の研究・ctest の外)は仮の世界の刻みの中身(ブロックの印・待ちの種)を読むので仮の世界のまま(R-13b-2 で消すか移す)
- [x] reaction_replay_table: 記録・再生とも新しい世界の参照で、表の差し替え(速さ・熱容量)と物質を足す・消す差し替え(オゾン)を含めてハッシュ列が一致。
      再生ファイルは新しい世界の記録(SetSimulation(GpuWorld)・読み直して simulation が GpuWorld)。コマンドは世界の長さ(MakeWorldPokeCommand・MakeWorldPlaceCommand)
- [x] play_metric: 範囲の中だけの量を、仮の世界のセルの並び(ProbeCellIndex・MeasurePlayMetricQuantity)から新しい世界の問い合わせ(MakePlayMetricWorldQuery → AnswerGpuWorldQueries)へ
- [x] 表の差し替えの印 MakeTableCommand・TableCommandVersion を sim/probe_sim から sim/world_command へ移した(世界に依らない印。probe_sim.h は world_command.h を読むので呼び手はそのまま)。map.yaml に該当のノードは無い
- [x] release のビルド(警告 0)・archmap --check
- [x] 試験: blank_world・reaction_package_scene・reaction_replay_table・play_metric・world_port(MakeTableCommand を使う)・gpu_world・gpu_world_reference・window_newworld_*・dxil_alloca_check(作業ログ)

## メモ
- **blank_world の見方を変えた**: 新しい世界の状態の要約(= GpuWorld の WorldTickSummary::cellHash)はブロックの見出しの区画(blocks)を含み、
  そこには刻みの段取りの印(activeTick・busyTick・wakeTick。common/multires.hlsli の MrBlock)があるので、何も起きない世界でも
  刻み 1・3・4 … で変わった(初めの版の試験はこれで落ちた)。仮の世界のハッシュはセルだけだった。世界の中身の区画(セル・頁・端数など)が刻み 0 のままかで見る。
  作り手から見た違い: 新しい世界では「何も起きていないのに状態のハッシュが変わる」ことがある(ハッシュの一致で世界の同じを見る使い方には効かない。
  静止の判定に使うなら blocks を除いた区画を見る)。司令塔へ: 要約のハッシュから段取りの印を外すかは新しい世界の要約の持ち主(R-6 の続き)が決めること。
- 前の版の reaction_package_scene は「最後の全部のセルのバイト・熱のキャッシュ・抽出が同じ」も見ていた。新しい世界は区画ごとのハッシュ(状態の全部)を比べる。
  熱のキャッシュと見る体積は状態から作るので、別に比べない(CPU の見る体積の作りが新しい世界に無い)。ScheduledBlocks(計算したブロックの数)の比べも無くなった(要約の realBlocks は比べる)。
- 新しい世界の箱は 32³(仮の世界は 64³)。場面は世界のセル 16〜47 の中に収まる(木箱の壁 28・オゾンの 30)。
- 仮の世界のまま残した CPU の試験(R-13a-4 の外): physics_heat・probe_gas・probe_liquid・rest_return・reaction_species_remap(R-13a-8)・slope_check(R-13a-10)。

## 作業ログ
- 2026-12-05(wt6・t-1588-r13a-4。t-1587-r13a-3 の先頭 5b3d32c0 から): 上の載せ替え。途中でサーバーが止まって 1 度中断(編集は残っていた)。
  release のビルド(警告 0)・archmap --check。rebase の前の試験(release): blank_world・reaction_package_scene・reaction_replay_table・play_metric・
  world_port・world_layout・dxil_alloca_check(CPU 7 本)と gpu_world・gpu_world_reference・gpu_play_metric・window_newworld_*・image_newworld_*・
  window_replay_(record・play・editor)・window_hot_reload_(copy・record・play)・window_table_edit(GPU 22 本)が通った。
- 同日: main(a07265a3)へ rebase。release のビルド(警告 0)・archmap --check・CPU 7 本(blank_world・reaction_package_scene・reaction_replay_table・play_metric・
  world_port・world_layout・dxil_alloca_check)と GPU 22 本(gpu_world・gpu_world_reference・gpu_play_metric・window_newworld_*・image_newworld_*・
  window_replay_(record・play)・window_hot_reload_(copy・record・play))が通った。R-13a-10(坂の計器を新しい世界へ)には進んでいない(司令塔の指示)。
