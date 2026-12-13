# T-1652 GpuWorld をページへ移す段 2: ページの表と密な面の置き場(Pages の道の骨組み。ADR-0643 の段 2)

- Status: In Progress(2026-12-12 wt2・ブランチ t-1652-pages-stage2)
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
- [ ] shaders/common/cell_page_table.hlsli(液体の pageOf と同じ並び・入り口の種類・一様の値)・器の p' の基準 1 語(D-768)
- [ ] sim/gpu_world_pages(BuildGpuWorldPages・CellUnitsFromMicromoles・CellTemperatureFromMilliKelvin)・GpuWorldOptions::truth / uniformSlots・StateSpans
- [ ] Tree の道: gpu_world・gpu_world_reference・gpu_crossdevice_world が通る(ハッシュ不変)
- [ ] Pages の道: 作って読み戻すと CPU の像とビット単位で同じ・セーブポイントへ写して戻すとビット単位で同じ・早送り(adoptFrom)で同じ(gpu_world_pages)
- [ ] cell_page_table(CPU)・cell_page_store・cell_plane_layout・dxil_alloca_check・float_check・archmap --check・release の警告 0

## 判断待ち(司令塔へ)
- 気体を体積の単位へ直す基準のモル体積(仮 24 465 000 mm³/mol = 298.15 K・101 325 Pa)。世界の大気(table.atmosphere)の基準の温度・圧から出す形もある。
  作り手から見た違い: 気体を µmol で置いた時のセルの濃さの単位の換算だけ(段 3 の置くコマンドで効く)。おすすめ: 段 3 で置くコマンドを直す時に大気の基準から出す形に替える(今は仮の定数)。
- ゲームの中身へ: なし。

## 段 7 へ回すもの(液体 = wt5 の T-1622 / T-1535 と触る所を分けた)
- 液体のコア(liquid_pressure.hlsli)の pageOf は今「LQ_NONE でなければプールの番号」と読む。GpuWorld の表は一様(上の 2 bit = 10)・覆われた(0xFFFFFFFE)を持つので、
  液体を GpuWorld の表へ繋ぐ時に液体の側を `CptEntryIsPage` で読む形へ寄せ、LQ_LEVELS・PageCoordIndex・LevelPages・LocalIndex の定義を cell_page_table.hlsli の Cpt* へ寄せる。
  段 2 では液体のファイルを変えない(gpu_liquid_pages の試験の中の表はそのまま)。

## 作業ログ
