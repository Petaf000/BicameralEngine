# T-1608 R-13a-10: 坂の計器 `--slope-gauge` と試験 slope_check を新しい世界の CPU の参照へ

- Status: Done(2026-12-05 wt6・t-1608-r13a-10-slope-gauge。main〔18ae18a4 = t-1596 のマージの記録の後〕へ rebase 済み)
- 種類: 工学(道具と試験の乗り換え。シミュの結果は変えない)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-10)
- 設計: docs/design/25-reset/design-rehome.md §3 / 決定: D-752(坂の計器は消さずに新しい世界へ移す)・D-709(CPU と GPU のビット一致は捨てた。CPU は許容誤差つきの参照)・D-487 ②(坂を上ったら警告・表はそのまま)

## 目的(1〜2 行)
反応表が坂を上るかを数える道具(`bicameral --slope-gauge <刻み>`・sim/slope_gauge)と、その物差しの試験 slope_check を、仮の世界の
CPU の 1 セルの刻み(ProbeWorldSeed・ProbeStepCell・ProbeReference)から、新しい世界の CPU の参照(StepGpuWorldReference。T-1538)の上へ移す。

## 完了条件
- [x] 計器のなぞり: 新しい世界の刻みの核(multires.hlsli の MrStepCellWait → RxStepCellWait)と同じ手順(種 LAB_WORLD_SEED・セルの ID MrCellId・
      ブロックの印 busyTick〔つつかれたままの MR_BUSY_POKED はこの刻みの印 = StepNest の ResolvePokes と同じ〕)。
      sim/slope_gauge の ReplayWorldBoxCell(箱のセル 1 つ)・CountWorldSlopeTick(刻み 1 つ)。仮の世界の CountProbeSlopeTick は消した
- [x] 伝導の後・反応の前のセル = 刻む前の成分 + 刻んだ後のエネルギー(反応はセルのエネルギー〔熱 + 化学〕を変えない)。伝導の作りをなぞらない
- [x] 新しい世界の CPU の参照を 2 つの半分に分けた(ApplyGpuWorldReferenceCommands = 単位 0・StepGpuWorldReferenceNest = 単位 1。
      StepGpuWorldReference は 2 つを続けて呼ぶだけ = 結果は同じ)。遊びの指標の CPU の参照 MeasurePlayMetricNewWorldReference に刻みごとの見張り
      (NewWorldReferenceWatch = コマンドの後・刻む前の木と刻んだ後の木)を足し、仮の世界の MeasurePlayMetricReference の見張りは外した(使い手は計器だけだった)
- [x] CLI: 窓の --new-world と同じ箱(frame_loop の NewWorldOptions を frame_loop.h へ出した)で遊びの指標の場面を流す
- [x] slope_check: 燃える木箱を新しい世界の CPU の参照(tests/new_world_reference.h の箱 = 根 4³・32³ セル・世界のセル 16 から)で。
      面の熱の流れは箱のセル(レベル 0)の同じレベルの面の式(TxConduction = HcFaceFlow(MrFlowSide(温度, MrFaceLimit)))で数え、
      箱の端に触れない内側のセルで「刻む前 − 流れの和 = 刻んだ後のエネルギー」を確かめる(仮の世界の「エネルギーの合計が保存される」の代わり。
      新しい世界の箱の端は開いた世界の端で外と熱をやりとりするので、合計の保存は見ない)
- [x] 合格: 同じ表で「坂を上る / 上らない」の判定が前と同じ(作業ログ)・release 警告 0
- [x] rebase main・dxil_alloca_check を含む試験・archmap --check・ready の印

## 判断待ち(仮で進めたもの。ユーザー未確認)
- なし(D-752 で移すと決まっている)。作り手から見た違いは次の「メモ」の 1・2。

## メモ
1. **作り手から見た違い(計器の数)**: 場面は窓の --new-world と同じ 32³ の箱で流れる(仮の世界は 64³)。箱の外(世界のセル 16〜47 の外)の物は無い。
   燃え方は新しい世界の作り(流れが無い・箱の端が開いている。T-1500)に従うので、坂を上った回・ξ の数は前と同じにはならない(D-709)。
   判定(どの規則が坂を上るか)を比べる。
2. **見張りの費用**: 計器を付けると毎刻み木を 1 つ写す(32³ の箱で数 MB)。slope_check の 600 刻みで CPU 24.4 秒(40.6 ms/刻み。仮の世界 27.6 ms/刻み)。
3. 細かくしたセル(refineBlocks > 0 の箱の細かいブロック)は数えない(窓の --new-world は refineBlocks 0)。溢れを使う木(wideCells)の箱は今は無い。
4. **新しい世界の反応の行(C-4)について**: C-4(T-1449)の行の形は捨てる試作(shaders/bench/cell_rows)で、新しい世界(GpuWorld)の刻みはまだ今の反応表の
   RxStepCellWait を使っている。計器はその刻みの核をなぞる。C-4 の行が GpuWorld に入ったら、ReplayReaction(slope_gauge.cpp)を同じ核に合わせて直す
   (なぞりの食い違いの数 replayMismatches が 0 でなくなるので気づく)。
5. 触った共通の所: sim/gpu_world.h(宣言 2 つを StepGpuWorldReference の下に足しただけ。要約の構造は触っていない = wt2 の T-1596 と重なるのは宣言の並びだけ)・
   sim/gpu_world_reference.cpp(関数を 2 つに分けた)・frame/frame_loop.{h,cpp}(NewWorldOptions を無名の名前空間から出した)・sim/play_metric_measure.{h,cpp}。

## 作業ログ
- 2026-12-05(wt6・t-1608-r13a-10-slope-gauge。main = baf20ffd から): 上の乗り換え。release のビルド(警告 0)・archmap --check(map.yaml の slopegauge を CountWorldSlopeTick へ)。
  **判定の比べ(同じ表・同じ場面)**:
  | 何を | 仮の世界(main の版) | 新しい世界(この枝) |
  |---|---|---|
  | slope_check 600 刻み(試験の表) | どの規則も坂を上らない・なぞったセル 3・食い違い 0・伝導の坂を上った面 0 | どの規則も坂を上らない・なぞったセル 4・食い違い 0・伝導の坂を上った面 0・内側のセルのエネルギーの食い違い 0 / 1,620 万 |
  | slope_check --burn 6000 | 坂を上らない・なぞったセル 3・CPU 339 秒 | 坂を上らない・なぞったセル 4・食い違い 0 / 1 億 6,200 万・CPU 768 秒 |
  | `--world sample --slope-gauge 6000`(指標 sealed_fire_out) | 5,160 刻みで止まる・坂を上った反応 0 回・なぞったセル 3・618 秒 | 6,000 刻み(止まらない)・坂を上った反応 0 回・なぞったセル 4・173 秒 |
  規則ごとの ξ は 4 桁まで同じ(boudouard 0.98 mol・セルロースの熱分解 38.4 mol など)。ξ と回の差は箱の大きさ(32³ / 64³)と新しい世界の作りの差(D-709)。
  **司令塔へ(気づいたこと)**: T-0518 の記録(2026-10-15: 同じ場面で boudouard が 179 回坂を上った・進んだ反応 650 回)は、今は仮の世界でも出ない
  (火が木箱に燃え広がらず、反応するセルは 600〜6000 刻みで 3 つ。セルロースは 11,426 mol のうち 11,387 mol 残る)。
  坂を上る判定を確かめる場面としては弱い(どちらの世界も「上らない」で一致するだけ)。燃え広がらないのがいつからか・意図かはこのチケットでは調べていない。
  新しい世界で sealed_fire_out が 6,000 刻みで止まらないのは、熱い 1 セルが冷めない(新しい世界に熱の放射が無い)ためと見ている(未確認)。
- 同日: main(18ae18a4)へ rebase。release のビルド(警告 0)・archmap --check。試験(release): CPU 7 本(slope_check・play_metric・dxil_alloca_check・
  world_port・blank_world・reaction_package_scene・reaction_replay_table)と GPU 5 本(gpu_world・gpu_world_reference・gpu_play_metric・
  window_newworld_record・window_newworld_play)が通った。R-13a-8(hot_reload・reaction_species_remap を新しい世界へ)には時間が足りず進んでいない(T-1609 は作っていない)。
