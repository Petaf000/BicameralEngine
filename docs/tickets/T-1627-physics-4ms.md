# T-1627 物の物理を 1000 個で目安 4 ms へ: 広域の選別を格子のハッシュに・色ごとの解を間接の Dispatch に

- Status: Done(目安 4 ms には届かない。残りは T-1628・T-1629)
- 種類: 工学(測ってから入れる)
- PC: 必須
- マイルストーン: D-746(物の物理の 1 ティックの目安 4 ms)
- 設計: docs/design/08(物の物理)/ 決定: ADR-0635(広域の選別の格子・色ごとの物の一覧の間接の Dispatch)
- 前: T-1592(1000 個で 11.18 ms の内訳と道の案)

## 目的
丸めた凸 1000 個の山(convex_heap 1000)で、物の物理の 1 ティックを D-746(目安 4 ms)へ近づける。
T-1592 の道の案 ① 広域の選別を格子のハッシュに(3.0 → 0.2〜0.4 ms の見込み)② SolveColor を色ごとの間接の Dispatch に(6.7 → 2〜3 ms の見込み)を、測ってから入れる。

## 完了条件
- [x] ① と ② の前後を同じ場面・同じ GPU で測り docs/perf.md に残す
- [x] 結果が前と同じ: convex_heap 1000 の 240 ティックの最後のハッシュが前後で同じ(438a03887671a542)・2 回の実行で一致
- [x] CPU の参照と比べる試験(gpu_physics_*・physics_* の CPU)が通る
- [x] 前の形(総当たり・全部の物の Dispatch + 述語)も試験に残す(gpu_physics_pile_before_t1627・gpu_physics_convex_heap_before_t1627)
- [x] release のビルドの警告 0

## 結果(RTX 3070 Ti。`job.py run -Preset release -Exe gpu_physics_test -- --scene convex_heap --count 1000 --profile`。1 ティックあたりのタイムスタンプの和)
| 形 | 合計 | 広域の選別 | 色ごとの解 |
|---|---|---|---|
| 前(main df526d22) | 11.31 ms | BroadphaseGraph 3.04 | SolveColor 6.74(176 回) |
| ① 格子 1 版(格子の 1 辺 = 半径から決めた 2 の冪) | 9.51 | BroadphaseGraph 1.37 | 6.58 |
| ① 格子 2 版(1 辺 = 動く物の箱の幅の最大 × 2・32bit の箱で先に弾く) | 8.67(広域を Compute) | Broadphase 0.57 + Narrowphase 0.13 | 6.54 |
| ① + ②(候補集めは Compute の Broadphase〔16 スレッドのグループ〕・グラフは枠から起動だけ) | **7.71** | Broadphase 0.41 + BroadphaseGraph 0.05 + 格子 5 パス 0.02 | **SolveColorList 5.69**(176 回 = 実の Dispatch 44 回 × 約 130 µs) |
| 同じビルドで ② だけ外す(--solver compute) | 8.70 | 0.41 + 0.05 | SolveColor 6.68 |

- **① は見込みどおり**(広域の選別 3.04 → 0.47 ms)。**② は見込み(2〜3 ms)に届かない**(6.7 → 5.7 ms)。
  色の違う物のグループ(入ってすぐ帰る)の費用は 1 色 1 回 約 15 µs だけで、残りは色の物を解く仕事そのもの(1 色 = 約 250 物で約 130 µs)。
  T-1592 の「仕事のある物は 1/4 だから空のグループをやめれば縮む」という見込みは、空のグループが安いので外れた。
- 4 ms に届かない残り: SolveColorList 5.69・そのほか 1.55(UpdateDuals 0.34・ConvexNarrowphase 0.31・PeelRound 0.28・BuildManifolds 0.12・ConvexRecollide 0.13・Recollide 0.08 ほか)。
  → T-1628(色ごとの解の 1 色 130 µs の中身を測って縮める。研究)・T-1629(解き以外の 1.5 ms)。

## 決めたこと(ADR-0635)
- 広域の選別の候補は一様な格子のハッシュから集める(既定。GpuPhysicsOptions::broadphaseGrid・試験の口 --broadphase-pairs grid|all)。
  候補の判定は総当たりと同じ関数(IsCandidatePair)・番号の昇順に入れるので、枠の中身とあふれの印は総当たりと同じ(結果がビットで同じ)。
- 候補集めは Work Graph のノードから外し、Compute の Broadphase(16 スレッドのグループ)で集める。グラフは枠を読んで接触の幾何を起動するだけ。
  理由: 格子の関数をノードに入れると、ドライバのキャッシュに無い時のグラフのプログラムの作成が 23〜25 秒になった(外すと 12 秒。キャッシュにある時は 0.1 秒で前と同じ)。
  Compute の 64 スレッドのグループより 16 の方が速い(0.57 → 0.41 ms。物 1000 のスレッドを多くの SM に散らす)。
- 色ごとの解の既定を GpuPhysicsSolver::ComputeList(色ごとの物の一覧〔FinishColoring が作る。Work Graph の解きと同じ一覧〕を、その色の物の数の ExecuteIndirect で)にする。
  空の色は 0 グループになるので述語は要らない。前の Compute(全部の物の Dispatch + 述語)・Graph は口として残す。

- 小さめの場面も遅くならない: れんが 300 の壁(120 ティック)は同じビルドの前の形 3.51 → 2.80 ms(同じハッシュ)。

## メモ
- dxil_alloca_check の上限に physics_solve_color_list 11 を足した(中身は SolveColor と同じ SolveBodyInGroup で、SolveColor の上限も 11)。格子の 6 パスは 0。
- 格子の置き場は g_candidates(u3)の枠の後ろ(ルート署名が 63/64 語なのでバッファを足さない)。物 1000 で約 4.6 万語(184 KB)増える。
- 格子と箱は 32bit の粗い単位(2^-12 m。位置 >> 8)で持つ(64bit の引き算の後に同じ値を比べる形を避ける。CLAUDE.md §4)。±500 km を超える世界は粗い単位があふれる(今の世界は十分小さい。広い世界にする時に見直す)。
- 格子の 1 辺 = この小刻みの動く物の箱の半分の幅(外接球の半径 + 余裕の半分 + 速さ × 小刻み)の最大 × 2 を、[半径の最大 × 2, その 4 倍] に収める。
  速すぎる物・大きい動かない物(1 軸で 3 格子以上にかかる)は「大きい物」の一覧へ。持ち主なら総当たり、相手なら一覧を全部見る(どちらも正しい。速い物が多いと総当たりに近づく)。
- 2 の冪の格子(1 版)は、落ちる物の速さで箱が 1 辺を超えて多くの物が「大きい物」になり 1.37 ms 止まりだった。
- T-1602(GPU の固定の数のあふれ)は触っていない。格子は物 × 8 の入口を持つのであふれない。
- ジョイントの強さの式・登録(wt4 の T-1621)には触っていない。gpu_physics.cpp の Pass の並び・RecordSubstep・RecordIterations を変えたので、マージで重なるならそこ。

## 作業ログ
- 2026-12-12 wt3: 前を測り(11.31 ms・同じ日)、--solver graph(色ごとの一覧の Work Graph)で空のグループの費用が小さいことを先に確かめた(--dispatch-colors 4 で 1 回 142 µs vs Compute 153 µs)。
  ① 格子(2 版)→ ② ComputeList → 候補集めを Compute へ移す、の順に入れ、毎回ハッシュ 438a03887671a542 が同じことを見た。7.71 ms。
  試験(release): gpu_physics_* 26 本・gpu_probe_physics 4 本(warp・compute・gravity_swap)・physics_* の CPU 12 本・dxil_alloca_check が合格。
