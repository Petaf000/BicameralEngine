# T-1556 物の物理のエンジンにジョイントを入れる(行・池・彩色・D-739)= T-1555 の本 2(工学)

- Status: Doing(2026-12-04 wt4・t-1556-joint-rows)
- 種類: 工学(置き場は ADR-0605、行の形は ADR-0609。どちらも Proposed)
- PC: 必須(GPU。gpu_physics_* と physics_*)
- 見積もり: 1 本(2 時間)
- マイルストーン: 25 §9 の列 O(O-5 の GPU 版の土台。親 T-1555)
- 設計: docs/design/25-reset/design-objects.md §3.1 / 決定: D-709・D-734・D-739・ADR-0605・ADR-0609 / 洗い出し: docs/inbox/design-foundation-gaps.md §2 の D-1

## 目的(1〜2 行)
tools の試作(avbd_joints.cpp)にしかないジョイントを、エンジンの物の物理(CPU の手本 PhysicsWorld と GPU の physics_step)に入れる。
D-739: 直接ジョイントでつながった組だけ当たりを取らない(曲がって自分に触れたらぶつかる)。

## 完了条件(チェックできる形で)
- [ ] 振り子・鎖 10 本・板 2 枚の橋(箱を落とす)で GPU = CPU(gpu_physics_pendulum / chain / bridge)・2 回の実行で一致
- [ ] CPU で留める点が離れない・振れる・橋が箱を支えて止まる(physics_joints)
- [ ] ジョイント 0 の場面のハッシュが変わらない(gpu_physics_*・physics_*・gpu_probe_physics*)
- [ ] release で警告 0・dxil_alloca_check・float_check

## 作ったもの
- 置き場(ADR-0605 決定 3): `PxJoint`(shaders/common/physics_step.hlsli。1 つ 800 B: 両端・留める点・休む時の向きの差・行の硬さ 6・β・硬さの範囲・腕・初めの誤差 6・行 6 本)。
  GPU はジョイントの池 u16 と物ごとの一覧 u17(先頭が数 + PX_GPU_MAX_JOINTS_PER_BODY = 8 個。incident と同じ形。動く物だけ。初めに BuildJointLists で 1 回作る。足りなければ overflow 16)、初めのジョイント t2。
  ルート署名 61 / 64 語(UAV 18・定数 17・リング・SRV 3)。CPU は `PhysicsWorld::m_joints`・`m_bodyJoints`。場面は `PhysicsScene::joints`(`PhysicsSceneJoint`)。
- 行(ADR-0609): 留める点 3 + 回り 3(A の向きの軸)。小刻みの初めに線形化(PxPrepareJoint)・接触の探し直しの反復で今の推定の姿勢で線形化し直す(PxRelinearizeJoint)。
  回りの行は腕(動く物の外接球の半径の小さい方)を掛けた長さの行。硬さ 0 = 自由・PX_JOINT_HARD = 硬い(λ と β の増え)・正 = 有限の硬さ(弾性。λ なし)。
- 物ごとの 6×6: 接触の行に続けてジョイントの行(GPU は 1 グループの 64 スレッドを ジョイント 8 つ × 8 レーン〔行 6 本〕に割る)。
  λ と硬さの更新は UpdateDuals、線形化は PrepareManifolds・Recollide の、どれも枠の後ろのスレッド(パスは増やしていない。初めの BuildJointLists だけ新しい)。
- 彩色: 隣 = 接触の相手 + ジョイントの相手(ジョイント 1 つ = 隣 1 つ。CPU の DynamicNeighbors と GPU の NeighborCount/NeighborOf)。
- D-739: `PhysicsWorld::IsJoined`・`IsJoinedPair`(CollectCandidates。Work Graph の広域の選別も同じ関数)。切れたジョイント(本 3)は当たりを取る。
- 場面: MakePendulumScene・MakeChainScene・MakeBridgeScene(physics_scene.h)。試験 physics_joints(CPU)・gpu_physics_pendulum / chain / bridge(GPU = CPU)。

## 判断待ち(仮で進めたもの)
- (ADR-0609。作り手から見た違いは小さい)ジョイントの行を接触と同じく線形化する形にした(試作は毎回今の姿勢で求め直す)。代わりに接触の探し直しの反復で 1 回線形化し直す。
- 有限の硬さの行も組の硬さの上限(軽い方の M/h² × 2^20)で止める(整数の 6×6 の桁を守るため)。

## 結果
(2026-12-04 wt4・RTX 3070 Ti。physics_test joints の値は CPU。GPU は gpu_physics_pendulum / chain / bridge で CPU とビット一致・2 回の実行で一致)
| 場面 | 留める点の離れ 最大(最後の 2 s)| 速さ 最大 | ほか |
|---|---|---|---|
| 振り子(1 m・10 kg)| 0.02 mm(0.01)| 4.76 m/s | 最初の振れで x = −0.955 m まで。2 s 以降の高さの最大 2.52 m(初め 3.0 m)|
| 鎖 10 本 | 5.02 mm(1.11)| 13.6 m/s | 色 2 |
| 橋(板 2 枚 + 30 kg の箱)| 1.78 mm(0.00)| 3.76 m/s | 箱が板の上 1.200 m で止まる(最後の 2 s の速さ 0)・色 2 |
- 途中の線形化し直し(PxRelinearizeJoint)の前は、振り子 5.01 mm・鎖 45.4 mm(1 小刻みの回りの 2 次の分。5 m/s で r(ωh)²/2 ≈ 3.5 mm)。入れて 1/250・1/9。
- **気づき(⑤ の場面で見る)**: 振り子の振れ幅が速く減る(10 s で高さの振れが約半分。implicit Euler の AVBD の散逸。線形化し直す前は 2 s 以降の最大 2.80 m だった = 留める点を厳しく守るほど減りが増えた)。
  作り手から見た違い: 吊った物・鎖の揺れが早く収まる。減らすなら小刻みを 2 に・反復を増やす(費用は本 7 で)。
- ジョイント 0 の場面: physics_*(checked 含む)・gpu_physics_*(17 本)・gpu_probe_physics(_compute)・gpu_world(_copy・_reference)・image_probe_slice(_capture)・physics_lab_impact(_convex)が通った(計算は前と同じ。基準の画像もそのまま)。
- alloca: ジョイントの行で physics_solve_color 16 → 17・physics_graph 71 → 73 に増えた → PxAddRow(physics_solver.hlsli)の回しを FX_UNROLL で開いて 11・67 に減った(limits.txt を下げた)。
  physics_prepare_manifolds・update_duals は 0 のまま。新しい physics_build_joint_lists も 0。
- bench のファイルには触っていない(wt6 の T-1547 と重ならない)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4・t-1556-joint-rows): 起票と実装。PxJoint・PxPrepareJoint・PxRelinearizeJoint・PxAddJointRow・PxUpdateJointRowDual(physics_step.hlsli)、GPU の u16・u17・t2・BuildJointLists、
  彩色の隣・D-739 の IsJoined / IsJoinedPair、場面 3 つと試験 physics_joints・gpu_physics_pendulum / chain / bridge。ADR-0609(行の形)。次は本 3(強さと切れ)。
