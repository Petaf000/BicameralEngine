# T-1685 新しい世界(GpuWorld)に物を持たせる段 a(物の場面を受ける口・刻みに物の段・物の状態をセーブポイントと早送りへ)

- Status: Doing(2026-12-14 wt6・t-1641a-gpuworld-objects。ADR-0659 Proposed)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間 × 1 本
- マイルストーン: R-13a の関門(D-750)/ 列 O
- 設計: docs/design/25-reset/design-objects.md・design-rehome.md §3 / 決定: D-750・D-746(物の物理の 1 ティックの目安 4 ms)・D-709 / 親: T-1641(段の表の a)

## 目的(1〜2 行)
GpuWorld が物の場面(積み木)を受け、刻むたびに物を進め、物の状態がハッシュ・セーブポイント・早送りに入る。押す・重力の差し替え(段 b)・物とセルの間(段 c)は後。

## 完了条件(チェックできる形で)
- [x] GpuWorldOptions に物の場面を受ける口(physicsScene・physicsParameters・physicsOptions)。窓は --new-world-objects(仮)
- [x] 刻みの単位 1 に物の段(物の無い場面は 0 パス)・物の状態のハッシュを WorldTickSummary::bodyHash へ
- [x] 物の状態をセーブポイントと早送りへ(StateSpans)・戻す / 写すの後に物の刻みの位置を戻す
- [ ] 物の無い window_newworld_* のハッシュ不変(記録 → 再生で全部一致・既存の試験が通る)
- [ ] 物の場面の新しい世界の record/play 一致(window_newworld_objects_record / _play)・巻き戻し(_rewind)・写しの早送り(_copy)

## メモ・参考
- 作り: sim/gpu_world_objects.cpp(作る・最初のフレーム・刻み・位置を戻す)・shaders/sim/gpu_world_bodies.hlsl(物のハッシュ)・要約の欄 GW_SUMMARY_BODY_HASH_*(42・43)。
- 並走の注意: wt2(T-1653 GpuWorld をページへ移す段 3)が gpu_world* を触る。こちらの gpu_world.cpp の差分は呼ぶ所 6 か所だけ(作る・最初のフレーム・早送り・読み戻し・
  刻む単位・要約の読み)で、中身は gpu_world_objects.cpp に分けた。wt3・wt4 の物の物理(gpu_physics*)は触っていない(公開の関数だけ使う)。

## 判断待ち(仮で進めたもの)
- 【エンジン】新しい世界に既定で物を持たせるか(ADR-0659 の 1)。作り手から見た違い: 持たせると --new-world --world sample の窓に積み木が入り、
  1 ティックに物の時間が足される。押せない・描かれないまま(段 b)。おすすめ = 段 b まで旗(--new-world-objects)のまま・段 b で既定に。

## 作業ログ
- 2026-12-14 wt6: 口・刻みの物の段・物のハッシュの段・状態の置き場・位置を戻す・--new-world-objects・再生ファイルの世界の作り 3・窓の試験 4 本。
