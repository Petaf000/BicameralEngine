# T-1501 R-7 の続き: 新しい世界の窓を世界の mm と箱の見る体積で

- Status: Done(T-1502 は使わなかった)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(2 時間。超えたら T-1502 へ分ける)
- マイルストーン: R の列(docs/design/25-requirements-reset.md §9)
- 設計: docs/design/25-reset/design-rehome.md §2・§3(R-7)/ 決定: D-701〜D-710・D-726・ADR-0547・ADR-0557・ADR-0579 / 前: T-1500

## 目的(1〜2 行)
窓の自動の操作を見る体積のセルの番号ではなく世界の mm で書き、新しい世界(--new-world)の見る体積を箱そのもの(32³)にする(T-1500 の判断の案 c)。
`--editor --new-world` が保存点なしで動き、巻き戻し・元に戻すが理由つきで断られることを試験で確かめる。1 ティックの GPU 時間を docs/perf.md に。

## 完了条件(チェックできる形で)
- [x] 自動の操作を世界の mm で: --auto-ignite / --auto-click の最初の点・--auto-push の光線・--auto-place の面に沿っての光線・--auto-play の区画の場所
      (仮の世界では前と同じコマンド = window_* のハッシュ不変)
- [x] 新しい世界の見る体積 = 箱(viewCellsPerSide = 0。原点は箱の角・N = 32)。カメラの注視点と断面の既定は見る体積の真ん中
- [x] `--editor --new-world --auto-rewind`(試験 window_newworld_editor): 保存点なしで起動し、筆の元に戻すと巻き戻しが「新しい世界はまだ保存点を持たない(R-8a)」で断られる
- [x] 1 ティックの GPU 時間(--new-world・箱 32³)を docs/perf.md に
- [x] window_newworld_record/play・image_newworld_*_capture・gpu_world・window_* の組が合格・release の警告 0・archmap --check

## 判断(【エンジン】・仮 = ユーザー未確認)
- 【エンジン】**新しい世界の窓の見る体積**(ADR-0579 Proposed。作り手から見た違い: 窓で触れて描く範囲と、自動の操作の書き方)
  - 案 c(仮で進めた・おすすめ): 見る体積 = 箱 32³(原点は箱の角 = 世界のセル 16)。箱の外の空のセルを抽出・描画しない(見る体積のバッファは 1/8)。
    自動の操作は世界の mm で書くので、見る体積を R-11 で輪の入れ子に変えても直さなくてよい。
  - 案 a(T-1500): 64³ の真ん中に箱。描画もカメラも仮の世界と同じ見え方だが、箱の外の空を毎フレーム運ぶ。
  - カメラの距離は今まで通り「セル」で書く(N = 32 だと同じ距離で半分の大きさに見える。試験の --camera は半分にした)。
    注視点と断面の既定は見る体積の真ん中(N = 64 では前と同じ値 = 仮の世界の絵は変わらない)。

## メモ・参考
- `--editor --new-world` は main で起動直後に落ちていた(T-1479 の VRAM の確かめが仮の世界の既定のヒープを読み、遊びの指標の自動の測りが毎フレーム呼んでいた)。
  新しい世界では遊びの指標を止めた(R-9 で新しい世界の指標を作るまで。起動の 1 行のログに足した)。
- --auto-play の区画の場所は組み立ての格子のセル(世界の原点から)→ 世界の mm に直した(前は見る体積のセルとして読んでいた = 原点 0 の仮の世界でだけ合う)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-03(wt6): 自動の操作(--auto-ignite / --auto-click の最初の点・--auto-push・--auto-place の面に沿っての光線・--auto-play の区画)を世界の mm に、
  新しい世界の見る体積を箱 32³ に(ADR-0579 Proposed)・カメラの注視点と断面の既定を見る体積の真ん中に。--auto-rewind を保存点の無い世界で断られるかの確かめにし、
  試験 window_newworld_editor を足した。--editor --new-world が起動直後に落ちていたのを直した(遊びの指標を新しい世界で止めた・VRAM の確かめ)。
  通した(release・RTX 3070 Ti): gpu_world・gpu_world_reference・window_newworld_record/play/editor・image_newworld_*_capture・world_port・brush_preview・surface_pick・
  debug_camera・window_replay_*(4)・window_place_*(4)・window_play_record/play・window_regions_play_*。1 投入の GPU 時間は docs/perf.md(0.8〜2.3 ms)。
