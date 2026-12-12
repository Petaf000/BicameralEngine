# T-1570 物の物理のジョイントに強さと切れを入れる(最後の力・傷み・切れる)= T-1555 の本 3(工学)

- Status: Doing(2026-12-04 wt4・t-1570-joint-break。t-1556-joint-rows の先頭 104a6b6f から)
- 種類: 工学(置き場は ADR-0605 決定 3、行の形は ADR-0609、傷みの式は design-objects §3.1。どれも Proposed)
- PC: 必須(GPU。gpu_physics_* と physics_*)
- 見積もり: 1 本(2 時間)
- マイルストーン: 25 §9 の列 O(O-5 の GPU 版の土台。親 T-1555)
- 設計: docs/design/25-reset/design-objects.md §3.1・§4 / 決定: D-709・D-739・ADR-0605・ADR-0609 / 試作: tools/physics_lab/avbd_joints.cpp(LoadRatio・UpdateJointDamage)

## 目的(1〜2 行)
エンジンのジョイント(T-1556)に強さを持たせ、最後の力で傷みを進めて切る(試作 O-2 の形を整数に)。
切れた組は次のティックから当たりを取る(D-739)。燃えて弱る・温度で下がる(O-6)と眠ったジョイントの傷み(本 6)の土台。

## 完了条件(チェックできる形で)
- [ ] 傷みの進み: 力の比が θ より下で傷まない・θ と 1 の間で傷みが進んで後から切れる(前触れの秒)・強さ以上でその刻みに切れる(physics_joint_break)
- [ ] 切れる橋(bridge_break): 箱が載る前は切れない・箱で切れる・つながっている間は板どうしの接触が無く、切れた後にできる・2 回の実行で一致
- [ ] GPU = CPU(gpu_physics_bridge_break)・強さの無い場面のハッシュが変わらない(gpu_physics_*・physics_*・gpu_probe_physics*)
- [ ] release で警告 0・dxil_alloca_check・float_check

## 作ったもの
- `PxJoint` に強さと傷みの欄(800 → 888 B): breakForce(引き・押し。A の x の行の力。2^-16 N)・breakShear(A の y・z の行の力の大きさ)・breakTorque(A の y・z の回りの回る力の大きさ。2^-16 N·m)・
  damageThresholdQ16(θ)・damageRateQ16(1/s)・loadRatioQ16(最後の力の比。見る用)・force[6](最後の力)。damage(既にあった欄)は Q16(65536 = 1 = 切れる)。
  場面は `PhysicsSceneJoint` の同じ名前の欄(既定 θ 0.5・速さ 1/s・強さ 0 = 切れない)。
- 最後の力(PxJointRowLastForce): λ の更新(UpdateDuals)の後に行ごと。硬い行は λ、有限の行は 硬さ × C。反復ごとに書き直すので、刻みの終わりには最後の小刻みの最後の本反復の値が残る(試作と同じ所)。パスは増やしていない。
- 傷みと切れ(PxJointDamageStep。刻みの終わりに 1 回): 力の比 = max(引き ÷ 引きの強さ、ずれ ÷ ずれの強さ、曲げ ÷ 曲げの強さ)、どれも 強さ × (1 − d) で割る。
  dd = 速さ × max(0, 比 − θ) / 60(1 刻み)。d ≥ 1 か比 ≥ 1 で PX_JOINT_BROKEN を立て、λ と最後の力を 0 に。CPU は `PhysicsWorld::UpdateJointDamage`(Step の小刻みの後)、
  GPU は新しいパス `UpdateJointDamage`(physics_update_joint_damage.cso。ジョイントの無い場面は記録しない = 前の版とパスの列が同じ)。
- 傷みで柔らかく: 有限の硬さの行は 硬さ × (1 − d)²(PxJointDamagedStiffness。d = 0 で値はそのまま)。硬い行は硬いまま(design-objects §3.1)。
- 切れた後: PxJointIsLive・IsJoined・IsJoinedPair・NeighborOf は本 2 で印を見ている。切れた刻みの次の刻みの初めの接触の探しから、組は当たりを取る。
- 場面 `MakeBridgeBreakScene`(橋と同じ形。柱と板は z の回りだけ自由な蝶番・板どうしに曲げの強さ 400 N·m・1 s で 200 kg の箱)。橋の場面は `MakeBridge` に共通化(bridge は前と同じ値)。
- 試験 physics_joint_break(CPU。傷みの式を決めた力で回す + 切れる橋)・gpu_physics_bridge_break(GPU = CPU)。

## 判断待ち(仮で進めたもの)
- 【エンジン】仮: 強さは「力の単位の 3 つの値」(引き N・ずれ N・曲げ N·m)で持つ。試作は 強さ σ(Pa)× 断面積 A・断面係数 S を持って掛ける。
  作り手から見た違い: 今は場面(作り手)が σA・σA/2・σS を計算して入れる。温度や燃え残りで強さを下げる(design-objects §4。O-6)時は、材料の表と断面を別に持ち、
  刻みごとに 3 つの値を書き直すパスを足す(ジョイントの池は同じ形のまま)。断面を池に持つ形にするかは O-6 で決める(池の大きさとの兼ね合い)。
- 仮: ねじれ(A の x の回り)は力の比に数えない(試作と同じ)。ねじれで切れる物(ひねって折る)が要るなら 4 つ目の強さを足す。
- 仮: 最後の力は「最後の小刻みの最後の本反復」の値だけ(小刻みの間の最大は取らない。試作と同じ)。小刻みを増やした時に短い衝撃の山を見落とすかは本 7 で見る。
- ADR-0609 の仮(有限の行も組の硬さの上限で止める)は、傷みで柔らかくなる向きなので本 3 では効かない。振り子の揺れが速く減る件は本 7 の測りで見る(変更なし)。
- 今夜のユーザーの決定(本体が DECISIONS へ): 1 ティックの目安 4 ms・欠片の当たりは丸めた凸・当たりの式だけ浮動小数点。本 3 はどれにも触れない(当たりの式は変えていない。傷みは整数)。

## 結果
(2026-12-04 wt4・RTX 3070 Ti。release)
- 傷みの式(決めた力): 力の比 0.4 で傷まない・**0.75 で 44 刻み目(0.73 s)に切れた**(力の比 0.750 → 0.996 と上がってから。dd/dt = 0.75/(1 − d) − 0.5 の積分 ≈ 0.7 s と合う)・
  強さ以上でその刻みに切れる・曲げ 50 N·m / 100 N·m で比 0.5 ちょうど・傷み 0.5 で有限の硬さ 1/4。
- 切れる橋(CPU): 箱の前の力の比の最大 0.343(静かな値 0.25 + 初めの揺れ)・**84 刻み目(箱が当たった刻み)に切れた**・つながっている間の板どうしの接触なし・切れた後にできた・
  速さの最大 6.24 m/s(板が蝶番で振れ下がる・箱が落ちる)・2 回の実行で一致。
- GPU = CPU(ビット一致): gpu_physics_bridge_break・pendulum・chain・bridge・stack・pile・mass_ratio・wall・stack_alternative・stack_zero_gravity・pile_moon・pile_rolling・
  pile_gravity_change・stack_max_gravity・gpu_world・gpu_world_reference(強さの無い場面は前と同じハッシュ = 試験の基準のまま通った)。
- CPU: physics_*(checked 含む 16 本)・physics_lab_impact(_convex)・physics_joint_break。dxil_alloca_check(表は変えず通った)・float_check 5 本・archmap --check。release 警告 0。
- 費用: パスは刻みに 1 つ(ジョイントのある場面だけ・ジョイント 1 つに 1 スレッド)。UpdateDuals の後ろのスレッドが有限の行の C を 1 回多く数える。測りは本 7 で。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4・t-1570-joint-break): 起票と実装。PxJoint の強さ・傷み・最後の力、PxJointRowLastForce・PxJointLoadRatio(Of)・PxJointDamageStep・PxJointDamagedStiffness、
  CPU の UpdateJointDamage・GPU のパス UpdateJointDamage、場面 bridge_break、試験 physics_joint_break・gpu_physics_bridge_break。
  1 回目の切れる橋(柱を固めた形)は真ん中が力をほとんど受けず(力の比 0.002)切れなかった → 柱と板を蝶番にした。

## 2026-12-12 本体 41 回目: 判断待ちの答え
- D-761(ユーザー 2026-12-05): ジョイントの強さは両方の書き方を持つ = 今の「引き・ずれ・曲げを断面を掛けた値で直接書く」に加え、「材料の強さ(Pa)を書いてエンジンが断面から計算する」形も持つ → T-1621。
