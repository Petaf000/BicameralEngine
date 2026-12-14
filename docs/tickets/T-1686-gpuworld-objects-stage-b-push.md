# T-1686 新しい世界(GpuWorld)に物を持たせる段 b(押すコマンド・重力の差し替え・--check-physics)

- Status: Doing(2026-12-14 wt6・t-1641b-gpuworld-push。ADR-0660 Proposed・物は今も --new-world-objects の旗の時だけ〔仮・ユーザー未確認〕)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間 × 1 本
- マイルストーン: R-13a の関門(D-750)/ 列 O
- 設計: docs/design/25-reset/design-objects.md・design-rehome.md §3 / 決定: D-750・D-746(物の物理の 1 ティックの目安 4 ms)・D-709(同じ機械・同じ入力で同じ結果)・D-701(押す・解くの結果は常に世界から)/ 親: T-1641(段の表の b)・前: T-1685(段 a = 物の場面を受ける口・刻みの物の段・セーブポイントと早送り。ADR-0659)

## 目的(1〜2 行)
新しい世界の物を押せる(--auto-push・Shift + クリック)・表の環境の重力の差し替えが物に効く・--check-physics(CPU の物理と刻みごとの物のハッシュの突き合わせ)が新しい世界でも動く。

## 完了条件(チェックできる形で)
- [ ] 押すコマンドが物を持つ新しい世界のリングに入り、刻みの単位 0(セルのコマンドの前)で物に当たる。物の無い世界では前と同じく捨てる(ハッシュ不変)
- [ ] 表の差し替えで環境の重力が変わると、その刻みから物の重力が変わる。戻す・写すの表の付け替えでも物の重力が表に従う
- [ ] --check-physics が物を持つ世界だけで CPU の物理を作る(物の無い新しい世界で食い違いを出さない)
- [ ] 窓の試験(新しい世界の版): window_newworld_push_record / _play / _rewind・window_newworld_gravity_reload_record / _play / _rewind が通る(食い違いの行が出ない・再生が一致)
- [ ] 物の無い新しい世界の試験(window_newworld_record / _play・window_replay_newworld_*)・段 a の window_newworld_objects_* が前のまま通る

## メモ・参考
- 作り(ADR-0660):
  - 押す: GpuWorld::TakeFrameCommands が、物を持つ世界だけ WORLD_COMMAND_TYPE_PUSH をそのままリングへ(世界の長さ = 物の座標。箱のセルへ直さない)。
    刻み t の単位 0 の RecordApply の前に、1 スレッドの段 ApplyWorldPushes(shaders/sim/gpu_world_bodies.hlsl)がリングの先頭から刻み t の押すコマンドを番号の順に
    物へ当てる(仮の世界の ApplyPush・CPU の PhysicsWorld::Push と同じ common/physics_push.hlsli の式)。先頭は動かさない。セルの段(木の道 ApplyWorldCommands・
    Pages の道)は押すの型を何もしないで読み飛ばす(木の道: LabCommandCell・LabRegionCommandValid が型で断る / Pages の道: GwpIsPageCommand が断る)。
  - 重力: GpuWorld::RecordTableChange の最後(m_table を替える前)に ChangeObjectsGravity(環境の重力が違えば GpuPhysics::SetGravity)。差し替え(刻み t の単位 0)・
    セーブポイントの表へ戻す・写す元の表へ、の全部がここを通るので、物の重力はいつも今の表の重力(セーブポイントの行に重力を控えなくてよい)。
  - --check-physics: CPU の物理は「仮の世界か --new-world-objects」の時だけ作る(frame_loop.cpp)。押すコマンドが物に当たったら CPU の側で
    「--check-physics: 刻み N の押すコマンドが物 M を押した」をログへ(試験が押すが届いたことを見る)。
- 並走の注意: gpu_world.cpp の差分は 4 か所(押すの素通し・単位 0 の呼ぶ所・RecordTableChange の 1 行・ToGpuWorldBoxCommand のコメント)。中身は gpu_world_objects.cpp。
  wt2(T-1653/T-1654 ページの段 3・4)・wt3・wt4(物の物理の色ごとの解・解き以外のパス)の触る関数は動かしていない(GpuPhysics は公開の関数だけ)。

## 判断待ち(仮で進めたもの)
- 【エンジン】新しい世界に既定で物を持たせるか(ADR-0659 の 1・T-1685 から持ち越し)。作り手から見た違い: 持たせると --new-world --world sample の窓に積み木が入り、
  1 ティックに物の時間が足され、押す・重力の差し替えも効く。ただし**窓はまだ新しい世界の物を描かない**(見えない物を押すことになる)。
  おすすめ(仮で進めた) = 旗(--new-world-objects)のまま。物を描く口(T-1687)が入ってから既定にする(取り消しやすい・見えない物が既定の窓に入らない)。
- 【エンジン】押すの出来事(仮の世界の PROBE_EVENT_BODY_PUSHED = 押した物の番号)を新しい世界の出来事のリストにも出すか。作り手から見た違い: 出すと
  「押した物」をゲームの側(音・UI)が知れる。今は出していない(出来事の並びに型を足す = 土台の共通部分なので自分の都合で足さない)。おすすめ = 描く口(T-1687)と一緒に。

## 作業ログ
- 2026-12-14 wt6: 押す(素通し・押す段)・重力(表に従う)・--check-physics の作る条件・押した物のログ・窓の試験 6 本(+ パッケージの写し 1 本)。
