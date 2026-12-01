# T-1405 世界の口 sim::World の型と、仮の世界の包み ProbeWorld(付け替えの列 R-1)

- Status: Done(wt2 2026-12-01。ブランチ t-1404-r0-r1)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分の一部(R-0 = T-1404 と同じ回)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §2.1・§3(R-1)/ 決定: D-726・ADR-0547 / 次: T-1406(R-2)

## 目的(1〜2 行)
窓・写し・指標・重さの見張りが世界の作りを知らずに使う口 `sim::World`(名前は仮)の型を置き、仮の世界(ProbeSim)をその裏に入れる包みを作る。
中身は変えない。frame_loop を口へ組み替えるのは R-2〜R-5。

## 完了条件(チェックできる形で)
- [x] engine/src/sim/world_port.h(GPU を知らない値の型: 刻みの要約・出来事・読み戻し・表の差し替え・見る体積・問い合わせの型)と world_port.cpp(見る体積の点 ↔ セル)
- [x] engine/src/sim/world.h(口 `World` と `WorldFrameInput`・`WorldExtractContext`)
- [x] engine/src/sim/probe_world.h / .cpp(`ProbeWorld`: ProbeSim を呼ぶだけ + 型の写し替えの自由関数)
- [x] tests/world_port_test.cpp(ctest world_port。要約・出来事・読み戻し・見る体積・表の差し替えの写し替え。GPU なし)
- [x] アーキテクチャ図に worldport のノードと辺(archmap --check)
- [x] ビルドが通る・world_port が通る・窓の試験のハッシュ列が変わらない(frame_loop を触っていないので変わりようがない。確かめは下の作業ログ)

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): design-rehome §2.1 の形で型と包みを置いた。口に載らない仮の世界だけの道具(覗き窓・面に沿っての印・トレース・伝導のカウンタ・物理の突き合わせ)は
  移る間の出口(`Probe()`・`LastProbeReadback()`・`SetProbeExtractHook()`)に分けた。出来事の場所は世界の mm(セルの中心)、元の語は `detail` に残す(ログを変えない)。
- 2026-12-01(wt2): シミュのソースの検査(source_float_check)が変数名 `half` を HLSL の型として拒んだ → 名前を変えた(シミュの C++ で half・float・double という名前を使わない)。

## 判断待ち(作り手から見た違い)
- なし(口の名前 `sim::World`・問い合わせを関数でなく型だけ置いたのは一旦の決定。問い合わせの関数は R-8b・R-9 で使う形が決まってから足す)。

## 分けたもの
- T-1406: R-2(frame_loop の投げる・読み戻す・重さの見張り・tick_cost を口へ)。
