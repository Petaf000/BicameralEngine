# T-1423 前からの落ち 2 つの切り分け(window_play_record が debug で終わらない・再生の GPU assert)

- Status: Done(切り分けと小さい直し。wt2 2026-12-01。ブランチ t-1422-r3)/ 残り(仮の世界の値のあふれ)は直さない(下)
- 種類: 工学(切り分け)
- PC: 必須
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)の確かめの道具
- 前: T-1406(見つけた)・T-1422(R-3 と並べて)

## 目的(1〜2 行)
付け替えの列(R-2〜R-5)の確かめに使う窓の試験で、前から出ている落ち 2 つの原因を見立て、直せる所は直す。

## 完了条件
- [x] ① window_play_record(debug)が「--auto-play: 通らなかった(終わらなかった)」で落ちる原因と、いつからかの見当
- [x] ② replay 系の再生で出る GPU assert(「fixed.hlsli:161・493」)の原因の見当
- [x] 直せる所を直す(①: --frames。②: assert の場所の表示)

## 見立て
### ① window_play_record が終わらない = debug の速さ(コードの誤りではない)
- 同じ起動(`--world sample --editor --auto-play --frames 1200`)を debug で流すと、GPU 約 220 ms/投入・世界 1.3 刻み/秒・7 fps。
  1200 フレームで 214 刻みまでしか進まず、手順の 3 回のプレイ(100 + 60 + 110 刻み ≒ 270 刻み)が終わらない。操作の刻みとログは正しい(T-1406 の見立てと同じ)。
- `--frames 2400` なら debug で 271 秒で「--auto-play: …。OK」(記録のハッシュ 110 個)。--frames は上限で、--auto-play が終わればそこで閉じるので release の時間は変わらない。
- いつから(見当・未確認): T-0724(2026-10-19)の時点では window_play_* が通っていた。その後、仮の世界の GPU の刻みに熱の放射の段を載せていつも流す(T-1154・T-1164。2026-10-26・D-670)などで 1 刻みが重くなった(この試験の最後の刻みは 1 刻み 1044 ms)。commit を絞る bisect はビルドが重いのでしていない。
- **直した**: tests/CMakeLists.txt の window_play_record を `--frames 2400`(window_play_table_record と同じ)。
  window_regions_play_record(⑤ の場面・--frames 1200)も同じ形で落ちうる(見ていない)。

### ② 再生の GPU assert = 仮の世界の値のあふれ(前から・ハッシュは一致)。表示のファイル名が誤っていた
- 「fixed.hlsli:NNN」の **ファイル名が誤り**: FX_ASSERT の書式(debug_formats.hlsli の FxAssert)は場所を "fixed.hlsli" に決め打ちし、行は FX_ASSERT を書いたファイルの `__LINE__`。
  fixed.hlsli の 493 行は assert ではなく、実は **reaction.hlsli:493 `FX_ASSERT(thermal.heat >= 0)`(熱が負)**。ほかの行の見立て:
  fixed.hlsli:161(128bit の右ずらしで上位があふれる)・reaction.hlsli:506(温度が上限を超える)・reaction.hlsli:439(64bit の積のあふれ)・gas_flow.hlsli:179(気体の運動量の上限)・:199(気体の温度が 32bit を超える)・:225(セルの気体の量の上限)。
  液体の段の `probe_liquid_tick/LiquidApply:500`(成分が 9 個でセルを変えない)と `probe_liquid_tick:169` も出る。
- 出る所(新しいビルドで main の再生ファイルを再生): window_place 48 + 液体 220・place_tick0 48 + 液体 130・hot_reload と hot_reload_game は合わせて約 1600 件(熱が負・温度・気体のあふれ)。mixer・rebuild・play_table は 0。
  サンプルの世界で燃やす・置く場面の、仮の世界の熱・気体・液体の段の値があふれる。シェーダーとハッシュは R-2・R-3 で変えていないので前から(T-1406 の見立てどおり)。
  合わせて、window_play の debug の流れでは状態の要約のエネルギーが −1.5×10^13 mJ(負)になっていた = 熱が負の assert と同じ根の見込み(未確認)。
- **直した**: FX_ASSERT の場所の表示を "FX_ASSERT" に(行は書いたファイルの行と書式に書いた)。シェーダーの中身は変わらない(書式の文字列は CPU だけが持つ)。
- **直さない**: 値のあふれそのもの。仮の世界の熱・気体・液体の段は止める側か R-13b で消える側(D-724・D-726・design-rehome §3.1: gas・liquid の GPU の仮の世界の試験は消す)で、
  直すのは数値の研究(見直し待ち)になる。新しい世界(GpuWorld)の段で同じ assert が出たら、その時に根を見る。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): T-1422 と並べて切り分け。① は debug の 1200 フレームが足りないだけ(2400 で通る・271 s)→ --frames を 2400 に。
  ② は FX_ASSERT の表示のファイル名の誤り(493 は reaction.hlsli の「熱が負」)を直し、値のあふれは仮の世界の段のもので直さない(上)。

## 判断待ち(作り手から見た違い)
- なし。
