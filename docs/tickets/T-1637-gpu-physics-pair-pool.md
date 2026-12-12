# T-1637 GPU の物の物理の組の枠を持ち主ごとの固定から池に(工学)

- Status: Todo(2026-12-12 wt4 の作業役が T-1602 から分けた。**wt3 の T-1627〔広域の選別を一様な格子のハッシュに〕のマージの後**)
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
- [ ] 枠の上限なしで 7 場面(impact_rounded 0〜6)・convex_pile 900 ティックが overflow 0(--slots-per-body なし)
- [ ] 1000 個の山の費用が前と同じか下がる(docs/perf.md)
