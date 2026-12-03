# T-1501 R-7 の続き: 新しい世界の窓を世界の mm と箱の見る体積で

- Status: Doing
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(2 時間。超えたら T-1502 へ分ける)
- マイルストーン: R の列(docs/design/25-requirements-reset.md §9)
- 設計: docs/design/25-reset/design-rehome.md §2・§3(R-7)/ 決定: D-701〜D-710・D-726・ADR-0547・ADR-0557・ADR-0579 / 前: T-1500

## 目的(1〜2 行)
窓の自動の操作を見る体積のセルの番号ではなく世界の mm で書き、新しい世界(--new-world)の見る体積を箱そのもの(32³)にする(T-1500 の判断の案 c)。
`--editor --new-world` が保存点なしで動き、巻き戻し・元に戻すが理由つきで断られることを試験で確かめる。1 ティックの GPU 時間を docs/perf.md に。

## 完了条件(チェックできる形で)
- [ ] 自動の操作を世界の mm で: --auto-ignite / --auto-click の最初の点・--auto-push の光線・--auto-place の面に沿っての光線・--auto-play の区画の場所
      (仮の世界では前と同じコマンド = window_* のハッシュ不変)
- [ ] 新しい世界の見る体積 = 箱(viewCellsPerSide = 0。原点は箱の角・N = 32)。カメラの注視点と断面の既定は見る体積の真ん中
- [ ] `--editor --new-world --auto-rewind`(試験 window_newworld_editor): 保存点なしで起動し、筆の元に戻すと巻き戻しが「新しい世界はまだ保存点を持たない(R-8a)」で断られる
- [ ] 1 ティックの GPU 時間(--new-world・箱 32³)を docs/perf.md に
- [ ] window_newworld_record/play・image_newworld_*_capture・gpu_world・window_* の組が合格・release の警告 0・archmap --check

## 判断(【エンジン】・仮 = ユーザー未確認)

## メモ・参考

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
