# T-1572 R-13a-2 描画の probe_view を見る体積のデバッグ表示 debug_view へ改名・GwView* と ViewVolume* を 1 つに(ハッシュ不変)

- Status: Doing
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の表の R-13a-2)
- 設計: docs/design/25-reset/design-rehome.md §3 R-13・docs/tickets/T-1563-r13-prep.md §3 / 決定: D-513

## 目的(1〜2 行)
窓の描画(仮の世界の名前 probe_view)を、世界に依らない名前へ改名する。新しい世界が持っていた見る体積の並びの写し(common/gpu_world.hlsli の GW_VIEW_*・GwView*)を
common/view_volume.hlsli の 1 か所にまとめる。動きと結果は変えない(名前と置き場だけ)。

## 完了条件
- [ ] render/probe_view(.h・.cpp)・render/probe_view_constants.h・shaders/render/probe_view.hlsl を改名(git mv で履歴を残す)
- [ ] gpu_world.hlsli の GW_VIEW_CELL_WORDS・SPECIES_COUNT・BLOCK_EDGE・PEEK_WORDS・BODY_WORDS と GwView*Offset/Words を消し、view_volume.hlsli の VIEW_VOLUME_*・ViewVolume* を使う
- [ ] release 警告 0・`python3 tools/archmap/archmap.py --check`(map.yaml の描画のノード)
- [ ] 試験: dxil_alloca_check・float_check 系・gpu_world・gpu_world_reference・gpu_world_copy・debug_camera・world_port・window_newworld_*・image_*(基準の絵との差 0)・window_replay_record/play(ハッシュ不変)

## メモ・参考
- PROBE_GRID_SIZE は R-13b で直す(ここではやらない)。sim の側の ProbeViewSpecies・ProbeViewAmount・ProbeViewVolume・PROBE_VIEW_Z は仮の世界の関数として残す(R-13b で消す)。
- 2026-12-04 夜のユーザーの決定のうち R-13 の段の順に効くもの(本体が T-1563 に書く): 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから /
  古い世界の再生ファイル(版 1・2)は古い世界を退かせた後に読めなくしてよい / 坂の計器 --slope-gauge は新しい世界へ移す。この段では形を合わせるだけ(描画は世界に依らないので影響なし)。

## 作業ログ
