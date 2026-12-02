# ADR-0568 GpuWorld のティックの summary は状態の区画ごとの hash から・保存量の台帳の欄・イベントは当てる段が書く

- Status: Accepted(2026-12-02 wt6 の作業役。D-726 の付け替えの列 R-6b。細部は Claude の一旦の決定)
- 日付: 2026-12-02
- 決めた人: Claude(wt6 の作業役。design-rehome §2.3・§3 の R-6b をそのまま実装)
- 親: D-709・D-726・ADR-0557(骨組み)・ADR-0561(コマンドのリング)・ADR-0329(状態の区画の一覧 VisitNestState)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3 / 票: T-1435・T-1467

## 背景
ADR-0557 の summary は「本物のブロックのセルを混ぜた値の和」で、CPU の状態の区画の一覧(VisitNestState。hash・保存点・写しが回る一覧)と別の作りだった。
design-rehome §2.3 は「保存点・写し・GPU の hash はこの一覧から GPU のバッファの一覧を作る」。また D-709 の保存量の台帳(液体・押す物質・体のエネルギー)と、
場所のある GPU のイベント(置いた・つついた)がインターフェースに無かった。

## 決定
1. **state hash = 区画ごとの hash を一覧の順に混ぜたもの**。区画は VisitNestState のうち hash に入るもの(今は blocks・cells・fractions・free_blocks・
   free_fractions・ledger・counters)。区画の GPU の置き場は `GpuMultires::StateRegionSpans(name)`(1〜2 個。free_blocks は u6 の 2 か所)。
   GpuWorld は作る時に CPU の初めの木の区画の大きさと突き合わせ、合わない・GPU が同じ並びで持たない区画(溢れ・登録した欄)があれば作らない。
2. **区画の hash = 語(cells はセル)ごとの混ぜた値の 32bit の和を 2 本**(足す順に依らない = 同じ機械で同じ値)。セルは物質の枠の数の分だけ混ぜる
   (空きの枠の残りを読まない = 読み戻して CPU の木に入れても同じ値)。混ぜ方は common/gpu_world.hlsli の FX_FN で CPU の `SummarizeGpuWorldNest` と共有。
   区画どうしを混ぜるのは CPU(ReadFrame。FxHashCombine)。CPU の HashWholeNest とは値が違う(順に混ぜる hash は GPU で並べられない)。
3. **保存量の台帳の欄**: WorldTickSummary に liquidAmount(表の相が Liquid の物質の µmol の和)・pushedAmount・bodyEnergy(既定 0)。
   GpuWorld は液体を埋める(液体の印は作る時の表から。相の変わる表への差し替えは断る)。押す物質の印と体は世界に無いので 0。仮の世界は全部 0。
4. **イベント**: 当てる段(ApplyWorldCommands)のスレッド 0 が、当てられるコマンドごとにフレームの枠のリスト(256 件。超えた分は数だけ)へ書く。
   置く → PlaceApplied・温度を決める → PokeApplied。場所は形の真ん中のセルの中心(世界の mm)・detail = コマンドの sequence。CPU のイベント(CommandLate)と
   合わせて (ティック, 種類, 場所) の順に並べる。
5. **summary の段は wave の中で先に整数の和**(64bit は下位を 16bit の 2 つに分けて桁上がりを失わない)。区画の起動の間にバリアを置かない
   (`GpuMultires::RecordExternalDispatches`)。

## 作り手から見た違い
- 再生ファイル・写しの答え合わせが使う state hash が、保存点・写しと同じ区画の一覧から出る(区画を足せば hash も保存点も付いて行く)。
- 窓・ログは置いた・つついた場所を mm で受け取れる。液体の合計がティックごとに読める(保存の検査に使える)。

## 退けた案
- 区画を CPU と同じく順に混ぜる hash を GPU で: 並べられない(1 スレッドで全部読む)。
- 区画の生の語をそのまま混ぜる(セルも): 空きの物質の枠の残りが読み戻しで変わりうる = CPU の参照と一致しない。
- イベントを原子的な足し算で多くのスレッドが書く: 並びが分け方で変わる。

## 結果
- gpu_world_reference: 区画 7 つの GPU の summary と、読み戻した木を同じ関数で要約した値がビット単位で同じ・台帳の量が CPU の参照と許容の内。
- 費用は docs/perf.md(8³ の箱で release 16 µs/ティック・debug 65〜120 µs。広い世界での伸びと 1 回の起動にまとめるのは T-1467)。
