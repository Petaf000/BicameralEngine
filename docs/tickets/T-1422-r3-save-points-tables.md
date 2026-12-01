# T-1422 保存点・戻す・表の差し替え・作り直し・編集の状態を世界の口の操作へ(付け替えの列 R-3)

- Status: Todo
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(未確認。frame_loop の 2113〜2660 行あたりの束 + table_hot_reload)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(元に戻す・差し替えの行)・§3(R-3)/ 決定: D-726・ADR-0547 / 前: T-1406(R-2)/ 次: R-4a

## 目的(1〜2 行)
frame_loop の保存点・戻す・表の差し替え・作り直し・編集の状態(CreateSavePoints・PrepareRewind・SaveSlotFor・TakeTableSwaps・Remap・Rebuild)が、
ProbeSim でなく `sim::World` の操作だけを使う。仮の世界は `ProbeWorld` の裏のまま(中身は変えない)。

## 完了条件(チェックできる形で)
- [ ] frame/table_hot_reload の `TakeSwaps` が `std::vector<sim::WorldTableSwap>` を返す(m_frameTableSwaps も。SubmitSim の写し替えのループを消す)。NotePhysicsCheckGravity も同じ型
- [ ] 保存点の大きさのログ(`SavePointBytes`)を口へ(`World::SavePointBytes()` を足すか、ログを口の外へ)
- [ ] 戻す時の覗き窓の表(`SavePointChangesTable` / `SavePointTable` → `m_peek.RewindTables`)は覗き窓ごと口の外(D-724 で止める)。`m_probe->Probe()` のままでよいか、口に「保存点の境界の表」を足すかを決める
- [ ] 作り直し(RequestRebuild・CreateRebuiltParts)と WorldCopyFactory が作る世界も `ProbeWorld` の包みで作る(今は写しの早送りが ProbeSim を直に作る = R-8b と一緒でもよい)
- [ ] **合格: window_place_*・window_hot_reload_*・window_mixer_*・window_rebuild_*・window_play_table_* のハッシュ列が前と同じ**(T-1406 と同じやり方: 先に main のビルドで記録した再生ファイルを控え、新しいビルドで再生して全部一致)

## 引き継ぎ(T-1406 の作業役から)
- R-2 で口に既にある操作は付け替え済み: CheckTableSwap・Table・CreateSavePoints・SavePointTick・DiscardSavePointsAfter・ViewTarget・NextApplyTick・FreeCommandSlots・UnitsPerTick。
- frame_loop に残った `m_probe->Probe()`: ConductStatsLayout・Physics(統計の行)・SavePointBytes・SavePointChangesTable / SavePointTable・SetTraceFilter・m_worldCopy.Update・CollectTrace。R-3 の分は保存点の 3 つ。
- 置くコマンドの物質 ID の付け替え(RemapLivePlaceCommands / RemapCommandsFrom の `sim::RemapPlaceCommand`)は、コマンドの中身が 64³ の形のうちは仮の世界の関数。コマンドを世界の長さにする R-4a と一緒に見る。
- 窓の試験の確かめ方: debug で `window_*_record` は 1 回目がシェーダーのキャッシュで遅い。window_play_record は main の debug でも「終わらなかった」で落ちる(T-1406)。再生の控えで確かめるのが確実。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
