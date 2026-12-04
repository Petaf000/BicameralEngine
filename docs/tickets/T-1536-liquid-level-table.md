# T-1536 液体のコア 5: ページの表のレベル・LqThread の edge・レベルをまたぐ隣の探し方・面の形(LqFaceRef)

- Status: Doing(2026-12-04 wt5・t-1536-liquid-level-table。main から)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」/ 親: T-1534(切り分けの 2)/ 次: T-1544(境目の面の圧・速さ・移し・端数)→ T-1545 → T-1535
- 設計: T-1534「今のコードに当てた設計」・T-1478「結果 2 の 1」・T-1454 §8 / 決定: ADR-0551(案)・ADR-0590(案)

## 目的
液体のコア(shaders/sim/liquid_pressure.*)を 1 レベルの前提から外す: ページの表をレベルごとに・セルの辺をレベルごとに・
レベルをまたぐ隣を探して面の形(LqFaceRef)にする。面の式(圧・速さ・移し・端数)は T-1544。

## 完了条件
- [ ] 境目の無い場面で今と同じ値(gpu_liquid_pages の全部・滝などの記録が表示の最後の桁まで main と同じ)
- [ ] 2 レベルを壁で分けた場面で量がレベルごとに厳密・壁の無い場面でも(境目の面はまだ閉じる)厳密
- [ ] レベルをまたぐ開き得る面を細かい側と粗い側から同じ数だけ見つける(隣の探し方の確かめ)
- [ ] C-3 の bench(cell_same_pass)がページの表の頭を持って通る(T-1519 の印)
- [ ] release のビルド(警告 0)・archmap --check・dxil_alloca_check・float_check

## 入れたもの(2026-12-04)
- ページの表: `pageOf` の頭の 4 語 = レベルごとの表の始まり(無いレベルは LQ_NONE)・続けてレベルごとの表(位置 x + X (z + Z y)。
  X・Z はそのレベルのページの数 = レベル 0 の数を 2^L で割って切り上げ)。プールの番号は全部のレベルで共通。
  awakeList の値 = 位置 | レベル << 30。ルートの定数・UAV は増やしていない(C-3 の bench は表の頭を足しただけ)。
- `LqThread` に level・edge(= cellEdge × 2^L)。cellEdge を使っていた所(SurfaceOf・CenterHeight・Depth・VerticalSurface・
  TransferOf・LqVelocity・LqAssemble・OverfillSpeed・WetUnits/IsWet/IsFull・CarryMomentum の上限)はセルの辺へ。
  `CellAt(p, level)`・`PairPlus/PairMinus(cell, p, level, axis)`(LqPair に level。同じレベルの面だけ)。
- LqSettle の柱はレベル 0 の柱から順にレベルごとに続けて数える(ColumnOf。柱はいつも 1 つのレベルの中)。
- レベルをまたぐ面: `LqFaceRef { found, cellA, cellB, pointA, pointB, levelA, levelB, sub, weight(= 1), distance(= 1.5),
  offsetA, offsetB, height }`。細かい側から `CoarseFace`(隣の位置 >> 1 をレベル + 1 で)・粗い側から `FineFace`(sub 0〜3 =
  隣の位置 × 2 + 面の上の 2×2 をレベル − 1 で)。どちらも `BoundaryFace` 1 つで作る = 両側で同じ値。
  今は面の式に入れず、LqOutflow が開き得る面(両側が固くない)を数えるだけ(stats[4] 細かい側・[5] 粗い側)。
- 試験(gpu_liquid_pages の CheckLevels): 16 m × 8 m × 8 m の左 8 m をレベル 0・右 8 m をレベル 1。壁で分けた / 壁なし。
  Scene に `coarseFromPageX`・`coarseAmounts`(試験の場面だけ 2 レベル)。

## 判断待ち(仮で進めたもの)
- 無し(作り手から見た違いは無い。式は T-1534 の設計のとおり)。

## 土台に足りないもの(司令塔へ)
- 無し(器〔T-1539・T-1541〕の共通部分は触っていない。B-1・B-2 の疎なフィールドの UAV は T-1544 で足す = C-3 の bench も一緒に直す)。

## T-1544 への引き継ぎ
- 各パスのループを「軸 × 側 × (同じレベル 1 / 粗い隣 1 / 細かい隣 4)」に: 同じレベルの隣が無い時だけ CoarseFace / FineFace を呼ぶ
  (CountBoundaryFaces と同じ形)。同じレベルの面の演算は今のまま(値を変えない。weight・distance は境目の面の時だけ掛ける = 選ぶ)。
- 粗い側の 4 面と、細かい側が + 側の境目の面は係数を置かずに FaceOf で計算し直す(T-1454 §8)。RowOf も同じ。
- 計器 stats[4]・[5] は「開いた境目の面の数」に変えてよい。

## 作業ログ
- 2026-12-04(wt5): 上の「入れたもの」。
