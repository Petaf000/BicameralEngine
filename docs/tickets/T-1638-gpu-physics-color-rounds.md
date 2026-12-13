# T-1638 GPU の物の物理の彩色を「塗り終わるまで」に(工学)

- Status: Done(2026-12-14 wt3 の作業役。ADR-0653)/ 前: Todo(2026-12-12 wt4 の作業役が T-1602 から分けた。T-1627〔SolveColor を色ごとの間接 Dispatch に〕はマージ済み。**wt3 が続けて T-1628〔1 色の中身を縮める・t-1628-solve-color〕で色の解きを触るので、その後か T-1628 の中で合わせる**)
- 種類: 工学 / PC: 必須(GPU)/ 見積もり: 1 本
- 親: T-1602・T-1627 / 決定: D-468・D-428 / ADR-0639(GPU の物の物理の固定の数)

## 目的
彩色(Jones-Plassmann)の回数は固定(既定 24)。硬いジョイントでつないだ欠片(塊 44〜84・ジョイント 87〜149)は 24 回で塗り切れない(overflow 4)。
試験は --color-rounds 64 で通している。回数を GPU が決める形(塗れていない物が残る間だけ回す = 間接の回数・述語)にするか、既定を上げるかを、
wt3 の色ごとの間接 Dispatch の形に合わせて決める。色の数の上限(PX_GPU_MAX_COLORS 16)もここで見る。

## 完了条件
- [x] 7 場面が --color-rounds なしで overflow 0
- [x] 1000 個の山の費用が前と同じか下がる(docs/perf.md)

## 作業ログ
- 2026-12-14 wt3: 回数を GPU が決める形にした(ADR-0653 = 固定の並列の回の後、1 グループ〔1024 スレッド〕の ColorRemaining が最後の組の中でその場で塗り、
  塗れていない動く物が残る間だけグループの壁を挟んで回す)。物は優先度の高い隣が全部塗れた時だけ塗れ、塗れた色は変わらないので、色は回の分け方に依らず
  優先度の順の greedy(= CPU の PhysicsWorld::ColorBodies)と同じ。間接の回数・述語の形は、回ごとに引数のバッファの状態を移す結び付けが要り、空の回の費用も残るので採らなかった。
- 既定の colorRounds 24 → 8(どの値でも同じ色)。1000 個の山: 彩色の計 0.097 → 0.073 ms・合計 4.668 → 4.676 ms(揺れの内)・ハッシュ 438a03887671a542 は colorRounds 1/4/8/24 で同じ。
- 試験の --color-rounds 64 を外した(割れた直後の 7 場面・impact_box_2・impact_box_2_all_joints)。PX_GPU_MAX_COLORS 16 は据え置き(7 場面とも overflow 8〔色が多すぎる〕なし。
  上げると反復ごとに空の色の間接の Dispatch が増えるだけ)。
- physics_bindings.hlsli は変えていない(新しい入口は physics_step.hlsl の ColorRemaining だけ。wt4 の T-1637 と重ならない)。

## マージの注意(2026-12-14 wt3。wt4 の T-1637〔物の物理の組の枠を池に〕と同じ辺りを触る)
- 文字の衝突(どちらも残す。T-1637 の票にも同じ一覧がある):
  - engine/src/sim/gpu_physics.cpp の SHADER_NAMES・PASS_NAMES の配列(こちらは ColorRemaining、T-1637 は PairScan・PairFill を足す。数は両方の和)。
  - engine/src/sim/gpu_physics.h の Pass の enum と GpuPhysicsOptions(こちらは colorRounds 24 → 8、T-1637 は slotsPerBody → pairsPerBody。隣の行)。
  - shaders/CMakeLists.txt の物理のパスの foreach の 1 行(末尾に ColorRemaining PairScan PairFill)。
  - tests/CMakeLists.txt の impact_rounded 0〜6・impact_box_2・impact_box_2_all_joints(こちらは --color-rounds 64 を外した、T-1637 は --slots-per-body 32 を外す = 両方外す。コメントも両方残す)。
  - shaders/sim/physics_step.hlsl(こちらは ColorRound の後に ColorRemaining を足しただけ。T-1637 の書き換えとは離れている)。
- 意味の衝突は無いと見ている: ColorRemaining は NextColor → physics_bindings.hlsli の NeighborCount・NeighborOf(隣の一覧)だけを読み、組の枠(g_slotsPerBody)を直接使わない。
  T-1637 が隣の一覧の作り方を変えても、ColorRemaining はそのまま付いていく。マージ後に impact_rounded 0〜6 と convex_heap のハッシュ・overflow 0 で確かめる。

## 試験(2026-12-14 wt3。rebase main〔26d539d0〕の後)
- release のビルド 20261213-205409-build(警告 0。float_check はビルドの中)。
- GPU の物理の組 20261213-210307-test(8 本)・CPU の physics 22 本 + dxil_alloca_check + GPU の丸めた凸の組 20261213-210353-test(22 + 6 本)。
- 7 場面 + impact_box_2・all_joints(--color-rounds なし)20261213-222149-test。archmap --check OK。
