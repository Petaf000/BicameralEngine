# T-1645 T-1640 の段 a-1: 気体の柔らかい圧の式の芯を整数で共通の .hlsli に(CPU の参照・GPU の確かめつき)

- Status: Done(2026-12-12 wt2・ブランチ t-1645-gpuworld-gas-flow。マージ待ち。GpuWorld の刻みへの差し込みは T-1646)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(2 時間)
- マイルストーン: R-13a の関門(D-750 = 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)/ 列 C(C-3 の後)
- 設計: docs/design/25-reset/design-cells.md §1.1・§3・§7 / 決定: D-714(空気の圧は柔らかい形)・D-709(同じ機械で同じ結果・CPU は許容誤差つきの参照)・D-755(端末をまたいで法則が同じなら float でも int でもよい)/ ADR-0642(この票)
- 親: T-1640(気体と液体の流れを GpuWorld の刻みに)

## 目的
試作 C-2b(shaders/bench/soft_pressure.hlsl・浮動小数点)の柔らかい圧の式を、置き場に依らない「1 面・1 セル」の式の芯として
シミュのコード(shaders/common)に整数で置き、CPU と GPU(RTX・WARP)で同じ値になることと、試作の式と許容誤差の内であることを確かめる。

## 段 a を読んで分かったこと(司令塔へ・ADR-0642 の背景)
- GpuWorld の世界の真実は多重解像度の木(RxCell・64bit µmol・一様なブロックと頁・2^-64 の端数)。試作の気体が回るのは 48 B のページ(面 A〜E)の bench だけで、GpuWorld の cellPages は見出しと疎なフィールドの器だけ(面 A〜E の密な置き場は無い)。
- 木の上で物質を GPU で運ぶ当てる段の口(GpuConductionWorld の AddPacket)は無い(CPU の multires_gas・仮の世界だけ)。
- → **気体を GpuWorld の刻みに差すには、土台の共通部分(世界の真実の置き場・面の登録・当てる段)の決めが先**。作業役は足さず印を付けた(下の「土台に足りないもの」)。止めずに、置き場に依らない式の芯を入れた。

## 完了条件
- [x] `shaders/common/soft_air.hlsli`(整数・HLSL と C++。② 面の速さ・③ Courant と面を通る量と上限・④ p' と q と Δp'・温度の混ぜ・係数を世界の値から整数で作る SaMakeParams)
- [x] `tests/soft_air_test.cpp`(ctest soft_air): 係数・静かな列が 600 小刻みでビット単位で 0・気体の量の和が毎小刻み同じ・試作の式(double)と 1 秒の圧の波で許容誤差の内・浮力で上向き
- [x] `shaders/bench/soft_air_check.hlsl(.hlsli)`・`tests/gpu_soft_air_test.cpp`(ctest gpu_soft_air・gpu_soft_air_warp): 16384 件 × 8 語が CPU とビット単位で同じ
- [x] release のビルド(警告 0)・float_check 系・dxil_alloca_check

## 土台に足りないもの(司令塔へ。作業役は足していない)
- (A) 世界の真実の置き場: 木の RxCell のまま気体を運ぶ(木の上の GPU の包みの当てる段〔AddPacket〕+ 面の速さ・p'・q・Δp' の登録の欄)か、GpuWorld のセルを 48 B のページへ移すか(design-cells §1.3)。おすすめ: ページへ移すのを先に決める(気体だけ木に載せると作り直し)。
- (B) 面 D・面 C の並び: 芯は int32 で計算。面 D(f16 × 4 = 8 B)に入れるなら整数 → f16 のビットに詰める共通の道具(f16_pack.hlsli の隣)が要る。おすすめ f16 に詰める(48 B を保つ)。T-1519 の「面 C の余りの食い違い」(気体の Δp' と液体の P の暖めた始まり)と一緒に面の登録で決める。

## 判断待ち
- 【エンジン】の問い: 無し(作り手から見た違いが無い = 置き場と単位だけ)。単位(Q20 の m/s・Q10 の m²/s²)は仮(ADR-0642 Proposed)。
- ゲームの中身へ: 無し。

## 作業ログ
- 2026-12-12 wt2: T-1640 を読み、段 a を 3 つに分けた(この票 = 式の芯 / T-1646 = GpuWorld の刻みへ差す / T-1647 = 液体のページの表〔T-1640 の元の段 a〕)。
  GpuWorld の真実(木)と試作の置き場(48 B のページ)が違い、木の GPU の包みの当てる段も無いことを見つけ ADR-0642 に書いた。式の芯を整数で書き、CPU の試験と GPU の確かめを足した。
