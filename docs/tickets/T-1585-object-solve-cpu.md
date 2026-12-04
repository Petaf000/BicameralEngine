# T-1585 物の連立の CPU の手本(T-1555 の本 4・ADR-0591 の (B2))(工学)

- Status: Done(2026-12-04 wt4・t-1585-convex-contact。物の表の GPU 版と GPU の物の連立は本 5)
- 種類: 工学(形は ADR-0586・ADR-0591・ADR-0594・ADR-0605 決定 4 で決まっている。CPU の手本に入れる形は ADR-0616)
- PC: 必須(physics_*)
- 見積もり: 1 本(2 時間)
- マイルストーン: 25 §9 の列 O(T-1555 の本 4)
- 設計: docs/design/25-reset/design-objects.md §1.2・§7 / 決定: D-709(同じ機械・同じ入力で同じ結果まで)・D-739(直接つながった組は接触を作らない)・
  ADR-0591(GPU の物の連立は (B2) = 分解 1 回 + 反復ごとの代入)・ADR-0605(物の物理の置き場)・ADR-0616 / 洗い出し: docs/inbox/design-foundation-gaps.md §2 の D-3

## 目的(1〜2 行)
試作(tools/physics_lab の avbd_objects・object_fixed)でしか動かない物の連立 (B2) を、エンジンの CPU の手本 PhysicsWorld に入れる。
物の表(gaps D-3 = 見出しの段取りの始まり・語の始まり・段の数)と作業の語の一時の池も置く(GPU の本 5 が同じ並びを読む)。

## 完了条件(チェックできる形で)
- [x] 物 = 切れていないジョイントでつながった動く塊(2 塊以上)を、切れ・動く塊が変わった時だけ作り直す(物の表・段取りの池・語の池)
- [x] (B2): 小刻みの初めの反復で左辺を組み立てて分解・反復ごとに右辺を作り直して前後の代入・物の左辺に入る行の硬さの増えは小刻みの終わり
- [x] 物 0 の場面のハッシュが変わらない(physics_objects の積み木 + 既定 false の全部の physics_*)
- [x] 整数のブロック LDLᵀ が double の解と 1e-6 以内(3 塊の列。比 4.8e-7)
- [x] 鎖 10 本・橋を物にまとめて解いても離れない・止まる・2 回の実行で一致
- [ ] physics_lab の `--refactor-every 0 --defer-penalty 1` と同じ止まり方(許容誤差つき) → **未確認**。エンジンに割れが無く、試作の 7 場面(割れた欠片)を流せない。
  ジョイントの場面(鎖・橋)を physics_lab にも作って比べるか、割れを入れた後(T-1492 の残り)に比べる(司令塔へ)

## メモ・参考
- 入れたもの: engine/src/sim/physics_object.{h,cpp}(物の見出し PhysicsObjectHeader 64 B・段取り PhysicsObjectPlan・尺度の整数化・分解と代入)・
  shaders/common/physics_object_ldlt.hlsli(試作の object_ldlt.hlsli を移した。試作の object_fixed・object_direct_gpu もここを読む)・
  PhysicsWorld の BuildObjects・AddObject・SolveObject・JointBlock・FreezeObjectPenalties・DeferObjectPenalties・ApplyDeferredPenalty・BuildBodySystem(SolveBody から分けた)。
- 場面の `objectDirectSolve`(既定 false)で入る。GPU(本 5)が入るまで、既定で入れると GPU = CPU の試験(gpu_physics_*)が割れるため(ADR-0616)。
- 尺度: 試作は double の log2 で自由度ごとの 2 の冪を決めた。エンジンは整数の msb で「対角 × 2^(2e) の msb が 40 か 41」(試作は [2^40, 2^42) の同じ幅)。右辺は一番大きい値の msb を 40 に。
  解の語(Q32)は Δ の解(PxSolveSymmetric6 と同じ H X = g × 2^24)に 2^(e − t − 8) で直す。
- 消す順は試作の Levels(次数 2 以下の互いに隣でない塊をまとめて消す回を重ねる。鎖 10 本で段 4)。GPU の代入の段の鎖が短い方。
- 物の左辺の対角 = 塊ごとの 6×6(BuildBodySystem: 慣性・接触・全部のジョイントの行。相手は今の推定)、間のブロック = 物の中のジョイントの使う行の k J_後 J_先ᵀ(同じ 2 塊の間は足し合わせる)。
  接触は物の中の塊どうしでも対角だけ(試作と同じ)。反復の中の順は 物の連立 → 物に入っていない塊の色の解き(Gauss-Seidel。Jacobi で重ねるのは本 5)。
- 硬さの止め方: UpdateDuals の前に物に触れる組・ジョイントの硬さを預け、更新の後に「増え」を小刻みの終わりへ回して硬さを戻す(λ は止めた硬さで進む = 試作の objectFreezePenalty と同じ)。
  増えは小刻みの終わりに上限まで足す(試作の ApplyDeferredPenalty)。器(PxRow)は変えていない(GPU の並びを変えないため。本 5 で欄にするか決める)。

## 結果(2026-12-04 wt4・release)
- physics_objects: LDLᵀ の解(3 塊・段 2・ブロック 5)の誤差の比 4.8e-7。積み木 300 刻みのハッシュが物の連立の有無で同じ。
- 鎖 10 本(物 1 つ・段 4・1 刻みに分解 1 回・代入 11 回): 留める点の離れの最大 色の解き 5.0 mm → 物の連立 22.2 mm・最後の 2 s 1.1 → 1.7 mm。
  (B2) は硬さの増えが小刻みに 1 回なので、落ち始めの数ティックは色の解き(反復ごとに増える)より柔らかい(ADR-0586・0591 の「欠片の当たりが 1 ティック遅れて硬くなる」と同じ性質)。
- 橋(板 2 枚 + 箱): 留める点の離れの最大 1.5 mm・最後の 2 s に止まる・箱が板の上(1.20 m)。
- 既定 false の physics_*(checked 含む)・physics_lab_impact(_convex)は前のまま通った。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4・t-1585-convex-contact。t-1570-joint-break の先頭から): 起票・実装。LDLᵀ の式を shaders/common へ移し、段取りと尺度を engine/src/sim/physics_object に。
  PhysicsWorld に物の表・(B2)・硬さの止め方。試験 physics_objects。physics_lab との止まり方の比べは未確認(割れがエンジンに無い)。本 4b は T-1586 へ。
