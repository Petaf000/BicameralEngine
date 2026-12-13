# T-1652 GpuWorld をページへ移す段 2: ページの表と密な面の置き場(Pages の道の骨組み。ADR-0643 の段 2)

- Status: Done(2026-12-14 wt2・ブランチ t-1652-pages-stage2。マージ待ち)
- 種類: 工学
- PC: 要る(ビルドと試験)
- マイルストーン: R-13a の関門(D-750 = 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)/ 列 C
- 設計: docs/design/25-reset/design-gpuworld-pages.md §1.2・§3.1・§4 の段 2 / ADR-0648(Proposed)/ 親: T-1648・ADR-0643・D-767(置き場は 48 B のページへ)・
  T-1651(段 1 = 面 A〜E の登録・ADR-0644)・D-768(p' の基準は見出しの隣の密な並びに 1 語)

## 目的
GpuWorld に真実の置き場の切り替え(Tree / Pages。既定 Tree)を足し、Pages の道に「レベルごとのページの表・ページのプール・一様の値」を持たせる。
初めの世界(lab_fill・world_cells の組み立て)から CPU で像を作り(入口の直し = µmol → 体積の単位)、最初のフレームで GPU へ写し、状態の置き場に入れる。
刻む段はまだ木(段 3 から入口・出口・法則)。

## 完了条件
- [x] shaders/common/cell_page_table.hlsli(液体の pageOf と同じ並び・入り口の種類・一様の値)・器の p' の基準 1 語(D-768)
- [x] sim/gpu_world_pages(BuildGpuWorldPages・CellUnitsFromMicromoles・CellTemperatureFromMilliKelvin)・GpuWorldOptions::truth / uniformSlots・StateSpans
- [x] Tree の道: gpu_world・gpu_world_reference・gpu_crossdevice_world が通る(ハッシュ不変)
- [x] Pages の道: 作って読み戻すと CPU の像とビット単位で同じ・セーブポイントへ写して戻すとビット単位で同じ・早送り(adoptFrom)で同じ(gpu_world_pages)
- [x] cell_page_table(CPU)・cell_page_store・cell_plane_layout・dxil_alloca_check・float_check・archmap --check・release の警告 0

## 判断待ち(司令塔へ)
- 気体を体積の単位へ直す基準のモル体積(仮 24 465 000 mm³/mol = 298.15 K・101 325 Pa)。世界の大気(table.atmosphere)の基準の温度・圧から出す形もある。
  作り手から見た違い: 気体を µmol で置いた時のセルの濃さの単位の換算だけ(段 3 の置くコマンドで効く)。おすすめ: 段 3 で置くコマンドを直す時に大気の基準から出す形に替える(今は仮の定数)。
- ゲームの中身へ: なし。

## 段 7 へ回すもの(液体 = wt5 の T-1622 / T-1535 と触る所を分けた)
- 液体のコア(liquid_pressure.hlsli)の pageOf は今「LQ_NONE でなければプールの番号」と読む。GpuWorld の表は一様(上の 2 bit = 10)・覆われた(0xFFFFFFFE)を持つので、
  液体を GpuWorld の表へ繋ぐ時に液体の側を `CptEntryIsPage` で読む形へ寄せ、LQ_LEVELS・PageCoordIndex・LevelPages・LocalIndex の定義を cell_page_table.hlsli の Cpt* へ寄せる。
  段 2 では液体のファイルを変えない(gpu_liquid_pages の試験の中の表はそのまま)。

## 作業ログ
- 2026-12-12 wt2(前の作業役): ADR-0648・cell_page_table.hlsli・sim/gpu_world_pages・GpuWorldOptions::truth / uniformSlots・StateSpans への足し・D-768(p' の基準 CP_SIDE_GAS_PRESSURE_BASE = 器の密な並びの末尾に 1 語・154 → 155 語 = 620 B)・試験 cell_page_table / gpu_world_pages を書いた。release のビルドは通った(警告 0)。19:20 ごろのサーバー停止で未コミットのまま切れた(書きかけで壊れたファイルは無かった)。
- 2026-12-14 wt2(引き継いだ作業役): 未コミット分をコミット。cell_page_store の試験の「枠の対応がページの最後の語」を D-768 の並び(枠の対応は p' の基準の前の語・p' の基準が最後の語)に直した。CPU の試験(cell_plane_layout・cell_page_table・cell_page_store・float_check・dxil_alloca_check)とGPU の gpu_world・gpu_world_reference・gpu_crossdevice_world・gpu_cell_page_store・gpu_world_copy が通った。gpu_world_pages は初回が 913 秒で時間切れ(新しい実行ファイルはドライバーのシェーダーのキャッシュが無く、Work Graph Multires のプログラムの作成だけで 550 秒)。
- 2026-12-14: 2 回目の gpu_world_pages は 34 秒で通った(作って読み戻すと CPU の像とビット単位で同じ・セーブポイントで戻る・早送りで写る・Tree と Pages で 16 刻みの要約が同じ)。初回の時間切れに備えて試験の上限を 900 → 1800 秒にした(本体で初めて流す時も同じく遅い)。archmap --check OK。
- 2026-12-14 rebase main(T-1622 = 液体の時間幅を場所で変える 1 本目のマージの後)の後: release のビルド(警告 0)・cell_plane_layout・cell_page_table・cell_page_store・float_check の 5 本・dxil_alloca_check・gpu_world・gpu_world_pages・gpu_world_reference・gpu_crossdevice_world・gpu_liquid_pages・gpu_cell_page_store・gpu_world_copy・window_newworld_record / play(既定の木の世界のハッシュ)が通った。archmap --check OK。T-1622 が CP_H_FLAGS の上の bit に足した時間幅(CP_STEP_*)は、像の使い始めの見出し(CP_FLAG_IN_USE だけ)と器の「使い始める」が同じ = 0 で揃う。
- 未確認(段 3 へ): 入口の直しで密度の無い凝縮相が標準の表にどれだけあるか(design-gpuworld-pages §8)は数えていない(数える道具 GpuWorldPagesStats と Pages の世界を作る時のログはある。段 3 の置くコマンドで標準の表の場面を流す時に見る)。
