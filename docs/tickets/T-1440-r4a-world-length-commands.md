# T-1440 コマンドを世界の長さに・窓と筆が出すコマンドを口の型へ(付け替えの列 R-4a)

- Status: Done(R-4a。wt2 2026-12-01。ブランチ t-1440-r4-r5)/ R-4b の残りは T-1442・R-5 は T-1441
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(2 時間で R-4a に区切った)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §2.2・§3(R-4a)/ 決定: D-726・ADR-0547・**ADR-0559** / 前: T-1422(R-3)/ 次: T-1442(R-4b)・T-1441(R-5)

## 目的(1〜2 行)
つつく・置くコマンドの中身を世界の長さ(mm・µmol/m³)にし、窓・筆はその型だけを出す。仮の世界の包みが 64³ のセルの古い型へ直す。古い型の再生ファイルもそのまま流れる。

## 完了条件(チェックできる形で)
- [x] sim/world_command(GPU を知らない): 型 16 つつく・17 置く・作る / 読む / 物質の付け替え・量の単位の行き来
- [x] sim/probe_world の `ToProbeCommand(s)`: 新しい型 → 古い型 1・4(ほかの型はそのまま)。ProbeWorld::RecordFrame と sim/world_copy の TakeCommands が通す
- [x] frame_loop: クリックのつつき(`ViewVolume().CellCenter`)・クリックの戻りの時間の突き合わせ(`DecodeWorldPoke` → `CellOf`)・`NoteQueuedPlaces`・`RemapCommandsFrom`(`RemapWorldPlaceCommand`)。`sim::ProbeCommand` → `sim::Command`(同じ型の別名)
- [x] editor/brush_panel: 出すコマンドを世界の長さに(`SetWorldVolume` で見る体積を受け、`PlaceCommand`・`PokeCommand`)
- [x] **合格: main で記録した再生ファイルを新しいビルドで再生してハッシュ列が全部一致・新しい型で記録 → 再生が一致**(下の作業ログ)

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): R-4a を実装(ADR-0559)。形: 点 int32 mm × 3・大きさ 16 bit mm・量 48 bit µmol/m³ × 3 物質(置くの 12 語に収まる)。古い型 1〜4 は変えない(再生ファイルの版も 2 のまま)。
  **口(sim/world.h)は変えていない**(型は sim/world_command.h に足しただけ。wt6 の R-6 は影響なし)。
- 確かめ(debug・同じ機械): main の記録 out/baseline-r3/window_place.bcreplay を新しいビルドで再生 →「再生: OK(53/53)」。
  新しいビルドで window_place を記録(コマンドは型 17 × 12・型 16 × 2)→ main の記録とコマンドの (刻み, 番号) が全部同じ・共通の 52 刻みのハッシュが全部同じ(main は 1 刻み長いだけ)。
  window_play_table も新しい記録と main の記録の 70 刻みが全部同じ。window_hot_reload(_game) は差し替えの印の刻みが速さで変わる(81 と 73 など)ので、その刻みまで同じ・その後は record/play で確かめた。
- ctest(新しいビルド): window_place_record / play・window_replay_record / play / editor / rewind・window_blank_record / play / rewind・window_play_table_copy / record / play・window_hot_reload(_game)_copy / record / play の 18 本が通った。
  CPU: world_port(新しい型の試験を足した: セルの形 → mm → 仮の世界の語が前と同じ・当たらない値・4 物質・付け替え)・brush_stroke / preview / undo・edit_table・surface_pick・replay_file・weight_check・time_control・sim_scheduler・float_check_* が通った。archmap --check OK。clang-format は Linux 側 23.1.5。
  window_play_record(debug 271 s)は流していない(コマンドの道は window_place と同じ)。

## まだ口を通さず仮の世界を触る所(残した理由)
- R-4b(T-1442): 筆の形の型 `ProbePlaceShape`・プレビューの古い語(`MakePlaceCommand(0, 0, PreviewShape)`)・自動の確認の置き方(AUTO_STROKES・MakeAutoPlayStrokes の `PROBE_VIEW_Z`)・QueuePushes の `PROBE_PHYSICS_CELL_SHIFT`。
- R-5(T-1441): render/probe_view と probe_view.hlsl の `PROBE_GRID_SIZE`・view_controller と surface_pick の格子の大きさ・ProbeSurface(`SetProbeExtractHook`)。
- frame_loop の `PROBE_COMMAND_QUEUE_CAPACITY`・`PROBE_MAX_COMMANDS`(待っている数・1 フレームの上限 → 口の `FreeCommandSlots` と上限の値で置き換えられる。小さいので R-4b と一緒に)。
- 口の外の道具のまま(design-rehome §1 の割り当てどおり): 覗き窓(D-724 で止める)・トレース・物理の突き合わせ・伝導のグラフのカウンタ(`LastProbeReadback`)・`PROBE_UNIT_*` の名前(統計の表示)・写しの早送り(R-8b)・遊びの指標(R-9)・作る側(CreateSimulation の ProbeSimOptions・MakeProbeInitialWorld)。

## 判断待ち(作り手から見た違い)
- なし(量を µmol/m³ にしたのは一旦の決定。design-rehome §2.2 の「体積の割合」は新しい世界の中身の形が決まってから。ADR-0559)。

## 司令塔へ
- 口(world.h)は変えていない。新しい型の置き場は sim/world_command.h(GpuWorld も R-7 で型 16・17 を当てる側を書く)。
- 新しいビルドで記録した再生ファイルは古いビルドでは再生できない(型 16・17 を知らない)。main の古い記録は新しいビルドで流れる。
