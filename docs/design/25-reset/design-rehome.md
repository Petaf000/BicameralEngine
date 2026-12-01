# 窓・エディタ・再生・道具を仮の世界から新しい世界へ付け替える計画(下書き・2026-12-01)

T-1374 の続きの洗い出し(作業役)。**読むだけ**で調べた(コードの書き換え・git・ビルド・試験はしていない)。行番号は main の作業ツリーで、目安。
ゲームの中身は書かない。見積もりは全部「未確認」(これまで楽観に外れてきた)。

## 0. 結論

- **結び付きの大きさ**: engine/src で仮の世界の名前(`Probe*`・`PROBE_*`)が出る行は、sim/probe_* 自身(約 7,200 行)を除いて **約 460 行・約 30 ファイル**。
  付け替えの本体は frame_loop.cpp(134 行・約 45 関数に散る)・筆(brush_panel/preview 約 60)・写しの早送り(world_copy 約 40)・遊びの指標(約 25)・描画(probe_view 12 + シェーダー 21)。
  **再生ファイル・記録・時間の操作・重さの判定・元に戻すの帳簿・保存の形はもう世界に依らない**(save/replay_*・frame/weight_check・sim_scheduler・time_control・brush_undo は Probe の参照 0)。
  コマンドの形 `sim::Command`(64 B・targetTick・sequence)も世界に依らない。**依るのは「コマンドの中身(64³ の 8 bit 座標)」と「読む物(64³ の抽出・ProbeTickHash)」と「保存点・写しの手書きの区画」**。
- **境の口の案**: `ProbeFrameInput` / `ProbeFrameReadback` がほぼそのまま口の形になっている。これを世界に依らない **`sim::World`(名前は仮)= 書く口 1 つ(コマンドの列)+ 読む口 4 つ(刻みの要約・出来事・見る体積・問い合わせ)+ 操作 4 つ(保存点・戻す・写す・表の差し替え)** に抜き出す。
  先に**仮の世界をこの口の裏に入れて**(中身は変えない)、窓の試験 46 本のハッシュが変わらないことで frame_loop の組み替えを確かめ、その後で新しい世界を同じ口に差す。
- **lab_session → gpu_lab_box は「中身」の土台にはなるが「形」の土台にはならない**: GpuMultires の上でコマンドを当てて刻む・表の差し替え・物質の付け替え・細かくする要求の順は使える。
  一方、1 刻みごとに GPU を待つ同期の形・毎刻み箱を全部読み戻して CPU とビット一致を比べる形・1 リスト 1 刻み・コマンドを 1 スレッドで当てる形は、フレームのループの世界には使えない(D-709 でビット一致の比べ自体も要らなくなった)。
  → **GpuLabBox を育てた `GpuWorld`(仮)を新しい世界の芯にし、実験室は最後にその「小さな箱の形」に載せ替える**(世界の作りを 1 つにする)。
- **順番**: R-0 止める試験を外す → R-1〜R-5 口を作り仮の世界で確かめる(並走で R-6 新しい世界の骨組み)→ R-7 **窓で新しい世界を見て置ける**(ここで新しいセルの試作・W-4 の GPU の液体が窓で見える)→ R-8〜R-10 保存点・写し・指標・再生 → R-11 輪の見る口(W-6 の前)→ R-12 実験室 → R-13 仮の世界を退かせる(D-513)。**約 20 本(1 本 2 時間まで)・未確認**。
- **D-513 の時期**: 「ビット一致の答え合わせの基準に使ってから」は D-709 で意味を失った。**退かせる条件を「窓・エディタ・再生・写し・指標が新しい世界の上で通る + GPU の液体が新しい世界にある(W-4)」に改め、W-6 の前に退かせる**のをおすすめ(司令塔が D-513 を改めると書く)。
- **D-709 で変わる所**: 再生ファイルに「機械の指紋」を足し(版 3)、指紋が違えばずれを失敗にせず知らせる。写しの早送り = 本物は同じ機械・同じプロセスなので保たれる(条件つき・§4)。
  セーブは状態だけで別の PC でも開ける。**発見の共有(15 §3)の「受け手が流し直してハッシュ一致」は別の PC で成り立たない**ので形を変える(問いの候補 §6)。

## 1. 今の結び付きの地図(Probe の名前の出る行の数 = grep。関数は目安)

| かたまり | ファイル・関数(行の目安) | 何に結び付いているか | 付け替えの重さ |
|---|---|---|---|
| フレームの芯(投げる・読み戻す) | frame_loop.cpp: FrameLoopParts(263〜266: ProbeSim・ProbePeek・ProbeSurface・ProbeView)・CreateParts(820〜873)・SubmitSim(1454〜1554: `RecordFrame(ProbeFrameInput)`)・CollectSimSubmissions / ReportSimReadback / ReportEvents / CollectFrameSlot(962〜1179: `ProbeFrameReadback`・`ProbeTickHash`・`ProbeEvent`)・`SIM_SLOT_COUNT = ProbeSim::FRAME_SLOT_COUNT`(68)・`ProbeSim::NextApplyTick`(1293 ほか)| 世界の型そのもの。投げ方(単位・抽出の 3 組・フェンス)は世界に依らない | 中(型を口に替える。流れはそのまま)|
| 窓の描画 | render/probe_view(.h 49・.cpp 86・constants 62)・shaders/render/probe_view.hlsl(716 行・`PROBE_GRID_SIZE` 21 か所)・render/debug_view_controller(gridSize)・frame_loop の RecordRenderLists(908〜937)・SpeciesScales(79)| 64³ の密な抽出(全セル + 活性の印)を光線で辿る | 中(格子の大きさ・原点・セルの大きさを値にすれば辿り方は使える)|
| 入力 → コマンド | frame_loop: QueueClicks(1180〜1246)・QueuePushes(1247)・TakeCommands(1292〜1326)・TakeClickCommands(1426〜1453)・TakeLiveCommands(2276〜2300)。sim/probe_sim.h 70〜116: MakePokeCommand・MakePushCommand・MakePlaceCommand・RemapPlaceCommand。common/probe_sim.hlsli 132〜142 の型 1〜4 | **座標が 64³ のセル番号(1 軸 8 bit・x + y×256 + z×65536)**。出来事のつつきの場所も同じ | 中(コマンドの中身を世界の長さに)|
| 筆で置く | editor/brush_panel(.h 13・.cpp 30 行)・brush_stroke(セルの道)・brush_preview(17)・surface_pick(gridSize)・sim/probe_surface(159 行 + shaders/sim/probe_surface.hlsl: 64³ の固い物の印)・frame_loop の UpdateSurfacePicker(2029)・MakeBrushPreview(2053)・当てるのは probe_tick.hlsl の ApplyPlace | セル番号・半径 0〜8 セル・17³ まで・「物」の見分けは 20 mol のしきい値(仮) | 中 |
| 元に戻す・編集の状態・プレイ・巻き戻し | frame_loop 2113〜2659(CreateSavePoints・PrepareRewind・SaveSlotFor・Undo/Redo・StartPlay/StopPlay・ApplyEditCommands・UpdateEditHold・UndoFloor)・sim/probe_save_point.cpp(352 行。**区画を手で並べる** StateRegions)| 帳簿(brush_undo・time_control・sim_scheduler)は世界に依らない。依るのは「保存点へ写す/戻す」と「単位 0 = コマンドを当てる単位」の約束 | 小〜中(口の操作にすれば流れはそのまま)|
| 反応表の差し替え・作り直し | frame/table_hot_reload(`ProbeTableSwap`)・frame_loop: TakeTableSwaps(1327〜1363)・RemapLivePlaceCommands / RemapCommandsFrom(1383〜1418: 置くコマンドの物質 ID の付け替え)・SetWorldCheck → `CheckRegionTableSwap`・ApplyMixRequest / RequestRebuild(1782〜1855)| 差し替えの型と、置くコマンドの中の物質 ID | 小 |
| 再生ファイル | save/replay_file・replay_session(Probe の参照 0。`ReplayWorld` は Sample / Blank)・frame_loop: FinishReplay(3119)・AttachReplayTables(3095)。ハッシュ = `ProbeTickHash::WorldHash()` | 刻みのハッシュの出どころだけ | 小(+ D-709 の版 3。§4)|
| 写しの早送り | sim/world_copy(.h 153・.cpp 340: 別の ProbeSim に `adoptFrom` で写す・条件は `ProbeSpeciesAmount` など 64³ の全セル)・frame/world_copy_runner(332)・editor/copy_panel(依らない)。**窓の試験 window_copy_* は DISABLED(D-521 の過渡期)** | ProbeSim を 2 つ持つ形 | 中 |
| 遊びの指標 | sim/play_metric(範囲・つつきを 64³ のセルで検査)・play_metric_measure(ProbeSim と ProbeReference で測る)・frame/play_metric_runner(依らない)・play_metric_cli。**window_metrics_* も DISABLED** | 場面の座標がセル・CPU のビット一致の参照 | 中(パッケージの書き方も変わる)|
| 重さの検査 | frame/weight_check(純粋な計算・依らない)・sim/tick_cost(`ProbeFrameReadback`・`ProbeTickHash::scheduledBlocks`)・frame_loop の WatchWeight(1034)| 読み戻しの型だけ | 小 |
| 覗き窓 | sim/probe_peek(437 行)・ApplyPeekChange(1277)・`--peek` | 観察で細かくする影 | **付け替えない(D-724 で止める)** |
| 連鎖のトレース | sim/probe_trace(526 行)・frame/trace_capture・StartRequestedTrace(3032)・`--trace` | 伝導の Work Graph の記録 | 後回し(新しい世界の段が決まってから。15 §3.1 の「法則の行の出来事」と一つにできるか見る)|
| 物理の突き合わせ | frame_loop: CheckPhysics(1077)・PushFromCommand(1063)・`--check-physics` | CPU の物理と比べる(ビット一致)| 物の結合(T-0743)と一緒に。比べは許容誤差へ |
| 坂の計器の CLI | sim/slope_gauge(19 行)・frame/slope_gauge_cli | ProbeSim で回す | D-704 の新しい形で要るかを先に決める(inventory H)|
| 実験室 | editor/lab_panel(1022)・gauge_panel(408)・sim/lab_session(740)・lab_box(1024)・gpu_lab_box(223)・lab_gauge・lab_comparison | **Probe の参照 0。もう多重解像度の世界**。ただし同期(ImmediateQueue)・毎刻み CPU とビット一致 | 後回しでよい(R-12)|
| 起動の引数 | main.cpp(6 行: `--peek`・`--trace` の範囲を `PROBE_GRID_SIZE` で検査)| | 小 |
| 窓の自動の確認 | frame_loop: MakeAutoPlayStrokes(2600〜2631: `ProbePlaceShape`)・auto_play・auto_reload・`--auto-place` の光線(セル座標)| 決まった置き方がセル座標 | 中(試験ごとに直す)|
| 止める側の中の参照 | gpu_time_tree_cost(67)・gas_fastest_layout(14)| N・D(最速の検査)は止める | 付け替えない |

## 2. 新しい世界との境の形(案)

### 2.1 口は 1 つ: `sim::World`(仮。仮想関数の型。1 フレームに数回しか呼ばないので費用は無視できる)
- **書く口 = コマンドの列だけ**(今の約束のまま。CPU は世界のバッファへ書く手段を持たない・D-107)。`RecordFrame(slot, WorldFrameInput)` の `commands`。
- **進め方**: `UnitsPerTick()`・`NextApplyTick(tick, unit)`・単位 0 はいつも「コマンドを当てる単位」(編集の状態の (E, 1) の止まり方〔T-0509〕・プレイの P がこの約束に乗っている)。単位の数は世界ごとに違ってよい(SimScheduler は数を受け取るだけ)。
- **操作**(今の ProbeFrameInput の欄をそのまま一般にする): `saveTo` / `restoreFrom`(保存点)・`adoptFrom`(写しの早送り。同じ型の別の世界)・`tableSwaps`(差し替え)・`extract`(見る体積を書く)。
- **読む口 4 つ**(`ReadFrame(slot) → WorldFrameReadback`):
  1. **刻みの要約**(刻みごと): 状態のハッシュ・帳簿の合計(液体・押す物質・体のエネルギー = D-709 で守る量)・計算したブロックの数・上限に当たった数。今の ProbeTickHash の一般の形。
  2. **出来事のリング**: 当てた・遅れた・押した・置いた(場所は世界の長さ)。15 §3.1 の「法則の行の出来事」も後で同じリングへ。
  3. **見る体積**(描画用・3 組の約束はそのまま): 原点(世界の mm)・セルの大きさ・N³ の密なセル(表の抽出の量の枠 3・温度・相/固い物の印)。最初は 1 つ(一様なレベル)、R-11 で輪ごとに 1 つずつ(入れ子の体積 = clipmap の形)。**筆の「面に沿って」の印(ProbeSurface)はこの体積から作る**(別の読み戻しを持たない)。
  4. **問い合わせ**(エディタ・計器・指標用。頼んだ時だけ): 「この点の中身と温度」「この箱の中の物質の量の和・最高温度・しきい値以上のセルの数」。答えは整数(帳簿の量)で、セルの大きさが違っても**体積で重みを付けた和**(輪の中でも意味が変わらない)。今の ProbeSpeciesAmount などの置き換え。
- 置き場: sim/world_port.h(型だけ・GPU を知らない部分と分ける)。frame_loop・world_copy_runner・play_metric_runner・tick_cost・editor はこの型だけを見る。

### 2.2 コマンドの中身は世界の長さで(Claude の一旦の決定の候補)
- 位置は**世界の座標の整数(mm・y が上 = D-518)**、大きさも mm。中身は**体積の割合**(25 §5.1: 量は体積の割合なので輪でセルの大きさが変わっても意味が変わらない)+ 物質 8 枠まで(D-713)+ 温度。
  当てる側(GPU)が、その場所の今のセルの大きさで形を塗る(粗いセルには体積の割合で混ぜる)。**同じ筆の運びが、近く(細かい)でも遠く(粗い)でも同じ量を置く**。
- 型(仮): 置く(形: 球・直方体・円柱 = 今と同じ)/ 温度を決める / つつく(熱)/ 押す(物へ力積)/ 表の印(今の型 3 のまま)/ **輪の中心を動かす**(体ができるまでの代わり。§4 の決定性のため、輪の中心はコマンドか世界の状態から決め、カメラから取らない = D-721)。
- 移る間は、仮の世界の口が新しい型を 64³ のセルに直して当てる(古い型 1〜4 も読める = 版 2 の再生ファイルが流れる)。
- 遊びの指標の場面(パッケージの `min_cell`・`size_cells`・つつきのセル)も世界の長さ(m)にする = **パッケージの書き方が変わる**(作り手から見て: セルの番号でなく場所の m で書く。輪でセルが変わっても書き直さない)。

### 2.3 lab_session → gpu_lab_box を土台にできるか
| 部分 | 使えるか | 理由 |
|---|---|---|
| GpuMultires の上で「コマンドを当てる → 細かくする要求 → 刻む」(gpu_lab_box・lab_box.hlsl)| ◎ 芯にする | 多重解像度の世界をアプリから回す唯一の道。順(細かくする → コマンド → 刻む)と表の差し替え(ReplaceTable)・物質の付け替え(RemapLabSpecies)はそのまま要る |
| 世界の組み立てから根を置く(PlaceLayoutRootBlock・T-1236)| ◎ | 仮の世界と同じパッケージ(world_cells)から新しい世界を作れる |
| 状態の区画の一覧(multires_state の VisitNestState: ハッシュ・保存点・写し)| ◎(CPU だけ)| GPU の側(段 6 = T-0760)が無い。**保存点・写し・GPU のハッシュはこの一覧から GPU のバッファの一覧を作る**(probe_save_point の手書きをやめる)|
| 1 リスト 1 刻み・コマンドの写しの置き場 1 つ | × | フレームは 1 リストに数刻み・刻みの途中で切れる。GPU のコマンドの列(目標の刻み付き・今の仮の世界と同じリング)が要る |
| コマンドを 1 スレッドで当てる | ×(T-0280 と同じ問題)| 仮の世界は 256 スレッドに直した(ADR-0125)。同じ形にする |
| 同期(ImmediateQueue で毎刻み待つ)・毎刻み箱を全部読み戻して CPU とビット一致 | × | フレームを止める。D-709 で CPU は許容誤差の参照になった |
| 細かくする印(LAB_COMMAND_TYPE_REFINE)| ○ | 輪と状態の種で細かくする(D-706・D-721)ので、エディタから細かくするのは「研究の道具」として残すかだけ |
→ **GpuLabBox を `GpuWorld`(仮)へ育て、LabSession は最後(R-12)に GpuWorld の「箱の形・輪なし」の使い手にする**。実験室と世界でコードが 2 つにならない。

## 3. 付け替えの順と段の分け方(1 本 2 時間まで。見積もりは全部未確認)

考え方: 窓の試験(window_* 46 本)は frame_loop の微妙な流れ(編集の状態の (E, 1)・保存点からの元に戻す・プレイとやめる・刻みの境の差し替え・再生)を全部押さえている。
**先に口を作って仮の世界を口の裏に入れ、試験のハッシュが変わらないことで組み替えを確かめる**(仮の世界を答え合わせの最後の役に使う)。新しい世界で一から書くと、この流れを試験なしで作り直すことになる。
口の裏の仮の世界の包み(数百行)は R-13 で捨てる(作りの 2 回目は包みだけ)。

| # | 中身 | 合格 | 前提 |
|---|---|---|---|
| R-0 | 止めると決めた試験(inventory §6 の 48 本)を ctest で外す(DISABLED かラベル。**コードは消さない**)。window_copy / metrics / regions_copy の DISABLED の理由を控える | 残りの ctest の結果が変わらない・ランナーの時間が減る(測る)| D-726 |
| R-1 | 口の型(sim/world_port.h: WorldFrameInput・WorldFrameReadback・刻みの要約・出来事・見る体積・問い合わせ)と、仮の世界の包み(ProbeWorld: 中で ProbeSim を呼ぶだけ)| ビルドが通る・包みの CPU の試験(要約の写し替え)| — |
| R-2 | frame_loop の投げる・読み戻す・重さの見張り・tick_cost を口へ(SubmitSim・CollectSimSubmissions・ReportSimReadback・ReportEvents・WatchWeight)| window_replay_* ・window_play_* ・window_blank_* のハッシュ列が前と同じ | R-1 |
| R-3 | 保存点・戻す・表の差し替え・作り直し・編集の状態を口の操作へ(CreateSavePoints・PrepareRewind・SaveSlotFor・TakeTableSwaps・Remap・Rebuild)| window_place_* ・window_hot_reload_* ・window_mixer_* ・window_rebuild_* ・window_play_table_* が同じ | R-2 |
| R-4a | コマンドを世界の長さに(§2.2 の新しい型・包みが 64³ に直す・古い型も読む)| 版 2 の再生ファイルが前と同じハッシュ・新しい型で記録 → 再生が同じ | R-3 |
| R-4b | 筆・カーソルの表示・面に沿って・つつき・自動の確認の置き方を世界の長さに(brush_panel・brush_stroke・brush_preview・surface_pick・MakeAutoPlayStrokes)| brush_* ・surface_pick の CPU の試験・window_place_* / window_play_* を新しい型で記録し直して record/play が一致 | R-4a |
| R-5 | 見る口: 見る体積(原点・セルの大きさ・N³)。probe_view.hlsl の格子の大きさを値に。ProbeSurface を見る体積の印に一つにする | image_* が同じ絵(差 0)・surface_pick の試験 | R-2 |
| R-6a | 新しい世界の骨組み `GpuWorld`(GpuLabBox から): GPU のコマンドの列(目標の刻み・数刻み/リスト・256 スレッドで当てる)・世界の組み立てから根を置く・今ある段(反応 + 伝導)で刻む | 同じ機械で 2 回 = 同じハッシュ列・CPU の StepNest と許容誤差 | 並走可(R-1 の型だけ要る)|
| R-6b | GpuWorld の刻みの要約を GPU で(区画の一覧からハッシュ・帳簿の合計 = T-0760 の一部)と出来事のリング | 要約が CPU の HashWholeNest と同じ(同じ機械)| R-6a |
| R-7 | GpuWorld の見る体積(一様なレベル 1 つ)+ 窓の起動で世界を選ぶ(`--world new` 仮)。筆・時間の操作・記録と再生が新しい世界で動く | **窓で置いた物が新しい世界で燃える・流れるのが見える**(画像)・新しい世界の window_*_record/play が一致 | R-2〜R-5・R-6b |
| R-8a | GpuWorld の保存点と戻す(区画の一覧 → GPU のバッファの一覧。T-0740・T-0760)→ 編集の状態・プレイ・元に戻す | window_play_* ・window_place_tick0_* を新しい世界で | R-7 |
| R-8b | 写しの早送り(GpuWorld の adoptFrom・条件は問い合わせの口)。T-0741 | gpu_world_copy の形(写し = 本物・同じ機械)・window_copy_* を新しい世界で(DISABLED を外す)| R-8a |
| R-9 | 遊びの指標(場面を m で・測る量は問い合わせの口・CPU の参照は許容誤差)と重さの検査(段ごとの内訳の口だけ)。T-0742 | window_metrics_* を新しい世界で・play_metric の試験 | R-8b |
| R-10 | 再生ファイル版 3: 世界の種類「新しい世界」・機械の指紋・ずれの扱い(§4)| replay_file の試験(版 1〜3)・指紋が違う時は止めずに「刻み t からずれた」を出す | R-7 |
| R-11 | 輪の見る口: 輪ごとの見る体積(入れ子)・描画は細かい体積から辿る | 2 輪の場面で境目に穴・二重の描画が無い(画像)| W-5(輪が動く)|
| R-12 | 実験室を GpuWorld の箱の形へ(同期をやめる・CPU との並べ比べはボタンで許容誤差)| window_lab* を新しい世界で | R-8a |
| R-13a | 既定の世界を新しい世界に・残りの窓の試験を向け替え・仮の世界の版の試験を消す | ctest が新しい世界だけで通る | R-7〜R-10・W-4 |
| R-13b | 仮の世界を消す(sim/probe_* 約 7,200 行・probe_tick 系のシェーダー・包み・覗き窓・`--peek`)= D-513 | ビルドが通る・Probe の名前が engine/src に残らない(止める側を除く)| R-13a |

- 並べ方: R-0 → R-1 → (R-2 → R-3 → R-4a → R-4b → R-5)と並走で(R-6a → R-6b)→ R-7 → R-8a → R-8b → R-9 / R-10 / R-12(並走可)→ R-11(W-5 の後)→ R-13a・b。
- **窓で見て触れるようになる所**:
  - **新しいセルの試作(中身の枠 8・面の流れ)**: R-7 の後。試作のセルが GpuMultires の上に作られるなら、見る体積を書く関数(セル → 量の枠 3・温度)を 1 つ替えるだけで窓に出る(口の外は変わらない)。
    試作が別の箱で作られるなら、その箱も `sim::World` を実装すれば窓に出る(R-1 の型だけ要る)。
  - **広い水(T-1375)**: W-1〜W-3 は CPU の測り場で窓は要らない。**W-4(GPU の多重解像度の液体)は GpuWorld の段として作れば R-7 の窓でそのまま見える**。
    W-5(輪が動く)は「輪の中心を動かす」コマンド(§2.2)で窓から動かせる。W-6(1 km の川を窓で)は R-11 と、1 km の地形を作る道具(あるか未確認・wide-water §8)が要る。
- ROADMAP の段 8(T-0738〜T-0747)との対応: T-0738 → R-5・R-7・R-11 / T-0739 → R-4b・R-7・R-12 / T-0740 → R-8a / T-0741 → R-8b / T-0742 → R-9 / T-0744 → R-5 / T-0745・T-0746 → R-13 /
  T-0743(物理の結合)は物の試作と一緒(この計画の外)/ T-0747(気体の木)は止める側。**段 8 の行をこの R の列で置き換える**のをおすすめ。
- 全体: 17 本(R-0〜R-13b)+ 長引いた所の分け直しで **約 20 本の見込み(未確認)**。R-2・R-3 は frame_loop が大きく 2 時間を超えうる → 着手時に関数の束で分ける。

### 3.1 試験の扱い
- **止めると要らなくなる 48 本**(放射・距離ごとの段・相の層・物の殻・刻みの長さの研究): R-0 で ctest から外す(最も重い試験がほぼ全部ここ = ランナーの時間がすぐ減る)。
  コードと試験のファイルを消すのは、仮の世界の中にある分(probe_phase*・probe_radiation・gpu_probe_physics_radiation)は R-13b で、多重解像度の側にある分(相の層・距離ごとの段・刻みの長さ)は別のチケット(止める物を消す)で。
- **付け替える 83 本**の仕分け:
  1. 世界に依らない CPU の試験(weight_check・sim_scheduler・time_control・brush_stroke・brush_undo・brush_preview・replay_file・edit_table・surface_pick): **そのまま**(R-4b・R-5・R-10 で中身を足すだけ)。
  2. window_*(46 本・record/play の組が多い): R-2〜R-5 の間は**仮の世界のまま、組み替えの確かめ(ハッシュ不変)に使う**。R-7〜R-12 で新しい世界の版を足し、R-13a で仮の世界の版を消す。
     record/play は同じ機械なので D-709 の後も意味を保つ。
  3. gpu_probe_*(sim・place・rewind・tables・blank・fire・physics・gas・liquid・peek・trace と _warp): 形が「CPU とビット一致」→ 新しい世界では **「同じ機械で 2 回 = 同じハッシュ」+「法則の芯は CPU と許容誤差」** に書き直す。
     peek は消す(D-724)。gas・liquid は消す(式は liquid_flow / gas_flow の .hlsli に残る。新しい世界の液体の試験は W-4 で作る)。trace は新しい段が決まるまで消す。physics は物の試作(T-0743)と一緒に。
  4. gpu_world_copy・gpu_play_metric・play_metric・world_copy: R-8b・R-9 で新しい世界で書き直す。
  5. image_*: 新しい世界の絵で基準画像を取り直す(R-7・R-11)。
- **_warp の組**: D-709 で HW と WARP は「別の機械」。HW と WARP で同じハッシュは求めない。WARP は「シェーダーが壊れていないかの煙の試験」数本だけに減らすのをおすすめ(ランナーの時間。Claude が決めてよい所)。

## 4. 決定性が同じ機械までになった(D-709)ことで変わる所

**同じ機械の決定性を守る約束**(新しい世界に最初から入れる。破ると record/play・写し・元に戻すが全部壊れる):
- 浮動小数点(f16 の速さ・圧)の原子的な足し算を使わない。足す順を決める(25 §1 の「足す順を決めて」)。tools/float_check を書き換える時(25 §5.4)に「浮動小数点の原子操作の禁止」を検査に足す。
- **法則の分かれを測った時間で決めない**: 速い所だけ刻みを分ける(D-712)・器が尽きたら粗くする(D-725)・眠る・起きるは**状態だけ**で決める。予算(D-468)はセルの大きさで収め、予算の余りで結果を変えない。
- **輪の中心はコマンドか世界の状態(体)から**。カメラや窓の大きさから取らない(D-721。取ると見るだけで結果が変わる = D-403 にも反する)。

| もの | 今 | D-709 の後 |
|---|---|---|
| 再生ファイル | どの機械でも同じハッシュ(機種間の比較も用途)| **版 3: 見出しに機械の指紋**(GPU の種類・ドライバの版・エンジンのビルド・シェーダーの版)。同じ指紋 = 今まで通りハッシュを突き合わせ、ずれたら失敗(不具合)。違う指紋 = コマンドは流し、ずれは失敗にせず「刻み t からずれた」を 1 回出す(`--replay-strict` で失敗に)。帳簿の量は整数なので、ずれた再生でも保存の検査は回せる。15 §2 の「機種間の比較(04 §5)」の用途を外す |
| 写しの早送り | 写し = 本物(決定性)| 同じプロセス・同じ機械なので **写し = 本物は保たれる**(試験に残せる)。条件: 写しの器の大きさ・輪の中心・眠りの判定が本物と同じ(器が小さいと D-725 で粗くなって違う結果になる)。写しにコマンドを当てなければ体(輪の中心)は動かない |
| 遊びの指標 | 同じ表なら毎回同じ値(どの機械でも)| 同じ機械で同じ値。**前の版との差は同じ機械で測った値どうしで比べる**(値のファイルに指紋を書く)|
| セーブ | 初めの状態(どの GPU でもビット同じに作り直せる = R-G1)+ 真実の差分。温めた始まり(D-608)をハッシュとセーブに入れる | 状態だけを持つ → **別の PC でも開ける**。世界の生成は整数のまま(25 §5.4)なので初めの状態は種から作り直せる見込み(作り直せない時の退く道 = 初めの状態をファイルに持つ・15 §1 の値はそのまま)。速さ f16・圧のずれ f16 は「導かれる値」ではなく状態なので差分に入れる。全体を解く圧をやめた(D-714)ので温めた始まりは要らなくなる見込み。「セーブ → 読み込み → N 刻み = セーブせず N 刻み」の試験は同じ機械でだけ。別の PC では読み込んだ後に少しずれうる(遊びに見える差は無い見込み・未確認)|
| 発見の共有(15 §3・D-110)| 受け手が流し直してハッシュ一致(D-205)| **別の PC では成り立たない** → 形を変える(§6 Q-A)|
| 実験室の記録(BLAB)| CPU と GPU のビット一致 + 再生 | 同じ機械で再生一致。CPU とは許容誤差 |
| 試験 | CPU とビット一致・HW と WARP も一致 | 同じ機械で 2 回一致 + CPU と許容誤差。HW と WARP は比べない |

## 5. 段ごとの合格の書き方(共通)
- 口の組み替え(R-1〜R-5): **仮の世界のハッシュ列が 1 つも変わらない**ことを合格にする(試験の期待を書き換えない)。
- 新しい世界(R-6〜R-12): 「同じ機械で 2 回 = 同じハッシュ列」「record → 別の起動で play = 同じハッシュ列」「CPU の参照と許容誤差」「帳簿の量(液体・押す物質)が出入りを引いて 0」。
- 窓の絵: 画像の比較(image_compare)。新しい世界の基準画像は R-7 で初めて取る(取った時にユーザーに見せる候補)。

## 6. 【エンジン】の問いの候補(作り手から見た違い)

- **Q-A 発見の共有の形**(15 §3・D-110。D-709 で前の形が成り立たない):
  (a) 結果の状態(その範囲の差分)を一緒に送る: 受け手はいつも送り手と同じ結果を見る。ファイルは範囲の大きさしだいで大きい(未確認)。
  (b) コマンドだけ送り、受け手が自分の機械で流し直す: 軽い。別の PC では燃え広がりの形などが少し違う結果になりうる。
  (c) 状態を送って見せ、受け手が「自分の世界で試す」と流し直せる。おすすめ (c)(必ず同じ物が見え、試し直しもできる)。
- **Q-B プレイヤーの PC で記録した再生ファイルを開発の PC で開く時**(不具合の再現):
  (a) 再生ファイルに一定の間隔(値。例 10 秒)の状態を入れ、ずれたら直前の状態から流し直す: 長い記録でも不具合の近くを再現できる。ファイルが大きくなる(未確認)。
  (b) コマンドだけ: 小さいが、別の PC では長い記録ほど違う展開になり、不具合が出ないことがある。
  おすすめ (a)(セーブと同じ「状態」の形を使い回せる)。開発中の自分の機械の再生は今のまま(状態なしで一致)。
- (問いにしない・Claude の一旦の決定の候補): コマンドと指標の場面は世界の長さ(mm・m)で書く / 実験室は新しい世界の小さい箱に一つにする / WARP の試験は煙の数本に減らす / D-513 の退かせる条件の改め(§0)。

## 7. 未確認・気づいた食い違い
- 見積もり(本数・時間)は全部未確認。R-2・R-3 は frame_loop(3195 行)の束しだいで 2 時間を超えうる。
- 新しいセルの試作をどこに作るか(GpuMultires の上か、別の箱か)を読んでいない。どちらでも R-1 の型に乗る形にしておけば窓に出せる。
- 見る体積の大きさ(N = 64〜128・輪ごとの縦の数)と描画の費用は測っていない(描画の取り分 12 ms の中)。
- 1 km の地形を作る道具はあるか未確認(W-6 の前に要る)。
- window_copy_* ・window_metrics_* ・window_regions_copy_* は D-521 の過渡期から DISABLED のまま = **今、窓の写しの早送りと指標は試験されていない**(R-8b・R-9 で戻す)。
- 15 §1 の「R-G1(初めの状態がどの GPU でもビット同じ)」と 15 §3 の「受け手のハッシュ一致」、15 §2 の「機種間の比較」、14 の T-0412 の注「同じコマンドなら本物と同じ」(同じ機械なら成り立つ)は D-709 と食い違う → 15 を直す時に一緒に(司令塔)。
- D-513 の本文(「答え合わせ(ビット一致)の基準に使ってから退かせる」「段 6〜8」)は D-709 で前提が変わった。
