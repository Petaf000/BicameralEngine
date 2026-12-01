# T-1401 試験の PCH を 1 つにまとめる(REUSE_FROM)

- Status: Todo
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(全部の作り直しを release と debug で 2 回ずつ)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」(T-1376 から分けた)
- 設計: docs/design/25-reset/review-list.md §5.3 の ② / 決定: D-710

## 目的
GPU の試験の実行ファイルごとに作っている PCH(1 個 約 212 MB × 約 78 個 = 1 つの release のビルドフォルダで約 16 GB)を、
1 つの目標で作って `REUSE_FROM` で使い回す。効くのはディスクと、pch.h・旗・vcpkg が変わった時の全部の作り直し(PCH 1 個 中央値 24 秒 × 約 78)。
いつものビルド(数ファイルの変更)の速さには効かない。

## 完了条件
- [ ] `bicameral_test_pch`(OBJECT の目標・pch.h)を作り、`bicameral_add_gpu_test` と -D が同じ個別の試験を `REUSE_FROM` にした。-D が多い 3 本(reaction_replay_table_test・world_layout_test・radiation_scene_measure)と bicameral・bicameral_gpu・bicameral_sim は今のまま
- [ ] release と debug で -Clean のビルドが通り、C4605(PCH と違う -D)の警告が出ない。debug の PDB の扱い(/Zi)を確かめた
- [ ] 前後のビルドの時間(-Clean)と out/build/<preset>/tests の大きさを docs/perf.md に
- [ ] CPU の試験全部 + GPU の代表数本の答えが前と同じ

## メモ・参考
- 調べた結果・旗の揃い(compile_commands.json で 60 個が同じ・18 個は luau の include だけ違う・3 個は -D が多い)・危なさは T-1376 の作業ログ「次の案 ②」。
