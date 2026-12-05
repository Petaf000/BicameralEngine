# T-1591 丸めた凸の当たりを GPU に(T-1555 の本 4b ②)(工学)

- Status: Done(2026-12-05 wt4・t-1591-rounded-convex-gpu。DXIL の float の例外の範囲は仮 = ユーザー未確認。ADR-0624 Proposed)
- 種類: 工学 / PC: 必須(GPU)/ 見積もり: 1〜2 本(1 本 2 時間)
- 親: T-1586・T-1555 / 決定: D-748(割れた欠片の当たりは丸めた凸・転がりの抵抗は丸めた凸の接触だけ)・D-749(当たりの式だけ float)・D-746(物の物理の 1 ティックの目安 4 ms)/ ADR-0620

## 目的
CPU の手本(T-1586 ①)の丸めた凸の当たりを GPU の物の物理(shaders/sim/physics_*)に入れる。今の GpuPhysics は凸の物の場面を断っている。

## 完了条件
- [x] 凸の組 1 つ = 1 グループ 32 スレッド(試作の形。ウェーブの組み込み関数でなく groupshared で選ぶ)。式は physics_convex_contact.hlsli の GPU の節 PxCollideConvexInGroup(池は PX_CV_* のマクロを t3 の ByteAddressBuffer 1 つから読む形に)
- [x] float は当たりのパス(sim/physics_convex.hlsl の 2 入口)の DXIL だけ。物の解きのシェーダー(physics_step.hlsl・physics_graph.hlsl)の DXIL は今のまま検査して通る。**例外の範囲は仮(下の判断待ち)**
- [x] GPU = CPU は許容誤差つき: 当たりの有無 = convex_contacts で組のある対 363 / 363・違う対 0(0 %)/ 軌跡 = convex_drop 位置の差 0 mm・convex_heap(64 個 4 s)接触の数の差 0.027 %・位置の差 0.36 mm。同じ機械で 2 回一致。箱だけの場面は前と同じハッシュ(gpu_physics_stack・pile・stack_alternative・bridge_break・gpu_probe_physics)
- [x] 1 ティックの費用を docs/perf.md に(1000 個・接触の点 5623 で凸のパス 0.44 ms = 合計 11.3 ms の 3.9 %)
- [x] gpu_physics_pile_rolling → gpu_physics_convex_pile_rolling(箱の山の箱を丸めた直方体に。軌跡は分かれていくので差は出すだけ・2 回の一致と overflow を見る)
- [x] release で警告 0・dxil_alloca_check(新しい 2 パスは alloca 0・narrowphase / recollide は 62 のまま)・archmap --check

## 結果(2026-12-05 wt4。置き方は ADR-0624〔丸めた凸の当たりの GPU は別のパス・DXIL の float はその入口だけ〕)
- パス: 広域の選別の後に ConvexNarrowphase(丸めた凸の組の枠だけ g_geometry へ)→ Narrowphase / BuildManifolds の CollideGeometry が読む。
  探し直しの前に ConvexRecollide(同じ推定の姿勢・PxShouldRecollide)→ RecollideSlot が足す。凸の物が無い場面は投げない(箱だけの場面は前と同じ)。
- 池: t3 の ByteAddressBuffer 1 つ(見出し + 物ごとの凸包の番号・凸包・頂点・面・辺・輪)。ルート署名 61 → 63 / 64 語。既定のヒープへ 1 回写す。
  凸包の番号付けを `AttachConvexHulls`(physics_world)に出して CPU と GPU で共有。
- HLSL でこのファイルを初めてコンパイルした: 構造体に ?: が使えないので PxCvSelect(成分ごと)にした・局所の変数名 length を magnitude に(CPU も同じ式 = 結果は同じ)。
- 試験: gpu_physics_test の新しい場面 convex_contacts(当たりの有無)・convex_drop・convex_heap(--count)・convex_pile(箱の山の丸めた版)と、許容誤差の比べ(D-709)。
- 気づき(直していない): convex_pile(転がりの抵抗 0.1・900 ティック)の GPU の食い込みの最大 15.2 mm(箱の pile は 1.0 mm)。現れる箱が落ちてくる所の一瞬か、
  丸めた直方体の面の接触の質か未確認(T-1592 の 7 場面の比べで見る)。1000 個の山は 1 ティック 11.3 ms で、SolveColor 6.8 ms・BroadphaseGraph 3.0 ms が大きい(凸の当たりではない)。

## 判断待ち(仮で進めたもの)
- **【エンジン】DXIL の float の例外の範囲**: CLAUDE.md §4 の ② は「物の当たりの式のファイル」を例外にしている。GPU ではその式を呼ぶ入口のシェーダー(sim/physics_convex.hlsl)の
  DXIL にも float が入るので、入口のファイル単位の別の一覧 `BICAMERAL_FLOAT_DXIL_ALLOWED` を作り、このファイルだけを入れた(ソースの検査は続ける)。
  作り手から見た違い: (a 仮・おすすめ)物の当たりの 2 パスの DXIL だけ float を許す = 物の解きのパスの DXIL には float が入らないことを今まで通りビルドが守る /
  (b)入口も式のファイルと同じ一覧(BICAMERAL_FLOAT_ALLOWED)に入れる = 入口のソースにも float が書けるようになる(広い)/
  (c)許さない = GPU の丸めた凸の当たりは整数で書き直し(T-1546 の換算で 3〜5 倍の費用)。CLAUDE.md §4 の ② の文に「入口 sim/physics_convex.hlsl の DXIL」を足すのはマージの時に司令塔。
- 許容誤差の値: 接触の数の差 1 % 未満(完了条件)・位置の差 5 mm(この票で置いた。軌跡が分かれていく山の場面は出すだけ)。

## 作業ログ
- 2026-12-04(wt4): 起票。
- 2026-12-05(wt4・t-1591-rounded-convex-gpu): GPU のパス 2 つ・池・試験 5 本。ADR-0624。gpu_physics_convex_*・箱の場面の ctest が通った。
- 2026-12-05(wt4): rebase main(18ae18a4)の後に release 警告 0 で、dxil_alloca_check・float_check_*・physics_*(physics_lab_impact* を含む 26 本)・
  gpu_physics_convex_*(5 本)・gpu_physics_(mass_ratio|stack|pile|stack_warp|stack_alternative|bridge_break)・gpu_probe_physics が通った。
  WARP でも convex_contacts が 363 / 363・違う対 0(`run -Exe gpu_physics_test -- --warp --scene convex_contacts --gravity 0`)。
