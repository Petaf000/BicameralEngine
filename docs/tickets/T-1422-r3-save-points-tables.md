# T-1422 保存点・戻す・表の差し替え・作り直し・編集の状態を世界の口の操作へ(付け替えの列 R-3)

- Status: Done(wt2 2026-12-01。ブランチ t-1422-r3)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(未確認。frame_loop の 2113〜2660 行あたりの束 + table_hot_reload)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(元に戻す・差し替えの行)・§3(R-3)/ 決定: D-726・ADR-0547 / 前: T-1406(R-2)/ 次: R-4a

## 目的(1〜2 行)
frame_loop の保存点・戻す・表の差し替え・作り直し・編集の状態(CreateSavePoints・PrepareRewind・SaveSlotFor・TakeTableSwaps・Remap・Rebuild)が、
ProbeSim でなく `sim::World` の操作だけを使う。仮の世界は `ProbeWorld` の裏のまま(中身は変えない)。

## 完了条件(チェックできる形で)
- [x] frame/table_hot_reload の `TakeSwaps` が `std::vector<sim::WorldTableSwap>` を返す(m_frameTableSwaps も。SubmitSim の写し替えのループを消す)。NotePhysicsCheckGravity も同じ型
- [x] 保存点の大きさのログ(`SavePointBytes`)を口へ(`World::SavePointBytes()` を足すか、ログを口の外へ)
- [x] 戻す時の覗き窓の表(`SavePointChangesTable` / `SavePointTable` → `m_peek.RewindTables`)は覗き窓ごと口の外(D-724 で止める)。`m_probe->Probe()` のままでよいか、口に「保存点の境界の表」を足すかを決める
- [x] 作り直し(RequestRebuild・CreateRebuiltParts)と WorldCopyFactory が作る世界も `ProbeWorld` の包みで作る(今は写しの早送りが ProbeSim を直に作る = R-8b と一緒でもよい)
- [x] **合格: window_place_*・window_hot_reload_*・window_mixer_*・window_rebuild_*・window_play_table_* のハッシュ列が前と同じ**(T-1406 と同じやり方: 先に main のビルドで記録した再生ファイルを控え、新しいビルドで再生して全部一致)

## 引き継ぎ(T-1406 の作業役から)
- R-2 で口に既にある操作は付け替え済み: CheckTableSwap・Table・CreateSavePoints・SavePointTick・DiscardSavePointsAfter・ViewTarget・NextApplyTick・FreeCommandSlots・UnitsPerTick。
- frame_loop に残った `m_probe->Probe()`: ConductStatsLayout・Physics(統計の行)・SavePointBytes・SavePointChangesTable / SavePointTable・SetTraceFilter・m_worldCopy.Update・CollectTrace。R-3 の分は保存点の 3 つ。
- 置くコマンドの物質 ID の付け替え(RemapLivePlaceCommands / RemapCommandsFrom の `sim::RemapPlaceCommand`)は、コマンドの中身が 64³ の形のうちは仮の世界の関数。コマンドを世界の長さにする R-4a と一緒に見る。
- 窓の試験の確かめ方: debug で `window_*_record` は 1 回目がシェーダーのキャッシュで遅い。window_play_record は main の debug でも「終わらなかった」で落ちる(T-1406)。再生の控えで確かめるのが確実。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): 付け替えた範囲。口に収まったので束に分けなかった。
  - 差し替え: `TableHotReload::TakeSwaps` が `std::vector<sim::WorldTableSwap>` を返し、`m_frameTableSwaps` も同じ型(SubmitSim の写し替えのループを消して `m_frameTableSwaps` をそのまま `WorldFrameInput::tableSwaps` へ)。NotePhysicsCheckGravity・覗き窓の QueueTableSwap も同じ型。
  - 保存点: **口に `World::SavePointBytes()` を足した**(仮想・既定は 0 =「分からない」。純粋仮想にしなかったのは並走の R-6 の GpuWorld のビルドを止めないため。ProbeWorld は ProbeSim の値)。frame_loop の `sim::NO_SAVE_POINT` は全部 `sim::WORLD_NO_SAVE_POINT`(同じ値。probe_world.cpp の static_assert)。
  - 戻す時の覗き窓の表(SavePointChangesTable / SavePointTable)は **`m_probe->Probe()` のまま**(一旦の決定: 覗き窓は口の外の道具で D-724 で止め R-13b で消えるので、口に「保存点の境界の表」は足さない)。
  - 作り直しは CreateWorldParts → `ProbeWorld` を R-2 で既に通っていた(変更なし)。**WorldCopyFactory(写しの早送り)は R-8b へ回した**(sim::WorldCopy が ProbeSim を持つ形。window_copy は DISABLED で確かめられない)。編集の状態(ApplyEditCommands・ApplyEditTable・SetBoundaryTable)は既に口と世界に依らない部品だけ。残る仮の世界の型はコマンドの中身(RemapPlaceCommand・PROBE_COMMAND_TYPE_*)= R-4a。
- 2026-12-01(wt2): 確かめ(debug・同じ機械)。**main のビルドで記録した再生ファイル 7 つ**(out/baseline-r3 に控えた)を新しいビルドで再生して全部「再生: OK」・不一致 0:
  place 53/53・place_tick0 35/35・mixer 1/1・rebuild 60/60・play_table 70/70(差し替え 1)・hot_reload 102/102(差し替え 3。--peek あり)・hot_reload_game 104/104(差し替え 3)。
  ctest: window_place / place_tick0 / mixer / rebuild / play_table / hot_reload / hot_reload_game の copy・record・play の 17 本が新しいビルドで通った(716 s)。archmap --check OK。clang-format は Linux 側 23.1.5。
  前からの落ち 2 つは T-1423(window_play_record の --frames を 2400 に・GPU assert の場所の表示を直した)。

## 判断待ち(作り手から見た違い)
- なし(覗き窓の表を口に足さない・写しの早送りを R-8b へ回したのは一旦の決定。作り手から見た違いは無い)。

## 司令塔へ
- **口を変えた**: sim/world.h に `virtual uint64_t SavePointBytes() const { return 0; }`(保存点 1 個のバイト。ログ用)を足しただけ。純粋仮想でないので GpuWorld(R-6)は何もしなくてもビルドが通る。実装するなら保存点 1 個の大きさを返す。
- `TableHotReload::TakeSwaps` の戻りの型が `sim::WorldTableSwap` になった(frame の中だけ。試験からは呼んでいない)。
