# T-1641 R-13a の関門 2: 物の物理(積み木・押す・重力)を新しい世界(GpuWorld)に入れる(親の票・分けてから配る)

- Status: Todo(2026-12-12 wt2 が T-1639 の関門の確かめから起票。**大きい = 司令塔が段ごとに番号を振って配る**)
- 種類: 工学
- PC: 必須
- 見積もり: 未確認(2 時間 × 3〜4 本の見込み・未確認)
- マイルストーン: R-13a の関門(D-750)/ 列 O
- 設計: docs/design/25-reset/design-objects.md・design-rehome.md §3 / 決定: D-750・D-746(物の物理の 1 ティックの目安 4 ms)・D-701(押す・解くの結果は常に世界から)

## 目的
GpuWorld に物(GpuPhysics)を持たせ、窓の既定の世界を替えても「積み木が倒れる・押せる・重力の差し替えが効く」が残るようにする(T-1639 の関門の 4)。

## 今の穴(2026-12-12)
- GpuWorld は GpuPhysics を持たない(engine/src/sim/gpu_world*.cpp に physics の参照 0)。物の場面(MakeLayoutPhysicsScene)は古い世界(ProbeSimOptions::physicsScene)だけが受ける。
- 押すコマンドは ToGpuWorldBoxCommand で「無し」。`--auto-push`・`--check-physics`・重力の差し替え(window_gravity_reload)は古い世界だけ。
- 物の物理の本体(ジョイント T-1556・切れ T-1570・丸めた凸の当たり T-1591・材料の強さ T-1621)は進んでいるが、GpuWorld の刻みとは別の器。
- wt3(T-1627 = 1000 個 11.18 ms → 4 ms)・wt4(T-1602 = GPU の固定の数のあふれ)が同じ物理のコードを触っている → 段 a はそれらのマージの後に配るのがおすすめ。

## 段の分け方(おすすめ)
| 段 | 中身 | 合格 |
|---|---|---|
| a | GpuWorldOptions に物の場面を受ける口・刻みの単位 1 に物の段(物の無い場面は 0 パス = ハッシュ不変)・物の状態をセーブポイントと早送りへ | 物の無い window_newworld_* のハッシュ不変・物の場面の新しい世界の record/play 一致 |
| b | 押すコマンド(--auto-push)・重力の差し替え(window_gravity_reload の新しい世界の版)・--check-physics | 新しい世界の版の窓の試験が一致 |
| c | 物とセルの間(物がセルを押す・燃える物の熱)= 古い世界にある分だけ。**2026-12-12 本体(T-1648・ADR-0643)**: 木の RxCell に向けて作らず、T-1648 の段 4(T-1654 = 温度の伝導 + スリープ)の後にページの上で作る(作り直しを避ける)。段 a・b はページの移しと並べてよい | 古い世界と同じ現象が窓で起きる(許容誤差・D-709) |

## 作業ログ
- 2026-12-12 wt2: T-1639 から起票(コードなし)。
- 2026-12-14 wt6: 段 a を T-1685(docs/tickets/T-1685-gpuworld-objects-stage-a.md・ADR-0659)として作った(ブランチ t-1641a-gpuworld-objects)。
- 2026-12-14 wt6: 段 b を T-1686(docs/tickets/T-1686-gpuworld-objects-stage-b-push.md・ADR-0660 = 押すはリングを素通しで単位 0 に物へ・物の重力は今の表に従う)として作った(ブランチ t-1641b-gpuworld-push)。新しい世界の物を描く口は T-1687 に分けた(段の表の外・Todo)。
