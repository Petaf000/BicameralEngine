# T-1555 物の物理の GPU 版: エンジンの physics_step にジョイント・物の連立・転がりの抵抗・スリープを入れる(工学)

- Status: Doing(2026-12-04 wt4・t-1555-physics-step-joints: 本 1 = 転がりの抵抗〔D-740〕を入れた。本 2 から下の表の順)
- 種類: 工学(形は ADR-0586・0591・0594 で決まっている。置き場は ADR-0605 Proposed)
- PC: 必須(GPU。gpu_physics_* と physics_*)
- 見積もり: 7 本(1 本 2 時間)
- マイルストーン: 25 §9 の列 O(O-5 の GPU 版の土台。T-1492 の残りの前提)
- 設計: docs/design/25-reset/design-objects.md §1.2・§1.4・§7 / 決定: D-709・D-734・D-736・D-739・D-740・ADR-0586・ADR-0591・ADR-0594・ADR-0602・ADR-0605 / 洗い出し: docs/inbox/design-foundation-gaps.md §2 の D-1〜D-3・D-5

## 目的(1〜2 行)
tools 側の試作(physics_lab・object_direct_gpu・impact_split_gpu)でしか動かないジョイント・物の連立 (B2) を、エンジンの物の物理(CPU の手本 PhysicsWorld と GPU の physics_step)に入れる。
転がりの抵抗(D-740)・スリープ(D-2)・物の表(D-3)の置き場もここで決めて入れる(ADR-0605)。割れた欠片の 7 場面を GPU で通す(T-1492 の残り)の前提。

## 完了条件(チェックできる形で)
- [x] 本 1: 転がりの抵抗を材料の値で(係数 0 = 前の版とビット一致・係数 > 0 で CPU と GPU がビット一致・傾けた柱の試験)
- [x] 本 2(T-1556 = docs/tickets/T-1556-joint-rows.md・ADR-0609。ブランチ t-1556-joint-rows)
- [x] 本 3(T-1570 = docs/tickets/T-1570-joint-break.md。ブランチ t-1570-joint-break)
- [ ] 本 4〜7(下の表)
- [ ] どの本も: 既定の値で前の版と同じハッシュ(gpu_physics_*・physics_*・gpu_probe_physics*)・CPU と GPU がビット一致(D-709 の後も、この票の間は保つ)・release で警告 0・dxil_alloca_check・float_check

## 本の分け方(1 本 2 時間まで。順に)
| 本 | 中身 | 合格 | 置き場(ADR-0605) |
|---|---|---|---|
| **1(済)** | 転がりの抵抗(D-740・gaps D-5): 塊の材料の値 + 接触点ごとに転がりの行 2 本 | 係数 0 でハッシュが変わらない・pile + 係数 0.1 で GPU = CPU・傾けた柱が係数 0 で倒れ 0.5 で立つ | PxBody.rollingResistanceQ16(材料の表まで)・PxManifold.rollingQ16 |
| **2(T-1556)** | ジョイント(gaps D-1 の半分): 池・塊ごとの一覧・6 行(留める点 3 + 回り 3。AVBD の有限の硬さ)を物ごとの 6×6 に足す・λ と硬さの更新・彩色の隣・D-739(直接つながった組の接触を作らない) | 振り子・鎖 10 個・板 2 枚の橋で GPU = CPU・2 回の実行で一致・ジョイント 0 の場面のハッシュが変わらない | ジョイントの池(96 B 目安)+ 塊ごとの一覧(incident と同じ形)|
| **3(T-1570)** | ジョイントの強さと切れ: 傷み u16・最後の力と回る力・強さを超えたら切る(切れた組は次のティックから接触を作る) | 橋に重りで切れる・切れた後に当たる | ジョイントの池の中 |
| 4 | 物の表(gaps D-3)と物の連立の CPU の手本: 物の見出しに 3 つ・作業の語の一時の池・(B2)(分解 1 回 + 反復ごとの代入・増えは小刻みの終わり)を PhysicsWorld に | physics_lab の `--refactor-every 0 --defer-penalty 1` と同じ止まり方(許容誤差つき。D-709)・物 0 の場面のハッシュが変わらない | 物の見出し 64 B・作業の語の池 |
| 5 | 物の連立の GPU: 右辺 + 代入の 1 パス・lanes96・色の解きと Jacobi で重ねる(ADR-0594) | GPU = CPU(本 4)・1 ティックの ms(物の数 10/30/100) | — |
| 6 | スリープ(gaps D-2): 島の印・静かなティック・全部スリープでパスを述語で飛ばす・起きる条件(触れた・衝撃・押す) | stack が止まった後の 1 ティックが 0.05 ms 以下(仮)・起きて GPU = CPU | 塊のスリープの欄 8 B・眠った接触は持ち主の枠に印 |
| 7 | 1 ティックの測り(ウェイク中の塊 数百〜数千。ジョイント・物の連立・転がり込み)→ docs/perf.md・Q225 の材料 | 表 | — |
- 答え待ちに依らない: 当たりの形(Q221 丸めた凸・Q227 float の例外)と目安(Q225 2 ms / 4 ms)は本 1〜7 のどれも変えない。当たりの形(gaps D-4)と材料の表(転がりの係数の移し先)は答えの後の別の本。
- 割れ(O-4 の分け直し・衝撃の記録)をエンジンに入れるのは本 2〜5 の後(T-1492 の残りと一緒に司令塔が切る)。

## メモ・参考
- 今のエンジンの物理: 直方体だけ・PxBody 464 → 472 B(本 1)・接触点 368 → 560 B(転がりの行 2 本)・組 3016 → 4552 B。GPU の点の枠は物 1 つ 16 組 × 8 点 × 2 で 72 KB(前 48 KB)。組の縮小(design-objects §1.2 の 256 B)は本 4 の後に別の本で。
- 転がりの行の形(本 1): 軸 = 接触点の接線 2 本・J = ±腕 × 軸(向きの行は 0)・C の初め 0(刻みの中で回る分に逆らう)・上限 = 係数 × |λ法線| を点ごと(和は c Σ|λn|)・腕 = 動く物の |重心 → 接触点 · 法線|(両方動くなら短い方)。
  硬さの下限・上限・増え方・引き継ぎは接線の行と同じ(PxDecayPenalty・β)。係数 0 の組は 6×6 にも λ の更新にも入れない。熱の入口の仕事(PxContactPointWork)にも入る(転がりで失った分は熱へ)。

## 判断待ち(仮で進めたもの)
- 【エンジン】仮: 転がりの行は接線の軸の回り 2 本だけ(法線の回り = その場で回る〔スピン〕の抵抗は入れない)。箱の角で立った物の傾きにも同じ抵抗が効く(係数 0.5 で 20° 傾けた柱が立ったまま)。
  作り手から見た違い: 係数を大きくすると、丸い物が止まるだけでなく、角で立った物も倒れにくくなる。分けるなら「丸めた凸の丸めの部分の接触だけ転がりの行を付ける」形が要る(Q221 の答えの後)。実際の材料の係数(0.001〜0.05 ほど)では傾きへの効きは小さい。
- 組の係数は両方の大きい方(仮。柔らかい方の材料が効く)。

## 結果(本 1。2026-12-04 wt4・RTX 3070 Ti)
- 係数 0 で前の版と同じ: physics_*(checked 含む)・gpu_physics_stack/mass_ratio/pile/wall/stack_alternative が通った(CPU と GPU がビット一致・止まり方の合格)。
- 係数 > 0: gpu_physics_pile_rolling(全部 0.1)で GPU と CPU がビット一致。physics_rolling: 20° 傾けた柱の 3 s 後の向き(四元数 z)が係数 0 で 759250566(= 90° 倒れた)・係数 0.5 で 186453673(20° のまま・速さ 0)。
- **1 ティックの費用(gpu_physics_test --profile・pile 1800 ティック)**: 係数 0 で 2.574 ms(T-1524 の 2.655 ms と同じ程度)・**係数 0.1 で 3.061 ms(+0.49 ms・+19 %)**。
  ほとんどが SolveColor(1.724 → 2.156 ms・1 回 9.8 → 12.3 µs。点ごとの行が 3 → 5 本)。使う色の最大 4 → 5(止まり方が変わって積み方が変わる)。食い込みの最大 5.9 → 1.0 mm・最後の速さ 0。
  → 転がりの抵抗を持つ材料が多い場面では物の物理が約 2 割重い(Q225 の 2 ms / 4 ms の見積もりに足す)。転がりの行を「丸めた凸の丸めの接触だけ」にすれば箱どうしの組では 0 になる(判断待ちの項)。
- 寄り道: 行の回し(5 本)を DXC が開かず alloca が増えた → FX_UNROLL で開いたら、物理のシェーダーの alloca が前より減った(solve_color 27 → 16・graph 83 → 71・update_duals 12 → 0・prepare_manifolds 12 → 0・collect_heat 10 → 0・narrowphase 65 → 62。limits.txt を下げた)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4・t-1555-physics-step-joints): 起票。置き場と順を ADR-0605(Proposed)に。本 1 = 転がりの抵抗(PxBody.rollingResistanceQ16・PxManifold.rollingQ16・接触点の行 5 本・PxRollingArm・PxLinearizeRollingRow・PxRowBoundsOf)。
  試験 physics_rolling(CPU)・gpu_physics_pile_rolling(GPU = CPU)を足した。
- 2026-12-04(同): FX_UNROLL(alloca が減った)・結果(pile 係数 0.1 で +0.49 ms)を perf.md に。rebase main の後に release 警告 0・dxil_alloca_check・float_check_*・physics_lab_impact(_convex)・physics_*・gpu_physics_*(12 本)・gpu_world(_copy・_reference)・gpu_probe_physics(_compute)が通った。次は本 2(ジョイント)。
- 2026-12-04(wt4・t-1556-joint-rows): 本 2 = T-1556(ジョイント。ADR-0609)。2 時間を超えたので本 3 は次の作業役へ。
  本 3 の引き継ぎ: PxJoint に flags(PX_JOINT_BROKEN)と damage(u32。今は 0)の欄・IsJoined / IsJoinedPair / IsJointLive / NeighborOf が切れたジョイントを飛ばす所までは入れてある。
  残り = 最後の力(硬い行は λ、有限の行は k C を UpdateVelocity の前の反復の値で)を池に足す・傷みと切れを刻みの終わりに(試作 avbd_joints.cpp の LoadRatio・UpdateJointDamage を整数に)・
  強さ(断面積・断面係数・強さ)の欄・切れた組が次のティックから接触を作る試験(橋に重り)。池が 800 B を超えるので static_assert と GPU の u16 の大きさを直す。
- 2026-12-04(wt4・t-1570-joint-break): 本 3 = T-1570(強さ 3 つ・θ・傷みの速さ・最後の力。刻みの終わりの PxJointDamageStep・GPU のパス UpdateJointDamage・切れる橋)。
  強さは力の単位の 3 つの値で持つ(仮。断面と材料の表から書き直すのは O-6)。本 4 以降へ: 今夜の決定(欠片は丸めた凸・転がりの抵抗は丸めた凸の接触だけ・当たりの式だけ浮動小数点・1 ティック 4 ms)は本 3 では触れていない。
