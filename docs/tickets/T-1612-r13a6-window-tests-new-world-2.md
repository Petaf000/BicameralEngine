# T-1612 R-13a-6: 窓の試験の組 2(置く・プレイ・保存点)を新しい世界へ

- Status: Done(2026-12-05 wt2・t-1612-r13a-6。main〔65670b49 = t-1609 のマージの記録の後〕へ rebase 済み)
- 種類: 工学(試験の向け替え。エンジンの機能は変えない)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-6)
- 設計: docs/design/25-reset/design-rehome.md §3・§3.1 / 決定: D-750(既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)・
  D-751(版 1・2 の再生ファイル = 古い世界の記録は古い世界を退かせた後に読めなくしてよい。基準は版 3 で作り直す)・D-709(決定性は同じ機械・同じ入力まで)

## 目的(1〜2 行)
仮の世界(ProbeSim)で走っている窓の試験のうち、置く・プレイ・保存点の組(place・place_tick0・play・regions_play・lab・lab_blank・lab_compare)と
画像の比較(image_<名前>)に新しい世界の版を作り、R-13a-9(仮の世界の版を ctest から外す)の後も同じ流れを新しい世界で見張れるようにする。

## 完了条件
- [x] tests/CMakeLists.txt に新しい世界の版(名前は `<元の名前>_newworld`)。仮の世界の版は残す(外すのは R-13a-9)
- [x] 新しい世界の record/play のハッシュ列が一致(再生の合格は「再生: OK.*一致 [1-9]」= ハッシュを 1 つ以上比べた)
- [x] image_<名前> の新しい世界の基準(tests/images/probe_*_newworld.png)で差 0
- [x] release のビルド(警告 0)・dxil_alloca_check・archmap --check(rebase main の後)

## 新しい世界の版の一覧
| 仮の世界の版 | 新しい世界の版 | 違い |
|---|---|---|
| window_place_record・play | window_place_newworld_(record・play) | --auto-place の場所を両方の世界で同じ手順になる所へ移した(下の「変えたコード」) |
| window_place_tick0_record・play | window_place_tick0_newworld_(record・play) | 同上 |
| window_regions_play_record・play | window_regions_play_newworld_(record・play) | ⑤ の場面(grass_fire_river)の世界のセルを新しい世界の箱 32³ に置いて流す(区画も流れも無い) |
| window_play_record・play | **先にある**: window_newworld_editor・window_newworld_editor_play(T-1513) | 引数は --new-world だけが違う同じ手順。名前を揃えるために足し直さなかった(同じ試験が 2 本になる) |
| window_lab | **先にある**: window_lab_newworld(T-1532) | — |
| window_lab_blank | **先にある**: window_lab_newworld_blank(T-1532) | 名前の並びが `<元の名前>_newworld` と違う(lab_blank_newworld ではない)が、改名はしなかった |
| window_lab_compare | **先にある**: window_lab_compare_newworld(T-1543) | — |
| image_probe_volume・image_probe_slice | image_probe_volume_newworld・image_probe_slice_newworld | 基準は新しい世界の絵。断面のカメラは 0,0,40(見る体積 32³ なので仮の世界の半分。image_newworld_slice と同じ)。体積の既定のカメラは見る体積の大きさから決まるので引数なし |

## 変えたコード(試験の手順だけ。エンジンの機能は変えていない)
- editor/brush_panel.cpp の --auto-place の場所: 前は仮の世界の見る体積(64³・原点 0)のセルで書いてあり、新しい世界の見る体積(世界のセル 16〜47)の外に
  ドラッグの点(8, 44)・円柱(40〜52, 48)・角 (0, 0, 0)・端 (63, 63, 40)・上限を超える球の中心 (40, 10, 10)・面を拾う光線の始まり x = 60.5 があった。
  新しい世界は中心が箱の外のコマンドを捨てる(gpu_world.cpp の boxCellOf)ので、ドラッグ 17 / 18・当たった 20 / 22 で元に戻すが始まらずに落ちた。
  - 世界の物(木箱 28〜35)に寄せる運び: 両方の見る体積に入るセルへ移した(直方体のドラッグ (18, 40)→(22, 40)→(30, 42)・円柱 (30, 44)→(42, 44) を z = 20・
    光線の始まり x = 47.5)。間隔・個数(13 + 5 = 18)・元に戻す 2 回・面に沿って 6 個は前と同じ。
  - 格子の角・端・上限を見る運び: 見る体積の格子に置く(gridCell64 × N / 64。64³ なら前と同じコマンド)。
  - 仮の世界の window_place_* の記録も変わる(ドラッグ・円柱・光線の場所)が、記録 → 再生の一致は通った。

## 新しい世界に足りないもの(自分で足していない。司令塔へ)
- **画像の基準がほとんど一様**: 新しい世界には流れ(空気の層)も物(積み木)も無いので、火を付けない 240 刻み後は空気が一様で、体積の絵は枠だけ・断面は一様な色
  (木箱も 300 K の木で、温度・量の色がまわりの空気とほぼ同じ)。基準としては「描画が壊れて何も出ない・色が変わる」を見張るだけで、仮の世界の基準
  (層になった空気と積み木)より弱い。C の列・W-4・O の列が入ると絵が変わるので、その時に取り直す。
- **区画**: window_regions_play の「区画の欄まで含む」は仮の世界でも T-0724 から区画なし。新しい世界は箱 32³ だけ。
- 流れ・物・空回しは R-13a-5(T-1611)の一覧のとおり。

## 判断待ち(仮で進めたもの)
1. **新しい世界の画像の比較に火を付けた絵を基準として足すか(仮 = 今は足さない・ユーザー未確認)**。
   作り手から見た違い: 今の新しい世界の基準(火なし)は一様な絵なので、反応・熱の伝導の描画(温度の色)が変わっても気づけない。火を付けた絵
   (image_newworld_fire・image_newworld_slice。今は写すだけで比べない = R-7 で「ユーザーに見せる候補」として取った絵)を基準にすると、反応と温度の色の描画を見張れる。
   - (a) 今は足さない。wt3 の描画の質(T-1576 = 描画の質を下げてフレームに収める仕組み)が main に入って絵が落ち着いてから、image_newworld_fire・slice に基準を足す ← おすすめ・こうした
   - (b) 今すぐ足す(wt3 のマージのたびに取り直しが要る)
   - (c) 足さない(火の絵はユーザーが見るだけ)
2. **window_play と lab の組は名前を揃えて足し直さなかった(仮・ユーザー未確認)**。作り手から見た違いは無い(同じ手順の試験が先にある)。R-13a-9 で仮の世界の版を外す時に
   「window_play_* の新しい世界の版 = window_newworld_editor(_play)」を見落とさないよう、この表を残す。改名するなら R-13a-9 で一緒に。

## メモ
- 基準は release のビルド(RTX 3070 Ti)で取った(作業ツリーは release だけ。16 §5.3 は debug で作るとあるが、同じ機械で差 0 を見る点は同じ)。

## 作業ログ
- 2026-12-05(wt2・t-1612-r13a-6。t-1611-r13a-5 の先頭から): 新しい世界の版 6 本 + 画像 2 組を足した。window_place(_tick0)_newworld_record が
  --auto-place の場所が新しい世界の見る体積の外で落ちたので、場所を両方の世界で同じ手順になる所へ移した。window_place_*(仮の世界 4 本)・
  window_place(_tick0)_newworld_* 4 本・window_regions_play_newworld_* 2 本が通った(新しい世界の再生はハッシュ 一致 50・52 / 不一致 0)。
- 同日: main(65670b49。t-1576 の描画の質・t-1611 の後)へ rebase。release のビルド(警告 0)・archmap --check・dxil_alloca_check と、GPU の組 3 つ
  (image_probe_(volume・slice)_newworld(_capture)・window_place_newworld_* / window_place_*・window_place_tick0_*〔仮の世界〕・window_place_tick0_newworld_*・
  window_regions_play_newworld_* / 先にある新しい世界の版 window_newworld_editor(_play)・window_lab_newworld(_blank)・window_lab_compare_newworld)が通った。
  画像は rebase の後も差 0(ずれた画素 0・色の差の最大 0)。新しい世界の再生はハッシュ 一致 50〜111 / 不一致 0。
