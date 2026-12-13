# T-1637 GPU の物の物理の組の枠を持ち主ごとの固定から池に(工学)

- Status: Done(2026-12-14 wt4 の作業役。ブランチ t-1637-physics-pair-pool・ADR-0649。2026-12-12 wt4 の作業役が T-1602 から分けた)
- 種類: 工学 / PC: 必須(GPU)/ 見積もり: 1〜2 本
- 親: T-1602・T-1627 / 決定: D-468(負荷で遅れることは不具合)・D-428(シミュの手抜きで結果を変えない)/ ADR-0639(GPU の物の物理の固定の数)

## 目的
今は持ち主の物 1 つに枠 slotsPerBody(上限 32)。割れた欠片や山で持ち主 1 つに候補が集まるとあふれる(計器 slotsNeeded に出る)。
組を「持ち主ごとに数える → 前の和で始まりを出す → 埋める」の池に置き、持ち主 1 つの上限を無くす(全体の数だけが残る。全体の数も計器で出す)。

## 道筋
- wt3 の格子(GridCount・GridScan・GridFill)と同じ形を候補の数え・始まり・埋めに使う。CollectCandidates は数える版と書く版に分ける(格子で候補を回すのは 2 回)。
- 枠の番号から持ち主を出している所(slot / g_slotsPerBody。IsLiveSlot・BuildSlot・CollideGeometry・FindPrevious・physics_convex.hlsl・physics_step.hlsl)を、
  組の見出しの bodyA・bodyB と OwnsDynamicPair から出す形か、前の小刻みの始まりの表に替える。前の小刻みの同じ組の探しは持ち主の始まりと数の 2 組で。
- Work Graph の広域の選別(1 グループの出力 256 件)は池と合わない。格子の後に Work Graph の広域の選別を残すかは T-1627 の測りで決まる。
- 新しい結び付けは足せない(ルート署名 63 / 64 語)。u2・u3 の後ろに並べる。

## 完了条件
- [x] 枠の上限なしで 7 場面(impact_rounded 0〜6)・convex_pile 900 ティックが overflow 0(--slots-per-body なし)
- [x] 1000 個の山の費用が前と同じか下がる(docs/perf.md)

## 結果(2026-12-14 wt4 の作業役。ブランチ t-1637-physics-pair-pool。ADR-0649)
- 組は 1 つの池に、持ち主の番号の順・持ち主の中は相手の番号の昇順で置く。小刻みごとに Broadphase(持ち主ごとに数える)→ PairScan(前の和で持ち主の始まり・
  計器・組ごとのパスの間接の引数。1 グループ 1024 スレッド)→ PairFill(池の自分の範囲へ埋め、枠の持ち主を書く)。持ち主 1 つの組の数の上限は無く、池の全体だけ。
- 数える回は小さい番号の 16 個を控え(u3 の格子の後ろ)に昇順で残し、埋める回は控えに収まる持ち主なら写すだけ(上限ではない。収まらない持ち主だけ格子をもう 1 度回る)。
  控え無しで 2 回回ると 1000 個の山で広域の選別が 0.42 → 0.89 ms(2 倍)になった。控えで埋める回 0.44 → 0.005 ms。
- 組ごとのパス(Narrowphase・BuildManifolds・PrepareManifolds・Recollide・UpdateDuals・ConvexNarrowphase・ConvexRecollide)は今の小刻みの組の数の間接の Dispatch。
  引数は u2 の後ろから結び付けの無い引数のバッファへ小刻みごとに写す。組ごとのパスのグループは 16 スレッド(池が詰まっているので 64 だとグループが少なく、
  UpdateDuals が 1 回 34 → 41 µs に延びた。16 で 31 µs)。熱の入口(CollectHeat)は HeatShare が全部読むので池の全部を回す。
- Work Graph の BroadphaseNode は 1 スレッド = 池の枠 1 つ(64 スレッド・出力 1 件)。前の「枠 17 以上は Compute の広域の選別」の切り替えは無くなった。
- 設定 GpuPhysicsOptions::slotsPerBody → pairsPerBody(池 = 物の数 × これ。平均。既定 16 = 前と同じメモリ)。計器 slotsNeeded → pairsNeeded(小刻みの組の数のこれまでの最大)。
  試験の引数 --slots-per-body → --pairs-per-body。gpu_physics_test の「止まり方」の行に「組 最大」を出す。
- 結果は変わらない: 丸めた立方八面体 1000 個の 240 ティックの最後のハッシュ 438a03887671a542(前と同じ)。1000 個の山の組は最大 3774(池 16000)。

### physics_bindings.hlsli に足した・変えた所(wt3 の T-1628 とのマージのため)
- ルート定数の 2 つ目 `g_slotsPerBody` → `g_pairCapacity`(名前だけ。並びと数は同じ)。STATS_SLOTS_NEEDED → STATS_PAIRS_NEEDED(同じ 24 バイト目)。
- IsLiveSlot の前に「組の池」の節(PairStartIndex・PairStart・PairsUsed・PairOther・PairOwner・PAIR_GROUP_THREADS・PAIR_ARGS_*・PAIR_CONVEX_GRID_WIDTH・PairArgsIndex)。
- 書き換え: ManifoldIndex・IsLiveSlot・HeatEntryIndex・FindPrevious・GridHeaderIndex(2 × pairCapacity の後ろ)・InsertCandidate(引数 base・limit)・
  CollectCandidatesAll / InGrid / CollectCandidates(引数 base・limit、候補の数を返す)・CollideGeometry と BuildSlot の持ち主(PairOwner)。NoteSlotsNeeded は消した。
- SolveBodyInGroup・PointContribution・physics_solve6_wave.hlsli の周り(wt3 の T-1628)は触っていない。

## 判断待ち(仮で進めたもの・ユーザー未確認)
- 池の大きさの渡し方: 案 A「物の数 × 平均(pairsPerBody)」(これにした)/ 案 B「全体の数」。作り手から見た違いは設定の書き方だけ
  (A は物の数の違う場面で同じ設定が使える。B は世界の上限を数で決めたい時に分かりやすい)。どちらも pairsNeeded で足りるかを見る。取り消しは欄を 1 つ替えるだけ。

## 上の表を上げたもの
- tools/dxil_alloca/limits.txt の physics_narrowphase 62 → 64(Compute の広域の選別の時だけ走る接触の生成。増えたのは箱どうしの当たり PxCollideBoxes の [8 x i64] が
  31 → 34・[8 x i32] が 9 → 8 = 同じ式のインライン展開の重なりが変わった分。動的な添字の読み書きは足していない。使わない枠を 0 にする分岐を消したのが変わり目と見ている〔未確認〕)。
  ほかの物理のシェーダー(physics_graph 67・physics_recollide 62・build_manifolds 8)は変わらず、新しい PairScan・PairFill は 0。

## wt3 の T-1638(彩色を塗り終わるまで回す・ADR-0653)と当たった所(2026-12-14 wt4 の作業役。T-1638 が先に main に入ったので、この rebase で解いた)
- 文字の衝突(どちらも残す): engine/src/sim/gpu_physics.cpp の SHADER_NAMES・PASS_NAMES の配列(T-1638 は ColorRemaining を、こちらは PairScan・PairFill を足す。配列の数を両方の和に)・
  gpu_physics.h の Pass の enum と GpuPhysicsOptions(こちらは slotsPerBody → pairsPerBody、T-1638 は colorRounds 24 → 8。隣の行)・
  shaders/CMakeLists.txt の物理のパスの foreach の 1 行(末尾に ColorRemaining PairScan PairFill)・
  tests/CMakeLists.txt の impact_rounded 0〜6・impact_box_2・impact_box_2_all_joints(T-1638 は --color-rounds 64 を、こちらは --slots-per-body 32 を外す = 両方外す。コメントも両方)・
  shaders/sim/physics_step.hlsl(T-1638 は ColorRound の後に ColorRemaining を足すだけ。こちらの書き換えとは離れている)。
- 解き方: 配列・enum・foreach は両方を残し、試験の引数は両方外した。意味の衝突は無いと見ている: ColorRemaining は NextColor(入っている組の一覧)だけを読み、組の枠(g_slotsPerBody)を使わない。rebase の後に impact_rounded 0〜6・convex_heap などの GPU の試験で確かめた。
