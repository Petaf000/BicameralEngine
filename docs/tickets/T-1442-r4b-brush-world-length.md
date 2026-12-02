# T-1442 筆・カーソルの表示・自動の確認の置き方を世界の長さに(付け替えの列 R-4b の残り)

- Status: Done(wt2 2026-12-02。ブランチ t-1442-r4b-r5)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分の半分(未確認)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(入力 → コマンド・筆で置く・窓の自動の確認の行)・§3(R-4b)/ 決定: D-726・ADR-0547・ADR-0559 / 前: T-1440

## 目的(1〜2 行)
筆(brush_panel・brush_preview)と自動の確認(MakeAutoPlayStrokes・--auto-place の AUTO_STROKES)が仮の世界の型(`sim::ProbePlaceShape`・`PROBE_PLACE_*`・`PROBE_VIEW_Z`)を使わない。
筆の形は `sim::WorldPlace`(mm)で持ち、見る体積のセルはピックとドラッグの間隔だけに使う。

## 完了条件(チェックできる形で)
- [x] editor/brush_panel: `ProbePlaceShape` → `WorldPlace`(パネルの大きさの入力はセルの数のまま・見る体積のセルの大きさを掛けて mm に)。上限は口の値(当てる側が断る値)。`MakeShape`・`PlaceCommand` を一つに(上限は口に欄が無いので仮の世界の値 `PROBE_MAX_PLACE_SIZE_MM` をフレームのループが渡す = 下の「土台に足りないもの」)
- [x] editor/brush_preview・frame_loop の MakeBrushPreview: 今は `sim::MakePlaceCommand(0, 0, PreviewShape(cell), {})` の古い語を読む → `WorldPlace` と見る体積から描く
- [x] frame_loop の MakeAutoPlayStrokes・brush_panel の AUTO_STROKES を世界の mm で書く(試験の場所が変わらないこと)
- [x] `static_assert(lab::LAB_MAX_FILL_SPECIES == sim::PROBE_PLACE_MAX_SPECIES)` → `WORLD_PLACE_MAX_SPECIES`
- [x] QueuePushes の `PROBE_PHYSICS_CELL_SHIFT`(光線 → 物理の座標)を見る体積のセルの大きさから
- [x] **合格: brush_*・surface_pick の CPU の試験・window_place_* / window_play_* を新しいビルドで記録し直して record/play が一致・main の記録と共通の刻みのハッシュが同じ**(T-1440 の作業ログのやり方)

## 引き継ぎ(T-1440 の作業役から)
- 確かめ方: 再生ファイルを読む小さな Python(save/replay_file.h の形: 見出し 64 B → 初期状態の差分 → コマンド × 64 B → ハッシュ × 16 B)で、main の記録と新しい記録の、コマンドの (刻み, 番号) と共通の刻みのハッシュを比べた。window_place は 52 刻み全部同じだった。
- 遊びの指標(sim/play_metric・play_metric_measure の MakePokeCommand・セルの場面)は R-9(T-0742)で場面を m にする時に一緒に。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-02(wt2): 筆の形を `sim::WorldPlace`(mm)に一つにした(`MakePlace`・`PlaceCommand(WorldPlace)`・`PreviewPlace`・`StrokeOnce(WorldPlace)`)。パネルの大きさはセルの数のまま見る体積のセルの大きさを掛ける。
  カーソルの下の形(brush_preview)は WorldPlace と見る体積から描く(覆う = セルの中心が形の中。仮の世界の ProbePlaceCovers と同じセルになる。原点・セルの大きさが違う体積の試験を足した)。
  自動の確認(AUTO_STROKES・つつき・ドラッグの点・MakeAutoPlayStrokes)は世界の mm で書いた(前のセルの中心と同じ値)。押す光線は見る体積の原点とセルの大きさで物理の座標へ(0.5 m・原点 0 なら前と同じ整数)。
- 確かめ(debug): 前の記録(R-4a のビルド)と新しい記録のコマンドの中身(payload)が window_place・window_replay(押すを含む)・window_play・window_play_table で全部同じ。
  window_play_table は刻みも同じで 70/70 のハッシュが同じ・window_play は 110/110 が同じ。window_place・window_replay は**コマンドの中身は同じで当たる刻みだけが速さで変わる**
  (記録は --target-fps 無しで、面に沿っての塗りの刻み 12 → 11・自動のクリックの刻み 19 → 18 など)ので、前の記録を新しいビルドで再生して「再生: OK」(52/52・148/148)で確かめた。
  ctest: world_port・brush_stroke / preview / undo・edit_table・surface_pick・replay_file・window_place(_tick0)_record / play・window_replay_record / play・window_play_record / play(326 s)・window_play_table_*・window_regions_play_* が通った。

- release(main c45c407c・63d19921 に rebase 後): CPU の 7 本・window_replay_*(record / play / editor / rewind / peek / no_packages)・window_blank_*・window_place_record / play・
  window_play_*・window_play_table_*・window_hot_reload(_game)_* が通った。**window_place_tick0_record だけ release で落ちる(2 回)・debug は通る**:
  `--editor --play` の release でティックが 0.8〜0.9 s(GPU。4096 ブロック)になり、120 フレームの中で 2 回目の undo の流し直しが終わらない。
  `--world sample --play`(エディタ無し)は 63〜67 ms。この変更は GPU のティックに触れない(コマンドは前と同じバイト列・筆を持たない時のフレームの処理も同じ)ので、
  main 側(rebase で入った変更か GPU の状態)の疑い。2026-12-01 08:31 の main の release では 5.9 s で通っていた。司令塔が main の release で確かめる。

## 判断待ち(作り手から見た違い)
- なし。仮(ユーザー未確認・取り消しやすい): パネルの大きさの上限は「当てる側が大きさで断らない値 ÷ 見る体積のセル」と 64 セルの小さい方(64 は重さの止め。値 MAX_SIZE_CELLS)。

## 土台に足りないもの(司令塔へ)
- **口に「置く形の大きさの上限」(当てる側が断る値)の欄が無い**。今はフレームのループが仮の世界の値 `sim::PROBE_MAX_PLACE_SIZE_MM`(8 セル = 4 m。probe_world.h)を筆へ渡している。
  案: `sim::World` に `MaxPlaceSizeMm()`(既定 = コマンドに書ける上限 `WORLD_PLACE_MAX_SIZE_MM`)。GpuWorld が置くを当てる時(R-7)に一緒に足すのがおすすめ。
- 置く形の「覆う」の意味(セルの中心が形の中)は editor/brush_preview の中にだけ書いた(editor のライブラリは GPU を知らず bicameral_sim を結ばないので、`WorldViewVolume::CellCenter`・`CellOf` の式も写して持つ)。
  GpuWorld が置くを当てる時に同じ意味の関数を sim/world_command(GPU を知らない側)へ移し、editor と共有するのがおすすめ(world_port.cpp を GPU を知らないライブラリへ分けるのと一緒に)。

## 残したもの
- frame_loop の `PROBE_COMMAND_QUEUE_CAPACITY`(待っている数)・`PROBE_MAX_COMMANDS`(1 フレームの上限)は口に欄が無いので残した(口の型を広げない。上の欄と一緒に)。
- 温度の上限(brush_panel の 6000 K = common/probe_place.hlsli)も当てる側の値。上と同じく口の欄の候補。
- MakeAutoPlayStrokes の区画のある場面は、パッケージの区画(セル)を見る体積のセルの中心で mm に直している(場面を m で書くのは R-9)。
