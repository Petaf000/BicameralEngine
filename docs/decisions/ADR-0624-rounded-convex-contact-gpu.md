# ADR-0624 丸めた凸の当たりの GPU は「凸の組 1 つ = 1 グループ」の別のパスで、DXIL の float はそのパスの入口だけに許す

- Status: Accepted(2026-12-05 ユーザー = D-756〔Q236 A: 入口 sim/physics_convex.hlsl は DXIL の検査だけ外し、ソースの検査は続ける〕。元は 2026-12-05 wt4 の作業役 T-1591 = T-1555 の本 4b ②)
- 日付: 2026-12-05
- 決めた人: Claude(wt4 の作業役。T-1591)
- 親: D-748(割れた欠片の当たりは丸めた凸・転がりの抵抗は丸めた凸の接触だけ)・D-749(当たりの式だけ浮動小数点を許す = 液体の圧の解きと同じ扱い)・
  D-709(CPU と GPU は許容誤差・同じ機械で同じ結果)・ADR-0620(丸めた凸の当たりの CPU の手本・式は 1 ファイル)/ 票: T-1591

## 背景
ADR-0620 で CPU の手本に入れた丸めた凸の当たり(`shaders/common/physics_convex_contact.hlsli`)を、GPU の物の物理(GpuPhysics)に入れる。
試作(tools/physics_lab/convex_contact_gpu.hlsl。T-1546)は凸の組 1 つを 1 ウェーブ 32 スレッドで解き、12000 組 0.39〜0.47 ms だった。
GPU の物理の今のパス(physics_step.hlsl の Narrowphase・Recollide ほか)は 1 スレッド = 1 枠で、DXIL の float の検査(dxil_float_check)を受けている。

## 決定(案)
1. **別のパス 2 つ**(`shaders/sim/physics_convex.hlsl` の ConvexNarrowphase・ConvexRecollide)。凸の組 1 つ = 1 グループ 32 スレッド
   (ウェーブの組み込み関数は使わず groupshared で選ぶ = ウェーブの大きさに依らない)。凸の物がある場面だけ投げる。
   - 広域の選別の後に ConvexNarrowphase が、丸めた凸の組の枠だけ当たりを `g_geometry`(u10)へ。Narrowphase / BuildManifolds の CollideGeometry は
     丸めた凸の組ならそれを読む(箱どうしは前の箱の式のまま = 箱だけの場面のハッシュは変わらない)。
   - 探し直し(Recollide)の前に ConvexRecollide が同じ推定の姿勢・同じ条件(PxShouldRecollide)で g_geometry へ。RecollideSlot が足す。
   - Work Graph の広域の選別(既定)の時も、グラフの後・BuildManifolds の前に ConvexNarrowphase を Compute で投げる(グラフの NarrowphaseNode が凸の組に書いた物は上書き)。
2. **式は 1 ファイルのまま**: グループの版 `PxCollideConvexInGroup` を physics_convex_contact.hlsli の HLSL だけの節に置いた。置く・面の問い・辺の問いをスレッドで分け、
   選ぶ所(一番大きい離れ・同じなら番号の小さい方)は 1 スレッドの版と同じ。切り抜き・4 点に減らす・整数へはスレッド 0 が groupshared の上で(局所の配列を作らない = alloca 0)。
   計算の順は 1 スレッドの版と同じ。HLSL は構造体に ?: が使えないので向きの選びは PxCvSelect(成分ごと)にした(CPU も同じ関数 = 結果は同じ)。
3. **池は t3 の ByteAddressBuffer 1 つ**(見出し + 物ごとの凸包の番号・凸包・頂点・面・辺・輪)。ルート署名は 61 → 63 / 64 語(器を 5 つ並べると 71 語で入らない)。
   既定のヒープへ写す(毎パス読む表。T-0374)。箱の物の凸包の番号は CPU の PhysicsWorld と同じ(`AttachConvexHulls` を共有)。
4. **DXIL の float の例外は「入口のファイル単位」の別の一覧 `BICAMERAL_FLOAT_DXIL_ALLOWED`(今は sim/physics_convex.hlsl だけ)。**
   このファイルのソースの検査は続ける(float は書けない。DXIL の float は ② の式のファイルから来る)。物の解きのパス(physics_step.hlsl・physics_graph.hlsl)の DXIL は今のまま検査する。
5. **GPU = CPU は許容誤差**(D-709): gpu_physics_test の丸めた凸の場面は、区間の終わりの接触の数の差の和 / CPU の接触の数の和 < 1 %・物の位置の差の最大 < 5 mm(既定)。
   同じ機械の 2 回はビット一致。

## 作り手から見た違い
- 場面の `convexShapes` + 物の `convex` が GPU の物理でも動く(前は GpuPhysics の作成が断った)。
- GPU と CPU の結果はビットでは揃わない(丸めた凸の組がある場面だけ)。箱だけの場面は前と同じハッシュ。
- 転がりの抵抗の試験は丸めた凸の山(gpu_physics_convex_pile_rolling)に替えた(箱の山には転がりの行が付かない。D-748)。

## 退けた案
- Narrowphase(1 スレッド = 1 枠)の中で 1 スレッドの版 PxCollideConvex を呼ぶ: 候補 64 個・切り抜きの 2 枚を局所に持つので alloca になり、
  物の解きと同じ .cso の DXIL に float が入る(例外が物の解き全体へ広がる)。辺の問い(最大 90 × 90)が 1 スレッドで遅い。
- ウェーブの組み込み関数(WaveActiveMax など)で選ぶ: ウェーブの大きさが 32 でない GPU・WARP で形が変わる。groupshared の 32 件を全部のスレッドが同じ順に見る方が単純で、費用の差は小さい。
- 器を 5 つ(g_convexHulls ほか)のルートの SRV で: ルート署名が 71 語で 64 を超える。記述子のテーブルは物理のルート署名の作り(gpu::RootSignatureLayout)を変える。

## 仮(ユーザー未確認)
- DXIL の float の例外を、式のファイル(②)を呼ぶだけの入口 `sim/physics_convex.hlsl` に広げたこと(CLAUDE.md §4 の一覧の ② の範囲の読み方。ソースは今のまま検査)。
- 許容誤差の値(接触の数の差 1 % 未満は T-1591 の完了条件・位置の差 5 mm はこの票で置いた)。

## 追記(2026-12-12 本体 41 回目・2026-12-05 ユーザーの答え)
- D-756(Q236 A): BICAMERAL_FLOAT_DXIL_ALLOWED(DXIL の検査だけ外す入口。今は sim/physics_convex.hlsl だけ)で確定。入口のソースの float 検査は続ける。CLAUDE.md §4 の例外 ② と 04 §4 を直した。
- D-755(法則が同じ・float でも int でもよい)により、今後この一覧に足す時はユーザーに聞かず、物差しを満たすことを試験(T-1620 の RTX と WARP の比べ)で示して ADR に書く。
