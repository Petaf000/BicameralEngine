# T-1621 ジョイントの強さを材料の強さ(Pa)と断面から計算する形も持つ(工学)

- Status: Done(2026-12-12 wt4・t-1621-joint-strength-material。ADR-0636 Proposed)
- 種類: 工学
- PC: 必須(physics_* と gpu_physics_*)
- 見積もり: 1 本(2 時間)
- マイルストーン: 25 §9 の列 O(親 T-1555。T-1570 = 本 3 の続き)
- 設計: docs/design/25-reset/design-objects.md §3.1・§4 / 決定: D-761(ジョイントの強さは 2 つの書き方の両方)・D-709・ADR-0605・ADR-0609

## 目的(1〜2 行)
D-761 で、ジョイントの強さを 2 つの書き方で書けるようにする: 今の「引き・ずれ・曲げを断面を掛けた値(N・N・N·m)で直接書く」(T-1570)に加え、
「材料の強さ(Pa)を書き、エンジンが断面(断面積・断面係数)から 3 つの値を計算する」形。温度・燃え残りで強さを下げる O-6 の土台にもなる。

## 完了条件(チェックできる形で)
- [x] 場面の書き方(PhysicsSceneJoint など)で材料の強さと断面を書ける。直接の値と両方書いた時の扱いを決めて ADR に書く
- [x] 材料の強さから出した 3 つの値が、手で計算した σA・σA/2・σS と一致する(CPU の試験)
- [x] 直接書いた場面(bridge_break など)のハッシュが変わらない
- [x] 材料と断面をジョイントの池に持つか、載せる時に計算するか(O-6 で刻みごとに書き直す時の形)をこのチケットに書く
- [x] release で警告 0・physics_*・gpu_physics_bridge_break・dxil_alloca_check・float_check

## メモ・参考
- T-1570 の判断待ち(強さは力の単位の 3 つの値で持つ仮)への答え。試作は σ × 断面積 A・断面係数 S を掛けていた(tools/physics_lab/avbd_joints.cpp)。

## 作ったもの
- `PhysicsSceneJoint::material`(`PhysicsSceneJointMaterial`): strengthPa(σ。Pa)・shearStrengthPa(τ。Pa。0 = σ ÷ 2)・sectionArea(A。2^-40 m²)・sectionModulus(S。2^-48 m³)。
  長方形の断面の手伝い `MakeRectangleJointSection(幅, 高さ)`(A = b h・S は弱い軸 b h min(b, h) ÷ 6)。
- `ResolveJointStrength`(physics_world.cpp): 直接の値はそのまま / 材料の形は 引き σA・ずれ τA(既定 σA/2)・曲げ σS を 128bit の積で(0 の方へ切る・0 に切れたら 1)。
  書き間違い(負・欠け・両方・int64 に収まらない)は理由の文を返し、`MakePhysicsJoint` が std::invalid_argument で投げる(CPU の世界と GPU の Create が同じ関数を通るので GPU = CPU の値は作りで同じ)。
  GPU のコード・PxJoint(888 B)・パスは変えていない。
- 場面 `bridge_break_material`(切れる橋の真ん中を σ 3.2 MPa・板の断面 30 × 5 cm で書く: 引き 47995.8 N・ずれ 23997.9 N・曲げ 399.959 N·m)。
- 試験 physics_joint_strength(CPU)・gpu_physics_bridge_break_material(GPU = CPU)。

## 決めたこと(ADR-0636 = 強さは直接の値か材料と断面のどちらか一方で書き、載せる時に 3 つの値に直す。Proposed)
- 両方書いたら書き間違いで止める(黙ってどちらかを使わない)。材料の形は σ・A・S が全部要る(ある向きで切れないなら直接の値の形で 0)。
- 材料と断面はジョイントの池に持たず、載せる時に計算する。O-6(温度・燃え残りで強さが下がる)では、ジョイントごとの「材料の番号と断面(16 B)」の別のバッファと、
  3 つの値をティックごとに書き直すパスを足す(池の形は変えない)。形を決めるのは O-6 のチケット。

## 判断待ち(仮で進めたもの)
- 【エンジン】仮: 両方書いたら止める(おすすめ)。作り手から見た違い: 代わりに「直接の値が向きごとに勝つ」にすると、材料で書いて 1 つの向きだけ直接上書きできるが、どの値が効いているかが場面から読みにくい。止める方が後から緩めやすい。
- 【エンジン】仮: 曲げの断面係数は 1 つ(弱い軸)。作り手から見た違い: 縦と横で曲げの強さが違う梁(板を寝かせた・立てた)を 1 つのジョイントで表せない。要るなら y・z の回りの強さを分ける(4 つ目の強さ。T-1570 のねじれの仮と一緒に)。

## 結果
(2026-12-12 wt4・release)
- 手の計算: σ 40 MPa・12.5 cm 角で 引き 625000.0 N・ずれ 312500.0 N(ビット一致)・曲げ 13020.833 N·m(σS を同じ整数で手で計算した値とビット一致)。τ 10 MPa で 156250 N。
- 書き間違い 6 通り(直接の値が負・材料が負・断面係数が欠け・σ が欠け・両方・桁あふれ)が理由の文で止まり、PhysicsWorld を作ると std::invalid_argument。
- 材料で書いた橋: 箱の前の力の比の最大 0.343・84 刻み目に切れた(bridge_break と同じ刻み)・出した値を直接書いた橋とハッシュ 91af7d34e6e2a344 で一致・2 回で一致。
- CPU: physics_*(checked 含む 18 本)・physics_lab_impact(_convex)・float_check 5 本・dxil_alloca_check・archmap --check。release 警告 0。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-12 本体 41 回目: 起票(D-761)。
- 2026-12-12(wt4・t-1621-joint-strength-material): ResolveJointStrength・PhysicsSceneJointMaterial・MakeRectangleJointSection・場面 bridge_break_material・試験 physics_joint_strength・
  gpu_physics_bridge_break_material・ADR-0636。GPU のコードと PxJoint は変えず、載せる時(MakePhysicsJoint)に計算する形にした。
