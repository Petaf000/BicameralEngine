# T-1611 R-13a-5: 窓の試験の組 1(表と編集の流れ)を新しい世界へ

- Status: Done(2026-12-05 wt2・t-1611-r13a-5。main〔a6c494af = Merge t-1608 の後〕へ rebase 済み)
- 種類: 工学(試験の向け替え。エンジンの機能は変えない)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-5)
- 設計: docs/design/25-reset/design-rehome.md §3・§3.1 / 決定: D-750(既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)・
  D-751(版 1・2 の再生ファイル = 古い世界の記録は古い世界を退かせた後に読めなくしてよい。基準は版 3 で作り直す)・D-709(決定性は同じ機械・同じ入力まで)

## 目的(1〜2 行)
仮の世界(ProbeSim)で走っている窓の試験のうち、表と編集の流れの組(replay・blank・mixer・rebuild・mix_start・table_edit・play_table)に
`--new-world` の版を作り、R-13a-9(仮の世界の版を ctest から外す)の後も同じ流れを新しい世界で見張れるようにする。

## 完了条件
- [x] tests/CMakeLists.txt に新しい世界の版(名前は `<元の名前>_newworld`)。仮の世界の版は残す(外すのは R-13a-9)
- [x] 新しい世界の record/play のハッシュ列が一致・rewind が合う
- [x] release のビルド(警告 0)・dxil_alloca_check・archmap --check

## 新しい世界の版の一覧(tests/CMakeLists.txt。窓の試験の画像の比較の節の前に 1 つの節で足した。wt6 の R-13a-8〔hot_reload〕と重なるのはこの節の前後だけ)
| 仮の世界の版 | 新しい世界の版 | 違い |
|---|---|---|
| window_replay_record・play・editor・rewind・no_packages | window_replay_newworld_(record・play・editor・rewind・no_packages) | --auto-push を外した(新しい世界は物を持たない)。再生の分け方は --sim-load・--sim-split を外して目標 fps 30 だけ(空回しが新しい世界に無い) |
| window_blank_record・play・rewind | window_blank_newworld_(record・play・rewind) | — |
| window_mixer_record・play | window_mixer_newworld_(record・play) | — |
| window_rebuild_record・play | window_rebuild_newworld_(record・play) | — |
| window_mix_start | window_mix_start_newworld | — |
| window_table_edit(_copy) | window_table_edit_newworld(_copy) | 写しのフォルダは table_edit_newworld_packages |
| window_play_table_copy・record・play | window_play_table_newworld_(copy・record・play) | 表の書き換えに木の比熱を足した(下の判断 1) |

再生の合格は、仮の世界の版が終了コードだけで見ていた所も「再生: OK.*一致 [1-9]」(ハッシュを 1 つ以上比べた)にした。巻き戻しは「巻き戻し: 刻み t → 保存点の刻み 0 … 再生: OK」。

## 新しい世界に足りないもの(自分で足していない。司令塔へ)
- **重力を読むもの(物・流れ)**: 新しい世界は反応 + 熱の伝導だけなので、環境の値の重力を書き換えても世界が変わらない。
  --auto-play-table の表の書き換え(オゾンを足す + 月の重力)は、新しい世界では「書き換えたプレイ 2 がプレイ 1 と同じ 60 刻み」で落ちた
  (オゾンを足して ID がずれるのは水蒸気などで、燃えていないサンプルの世界には無い)。O の列・C の列・W-4 が入れば重力が効く。
- **空回し(--sim-load・--sim-split)**: 新しい世界の刻みに重さを足す口が無いので、window_replay_newworld_play は分け方を変えずに目標 fps だけを変えた。
  window_weight_warn と合わせて R-13a-7 で(T-1563 の表のとおり)。
- **積み木を押す(--auto-push)**: 物が無い(O の列)。外した。

## 判断待ち(仮で進めたもの)
1. **--auto-play-table の表の書き換えに、木(セルロース)の比熱を 1 J/(mol·K) 上げる行を足した(仮・ユーザー未確認)**。
   作り手から見た違い: この試験は「編集の状態で表を書き換えると時間を進めずに当たり、元に戻す・やり直すでも残る」を見る。当たったかは
   「書き換えた後のプレイが前と違う」で見ているので、新しい世界でも効く値を 1 つ書き換えに入れる必要がある。置く時のエネルギーは今の表の比熱で決まる
   (common/cell_edit.hlsli)ので、比熱を変えると編集の状態で置いた木の球のエネルギーが変わる。
   - (a) 書き換えに比熱を足す(両方の世界で同じ書き換え。仮の世界の play_table の記録も変わるが、記録 → 再生の一致は通った)← おすすめ・こうした
   - (b) 新しい世界の時だけ別の書き換えにする(frame_loop に世界で分かれる道が 1 つ増え、R-13b で消す)
   - (c) 新しい世界の版の play_table は物・流れが入るまで DISABLED(表を編集として扱う流れを新しい世界で見張れない)
   コード: frame/auto_reload.cpp の MakeSpeciesAndGravityEdit(同じファイルを 2 か所書き換える時に 1 つの書き換えにまとめるようにした)。

## メモ

## 作業ログ
- 2026-12-05(wt2・t-1596-summary-ledger-rest の先頭から): 新しい世界の版 16 本(+ パッケージの写し 2 本)を足した。window_play_table_newworld_record が
  「書き換えたプレイ 2 がプレイ 1 と同じ」で落ちた(重力を読むものが新しい世界に無い)ので、表の書き換えに木の比熱を足した(判断 1・仮)。
  エンジンの機能(sim・shaders)は変えていない。変えたコードは frame/auto_reload の試験の書き換えだけ。
- 同日: main(a6c494af)へ rebase。release のビルド(警告 0)・archmap --check・dxil_alloca_check と、GPU の組 3 つ
  (window_replay_newworld_* 5・window_blank_newworld_* 3 / window_mixer・rebuild_newworld_* 4・mix_start_newworld・table_edit_newworld・
  play_table_newworld_* 2 / 仮の世界の window_play_table_(record・play)・window_newworld_(record・play・editor・editor_play))が通った。
  新しい世界の再生はどれも「再生: OK(ハッシュ 一致 N / 不一致 0)」、巻き戻しは刻み 41 → 保存点の刻み 0 の後も一致。
