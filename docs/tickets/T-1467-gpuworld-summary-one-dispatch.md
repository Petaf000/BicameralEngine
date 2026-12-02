# T-1467 GpuWorld のティックの summary を 1 回の起動にまとめ、費用を測り直す(付け替えの列 R-6b の続き)

- Status: Todo
- 種類: 工学(測りを含む)
- PC: 必須
- 見積もり: チャット 1 回分の半分(未確認)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3(R-6b)/ 決定: ADR-0568 / 前: T-1435

## 目的(1〜2 行)
T-1435 の summary の段(保存量の台帳の pass + 状態の区画 7 つの hash = 起動 8 回)は 8³ の箱で 65〜120 µs/ティックと出たが、
台帳の pass だけで 11 µs・同じ実行の 1 回目と 2 回目で 1.6 倍違い、1 スレッドの語の数・バリアの有無で縮まなかった(docs/perf.md 2026-12-02)。
起動の固定費か GPU のクロックの下がりかを切り分け、必要なら 1 回の起動にまとめる。

## 完了条件(チェックできる形で)
- [ ] GPU のクロックを固定して(SetStablePowerState か負荷を足して)8³・16³・32³ の箱で summary の段の時間を測り、起動の数 1・8 と比べる(docs/perf.md)
- [ ] 固定費が主なら 1 回の起動にまとめる: multires のルート署名に結んである g_blocks・g_cells・g_fractions・g_counters・g_treeWords・g_freeFractions・g_ledger を
      区画の表(u5。区画ごとに 読む置き場・最初の要素・数・区画の中の番号・summary の語・グループの始め)で読む。MrBlock・MrFraction は要素ごとの混ぜ方
      (common/gpu_world.hlsli に FX_FN を足し、CPU の SummarizeGpuWorldNest も同じ関数)。区画の hash の値は変わってよい(試験は読み戻した木の summary と比べる)
- [ ] gpu_world・gpu_world_reference が通る

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)

## 判断待ち(作り手から見た違い)
- なし(作り手から見た違いは費用だけ)
