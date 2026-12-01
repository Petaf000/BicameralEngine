# T-1442 筆・カーソルの表示・自動の確認の置き方を世界の長さに(付け替えの列 R-4b の残り)

- Status: Open(2026-12-01。T-1440 で R-4a と、筆とつつきが出すコマンドを世界の長さにする所までは済んだ)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分の半分(未確認)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(入力 → コマンド・筆で置く・窓の自動の確認の行)・§3(R-4b)/ 決定: D-726・ADR-0547・ADR-0559 / 前: T-1440

## 目的(1〜2 行)
筆(brush_panel・brush_preview)と自動の確認(MakeAutoPlayStrokes・--auto-place の AUTO_STROKES)が仮の世界の型(`sim::ProbePlaceShape`・`PROBE_PLACE_*`・`PROBE_VIEW_Z`)を使わない。
筆の形は `sim::WorldPlace`(mm)で持ち、見る体積のセルはピックとドラッグの間隔だけに使う。

## 完了条件(チェックできる形で)
- [ ] editor/brush_panel: `ProbePlaceShape` → `WorldPlace`(パネルの大きさの入力はセルの数のまま・見る体積のセルの大きさを掛けて mm に)。上限は口の値(当てる側が断る値)。`MakeShape`・`PlaceCommand` を一つに
- [ ] editor/brush_preview・frame_loop の MakeBrushPreview: 今は `sim::MakePlaceCommand(0, 0, PreviewShape(cell), {})` の古い語を読む → `WorldPlace` と見る体積から描く
- [ ] frame_loop の MakeAutoPlayStrokes・brush_panel の AUTO_STROKES を世界の mm で書く(試験の場所が変わらないこと)
- [ ] `static_assert(lab::LAB_MAX_FILL_SPECIES == sim::PROBE_PLACE_MAX_SPECIES)` → `WORLD_PLACE_MAX_SPECIES`
- [ ] QueuePushes の `PROBE_PHYSICS_CELL_SHIFT`(光線 → 物理の座標)を見る体積のセルの大きさから
- [ ] **合格: brush_*・surface_pick の CPU の試験・window_place_* / window_play_* を新しいビルドで記録し直して record/play が一致・main の記録と共通の刻みのハッシュが同じ**(T-1440 の作業ログのやり方)

## 引き継ぎ(T-1440 の作業役から)
- 確かめ方: 再生ファイルを読む小さな Python(save/replay_file.h の形: 見出し 64 B → 初期状態の差分 → コマンド × 64 B → ハッシュ × 16 B)で、main の記録と新しい記録の、コマンドの (刻み, 番号) と共通の刻みのハッシュを比べた。window_place は 52 刻み全部同じだった。
- 遊びの指標(sim/play_metric・play_metric_measure の MakePokeCommand・セルの場面)は R-9(T-0742)で場面を m にする時に一緒に。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)

## 判断待ち(作り手から見た違い)
- なし(今のところ)。
