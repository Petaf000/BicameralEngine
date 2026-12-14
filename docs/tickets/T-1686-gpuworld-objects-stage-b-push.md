# T-1686 新しい世界(GpuWorld)に物を持たせる段 b(押すコマンド・重力の差し替え・--check-physics)

- Status: Done(2026-12-14 wt6・t-1641b-gpuworld-push。ADR-0660 Proposed・物は今も --new-world-objects の旗の時だけ〔仮・ユーザー未確認〕)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間 × 1 本
- マイルストーン: R-13a の関門(D-750)/ 列 O
- 設計: docs/design/25-reset/design-objects.md・design-rehome.md §3 / 決定: D-750・D-746(物の物理の 1 ティックの目安 4 ms)・D-709(同じ機械・同じ入力で同じ結果)・D-701(押す・解くの結果は常に世界から)/ 親: T-1641(段の表の b)・前: T-1685(段 a = 物の場面を受ける口・刻みの物の段・セーブポイントと早送り。ADR-0659)

## 目的(1〜2 行)
新しい世界の物を押せる(--auto-push・Shift + クリック)・表の環境の重力の差し替えが物に効く・--check-physics(CPU の物理と刻みごとの物のハッシュの突き合わせ)が新しい世界でも動く。

## 完了条件(チェックできる形で)
- [x] 押すコマンドが物を持つ新しい世界のリングに入り、刻みの単位 0(セルのコマンドの前)で物に当たる。物の無い世界では前と同じく捨てる(ハッシュ不変)
- [x] 表の差し替えで環境の重力が変わると、その刻みから物の重力が変わる。戻す・写すの表の付け替えでも物の重力が表に従う
- [x] --check-physics が物を持つ世界だけで CPU の物理を作る(物の無い新しい世界で食い違いを出さない)
- [x] 窓の試験(新しい世界の版): window_newworld_push_record / _play / _rewind・window_newworld_gravity_reload_record / _play / _rewind が通る(食い違いの行が出ない・再生が一致)
- [x] 物の無い新しい世界の試験(window_newworld_record / _play・window_replay_newworld_*)・段 a の window_newworld_objects_* が前のまま通る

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
  release ビルド警告 0(20261214-020847-build)。試験:
  - 20261214-022417-test: window_newworld_push_record / _play / _rewind。刻み 34 の押すコマンドが物 6(11 個のうち)に当たり、--check-physics の食い違い 0・
    再生 122 / 122 一致・刻み 41 → 0 へ戻して 163 一致。
  - 20261214-022503-test: window_newworld_gravity_reload_copy / _record / _play / _rewind + 段 a の window_newworld_objects_* 4 本。差し替えは刻み 34(重力 1620000 µm/s²)・
    --check-physics の食い違い 0・再生 64 / 64・戻す試験は刻み 41(差し替えの後)→ 0 へ戻り、物の重力が地球(9806650)へ戻ってから足し直した差し替えでまた月 = 105 一致
    (戻す時に物の重力が表と一緒に戻る道も通った)。
  - 20261214-022751-test: dxil_alloca_check・float_check_* 5・gpu_world・gpu_world_copy・window_newworld_record / _play / _rewind・window_replay_newworld_record / _play。
  - 物の無い新しい世界のハッシュ不変: main のビルドが記録した window_newworld.bcreplay をこのブランチのビルドで再生して 349 / 349 一致(20261214-023120-run)。
  - 時間(温まった時・RTX 3070 Ti・2026-12-14): window_newworld_objects_record 4.2 秒(段 a の rebase 直後は 549 秒・その前は 37 秒)・gpu_world 10.9 秒(同 349 秒)・
    window_newworld_push_record 11.0 秒。段 a の遅さはシェーダーが変わった直後の冷たいキャッシュ(物の物理の Work Graph の初回の作成など)と見てよい = D-468 の不具合ではない
    (同じ版を 2 回目に流すと戻る。冷たい時の内訳は未確認。今回はシェーダーを足した直後の 1 回目でも 11 秒 = 物の物理の Work Graph は変えていないので冷えなかった)。
  - 20261214-023345-test(仮の世界の回帰): window_replay_record・window_gravity_reload_copy / _record / _play は通った。window_replay_play(仮の世界・
    --sim-load 400000 --sim-split 3)が「再生: OK 113 / 113」を出した後に終わらず 241 秒で時間切れ → 1 本だけ流し直すと通った(20261214-024314-test・42.9 秒)。
    この票の変更は仮の世界の道に触れない(frame_loop は --check-physics の作る条件と押した物のログだけ)ので、終わる時に止まる揺らぎと見る(司令塔へ・未調査)。
- 2026-12-14 wt6: main(77626dd9 = T-1685 段 a・T-1654 ページの段 4a・T-1659・T-1629 のマージの後)へ rebase(衝突なし)。release ビルド警告 0(20261214-024749-build)・
  試験(20261214-025737-test・20261214-030015-test): dxil_alloca_check・float_check_* 5・window_newworld_push_* 3・window_newworld_gravity_reload_* 4・
  window_newworld_objects_* 4・gpu_world・window_newworld_record / _play が通った。archmap --check OK(関数は動かしていない)。
