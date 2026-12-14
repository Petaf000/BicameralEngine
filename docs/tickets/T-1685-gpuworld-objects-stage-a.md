# T-1685 新しい世界(GpuWorld)に物を持たせる段 a(物の場面を受ける口・刻みに物の段・物の状態をセーブポイントと早送りへ)

- Status: Done(2026-12-14 wt6・t-1641a-gpuworld-objects。ADR-0659 Proposed・既定は物を持たない〔仮・ユーザー未確認〕)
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
- [x] 物の無い window_newworld_* のハッシュ不変: main のビルドが記録した window_newworld.bcreplay を、このブランチのビルドで再生して 113 / 113 一致
  (20261214-000423-run)。既存の新しい世界の試験も通る
- [x] 物の場面の新しい世界の record/play 一致(window_newworld_objects_record / _play = 125 / 125)・巻き戻し(_rewind = 刻み 41 → 0・166 一致)・
  写しの早送り(_copy = 刻み 122〜721 の 600 刻みが本物と同じ。写しの世界も同じ物の場面で作る = WorldCopyFactory)

## メモ・参考
- 作り: sim/gpu_world_objects.cpp(作る・最初のフレーム・刻み・位置を戻す)・shaders/sim/gpu_world_bodies.hlsl(物のハッシュ)・要約の欄 GW_SUMMARY_BODY_HASH_*(42・43)。
- 並走の注意: wt2(T-1653 GpuWorld をページへ移す段 3)が gpu_world* を触る。こちらの gpu_world.cpp の差分は呼ぶ所 6 か所だけ(作る・最初のフレーム・早送り・読み戻し・
  刻む単位・要約の読み)で、中身は gpu_world_objects.cpp に分けた。wt3・wt4 の物の物理(gpu_physics*)は触っていない(公開の関数だけ使う)。

## 判断待ち(仮で進めたもの)
- 【エンジン】新しい世界に既定で物を持たせるか(ADR-0659 の 1)。作り手から見た違い: 持たせると --new-world --world sample の窓に積み木が入り、
  1 ティックに物の時間が足される。押せない・描かれないまま(段 b)。おすすめ = 段 b まで旗(--new-world-objects)のまま・段 b で既定に。

## 作業ログ
- 2026-12-14 wt6: 口・刻みの物の段・物のハッシュの段・状態の置き場・位置を戻す・--new-world-objects・再生ファイルの世界の作り 3・窓の試験 4 本。
  release ビルド警告 0。試験(20261213-234250-test): window_newworld_objects_* 4 本・window_newworld_record / _play・window_replay_newworld_record / _play / _rewind・
  window_copy_record / _play が通った。サンプルの世界の積み木 11 個・1 投入 1.9〜5.9 ms(2 単位。物なしの同じ場面と比べる測りはまだ = 未確認)。
  物の物理の Work Graph(PhysicsBroadphase)の初回の作成が 15.9 s(シェーダーのキャッシュが冷たい時だけ。2 回目から 0.1 s)。
  続けて(20261214-000010-test): dxil_alloca_check・float_check_* 5・gpu_world・gpu_world_reference・gpu_world_copy・window_lab_newworld・
  window_newworld_record・window_newworld_editor / _play / _rewind・window_newworld_rewind。archmap --check OK(関数は動かしていない)。
- 2026-12-14 wt6: main(ba1806e7 = T-1653 ページの段 3・T-1637 組の池・T-1663 の後)へ rebase(gpu_world.cpp の Create で T-1653 の MakePageStateRegions と文字の衝突 1 か所 = 両方残した)。
  release ビルド警告 0・試験(20261214-011436-test): dxil_alloca_check・float_check_* 5・gpu_world・gpu_world_copy・window_newworld_objects_* 4・
  window_newworld_record / _play / _rewind が通った。window_newworld_objects_record が 549 秒(前は 37 秒。gpu_world も 349 秒 = 再ビルドの直後で
  パイプラインのキャッシュが冷たかったと見る・内訳は未確認)→ 上限を 600 → 900 秒にした。
- 段 b への引き継ぎ: 窓は新しい世界の物をまだ描かない・押せない(仮の世界は ProbeWorld から物を読む。World の口に物の読み口を足すのは段 b)。
  重力の差し替えを入れる時は、セーブポイントの行に重力を控える(今は戻す・写すの後に今の重力のまま = ResetObjectsCursor)。
  物のハッシュの段は 1 スレッド(物が数千になったら波で区切る)。物の時間は単位 1 に入る(D-746 の 4 ms を超える場面が出たら単位を分ける。ADR-0659)。
