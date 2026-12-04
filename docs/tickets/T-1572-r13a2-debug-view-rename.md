# T-1572 R-13a-2 描画の probe_view を見る体積のデバッグ表示 debug_view へ改名・GwView* と ViewVolume* を 1 つに(ハッシュ不変)

- Status: Done(2026-12-04 wt6・t-1572-r13a-2)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の表の R-13a-2)
- 設計: docs/design/25-reset/design-rehome.md §3 R-13・docs/tickets/T-1563-r13-prep.md §3 / 決定: D-513

## 目的(1〜2 行)
窓の描画(仮の世界の名前 probe_view)を、世界に依らない名前へ改名する。新しい世界が持っていた見る体積の並びの写し(common/gpu_world.hlsli の GW_VIEW_*・GwView*)を
common/view_volume.hlsli の 1 か所にまとめる。動きと結果は変えない(名前と置き場だけ)。

## 完了条件
- [x] render/probe_view(.h・.cpp)・render/probe_view_constants.h・shaders/render/probe_view.hlsl を改名(git mv で履歴を残す)
- [x] gpu_world.hlsli の GW_VIEW_CELL_WORDS・SPECIES_COUNT・BLOCK_EDGE・PEEK_WORDS・BODY_WORDS と GwView*Offset/Words を消し、view_volume.hlsli の VIEW_VOLUME_*・ViewVolume* を使う
- [x] release 警告 0・`python3 tools/archmap/archmap.py --check`(map.yaml の描画のノード)
- [x] 試験: dxil_alloca_check・float_check 系・gpu_world・gpu_world_reference・gpu_world_copy・debug_camera・world_port・window_newworld_*・image_*(基準の絵との差 0)・window_replay_record/play(ハッシュ不変)

## メモ・参考
- PROBE_GRID_SIZE は R-13b で直す(ここではやらない)。sim の側の ProbeViewSpecies・ProbeViewAmount・ProbeViewVolume・PROBE_VIEW_Z は仮の世界の関数として残す(R-13b で消す)。
- 2026-12-04 夜のユーザーの決定のうち R-13 の段の順に効くもの(本体が T-1563 に書く): 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから /
  古い世界の再生ファイル(版 1・2)は古い世界を退かせた後に読めなくしてよい / 坂の計器 --slope-gauge は新しい世界へ移す。この段では形を合わせるだけ(描画は世界に依らないので影響なし)。

## 作業ログ
- 2026-12-04(wt6・t-1572-r13a-2。t-1564 の先頭 c25b413a から): 名前と置き場だけ動かした(値・式は同じ)。
  - 描画: render/probe_view(.h・.cpp)・probe_view_constants.h・shaders/render/probe_view.hlsl → **render/debug_view**・debug_view_constants.h・shaders/render/debug_view.hlsl(git mv)。
    型は DebugView・DebugViewTarget・DebugViewInputs・DebugViewConstants、シェーダーの出力は render/debug_view_vs/ps.cso。名前は仮(ユーザー未確認): 同じ道具の
    DebugViewController・DebugViewMode・DebugViewQuantity・debug_camera と揃え、「デバッグ表示」であること(本物の描画 10-rendering は別に作る)を名前に残した。
    票の「見る体積の描画」をそのまま名前にすると ViewVolumeView になり読みにくい。map.yaml のノードは probeview → debugview。
  - 見る体積の並び: common/gpu_world.hlsli の GW_VIEW_CELL_WORDS・GW_VIEW_SPECIES_COUNT・GW_VIEW_BLOCK_EDGE・GW_VIEW_PEEK_WORDS・GW_VIEW_BODY_WORDS と
    GwViewBlockOffset・GwViewBlocksPerSide・GwViewPeekOffset・GwViewBodyOffset・GwViewWords・GwViewSolidMarkOffset・GwViewSolidMarkWords を消し、
    gpu_world.hlsli が common/view_volume.hlsli を include する。view_volume.hlsli に ViewVolumeBlocksPerSide・ViewVolumeWords を足した(SolidMarkOffset = Words で同じ値)。
    gpu_world.cpp の写しどうしを比べる static_assert は、前の GW_VIEW_* の並びの語の数(1 辺 64)を数で押さえる 1 本にした。
    残したもの: GW_VIEW_MAX_SIDE(新しい世界の段の定数の 8 bit = 世界の側の制約)・GwViewBlockInBox・GwViewCell・GwLoadViewCell(世界の状態を読む段の関数)。
  - 残したもの(R-13b): sim の側の ProbeViewSpecies・ProbeViewAmount・ProbeViewVolume・PROBE_VIEW_Z(仮の世界の関数)・PROBE_GRID_SIZE。docs の古いチケット・inventory の probe_view の名前は記録として残した(14-editor-tools だけ直した)。
  - 確かめ(rebase の前): release 警告 0・archmap --check OK(236)・dxil_alloca_check・float_check_*(5)・debug_camera・world_port・gpu_world・gpu_world_reference・gpu_world_copy・
    image_*(image_probe_volume/slice の基準の絵との比べ・image_newworld_*_capture・image_compare_selftest)・window_replay_record/play・window_newworld_*(9)が通った。
  - rebase: main 3cbbde51(t-1564・t-1558 を入れた後)へ。gpu_world.cpp・gpu_world.hlsl・gpu_world_test.cpp がぶつかった(t-1558 の箱の形 boxCells・WC_ABOVE_BOX_CELL と同じ行)ので、
    main の側を取ってから同じ置き換え(GW_VIEW_* / GwView* → VIEW_VOLUME_* / ViewVolume*)を当て直した。rebase の後: release 警告 0・archmap --check OK(236)・
    dxil_alloca_check・float_check_*・debug_camera・world_port・gpu_world・gpu_world_reference・gpu_world_copy・image_*(7)・window_replay_record/play・window_newworld_*(9)がすべて通った。
