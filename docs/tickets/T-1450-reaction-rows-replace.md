# T-1450 反応の表を新しい行の形へ置き換える(計画)

- Status: Todo(T-1449 の試作の後。C-3 の本物の段と同じ時に)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 3〜4 回分(段に分けて 2 時間ずつ)
- マイルストーン: 列 C(docs/design/25-requirements-reset.md §9)
- 設計: docs/design/25-reset/design-cells.md §4 / 決定: ADR-0562 / 前: T-1449(C-4)

## 目的(1〜2 行)
試作(shaders/bench/cell_rows.hlsli・tests/cell_rows_table.h)の行の形・取り合い・溢れの箱・網羅の検査を本物の道(パッケージ → ベイク → GPU の ④)へ移し、
今の reaction_table(Arrhenius・釣り合い・RxCell 64bit・溢れの世界)を止める。

## 段(順に)
1. **共通コードへ移す**: cell_rows.hlsli を shaders/common へ(整数だけ = float_check に通る。名前の `half` も無い)。CrTableView を GPU の表の器(今の ReactionTableView の場所)に。
2. **パッケージの書き方**(Luau の型 bicameral.d.luau・script/reaction_table_loader): 行(条件・a・b・熱・出る物・帳簿)、物質の見え方と押す物質の印(T-1451)。
   今の書き方(Arrhenius・balance・orders)は読み手が誤りにする(標準パッケージ real_reactions は値を作り手と書き直す。値は作り手の仕事)。
3. **ベイク**: tests/cell_rows_table.h の Bake と検査を engine/src/sim へ(誤りでベイクを止める・注意はパネルとログ)。エディタの反応表のパネル(reaction_table_panel)の欄を替える。
4. **段**: C-3 の ④(当てる段)の終わりで CrStepCell。溢れの箱は ② ③ ④ に(箱は疎な欄 SF_FLAG_TICK_ONLY)。帳簿は液体・押す物質の列(D-709)へ。
5. **止める**: RxRule・速度の表・釣り合い・相の層・溢れの世界(RxWideCell)・sim/reaction_slope の坂の検査(D-703 で持たない量なら)。試験の付け替え(reaction_* の試験 約 15 本)。

## 気を付けること
- 帳簿の口は 1 セル 4 物質(超える行は待つ)。燃えるセルで 3 物質が消えるので 2 では毎刻み 1 行待った(T-1449)。
- 反応しないセルの費用の大半は読み書き(0.14 ns の上の 0.27 ns は空の枠の回しと数え)。本物の ④ では読み書きは液体・気体と分け合う。
- 今のパッケージの写し(T-1449 の cell_rows_test)は誤り 10・注意 6(見え方の欄が無い 9・触媒 + 酸素の不足の行が書けない 1)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt3): T-1449 で起票。
