# T-1441 見る口: 見る体積で描画・面に沿っての印を一つに(付け替えの列 R-5)

- Status: Done(2026-12-04 wt2。完了条件 3・4 を D-733 で〔ブランチ t-1441-solid-mark-editor〕)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(未確認。render/probe_view・shaders/render/probe_view.hlsl の PROBE_GRID_SIZE 21 か所・sim/probe_surface)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(窓の描画・筆で置くの行)・§2.1 の 3・§3(R-5)/ 決定: D-726・ADR-0547・ADR-0559 / 前: T-1440(R-4a)/ 並べて: T-1442(R-4b)

## 目的(1〜2 行)
描画が口の見る体積(`WorldViewVolume`: 原点の mm・セルの大きさ・N³)だけを見る。probe_view の格子の大きさを値にし、
筆の「面に沿って」の印(ProbeSurface。別の読み戻し)を見る体積の印から作る形に一つにする。

## 完了条件(チェックできる形で)
- [x] render/probe_view(.h・.cpp・constants)と shaders/render/probe_view.hlsl が格子の大きさ・原点・セルの大きさを定数バッファの値で受ける(`PROBE_GRID_SIZE` を使わない)
- [x] render/debug_view_controller・editor/surface_pick・frame_loop の `m_viewController(sim::PROBE_GRID_SIZE, ...)`・`PickSurfaceCell(..., sim::PROBE_GRID_SIZE)` を `ViewVolume().cellsPerSide` に
- [x] 面に沿っての印(sim/probe_surface・shaders/sim/probe_surface.hlsl: 64³ の固い物の印)を、見る体積の相/固い物の印から作る(口のフック `afterExtract` だけを使う。`SetProbeExtractHook` から外す)(2026-12-04。D-733: 区画はエディタの時だけ)
- [x] **合格: image_* が同じ絵(差 0)・surface_pick の試験・window_place_* / window_hot_reload(--peek)が同じハッシュ列**(2026-12-04。下の作業ログ)

## 引き継ぎ(T-1440 の作業役から)
- 覗き窓(ProbePeek)は D-724 で止める側なので、`SetProbeExtractHook` に覗き窓だけ残してよい(R-13b で消える)。
- 見る体積の中身の並び(量の枠 3・温度・相の印)は今は probe_sim.hlsli の抽出の並び。新しい世界(R-7)も同じ並びで書く前提で、並びの定義を
  shaders/common の世界に依らない名前へ移すかどうかは R-5 で決める(移すなら wt6 の R-6 と相談 = world_port.h のコメントだけ)。
- frame_loop の `m_lastPokedCell{PROBE_GRID_SIZE / 2 ...}`・自動のクリックの `PROBE_GRID_SIZE / 18`・`PROBE_VIEW_Z` も見る体積の値に(試験の場所が変わらないこと: N = 64 なら同じ値)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-02(wt2・T-1442 の続き): frame_loop の `m_viewController` の格子の大きさ・`PickSurfaceCell` の 2 か所・自動のクリックの `/ 18` と面(`cellsPerSide / 2`)・
  T の中心 `m_lastPokedCell`(optional。まだなら見る体積の真ん中)・筆の自動の面に沿っての光線を `ViewVolume().cellsPerSide` にした(N = 64 で前と同じ値)。
  editor・frame・render(probe_view を除く)に `PROBE_GRID_SIZE` は残っていない。main.cpp の `--peek`・`--trace` の範囲の検査は仮の世界の道具なので残した。
  確かめ: window_place・window_replay・window_blank・window_hot_reload(_game)の record / play が通った(debug)。

## 引き継ぎ(2026-12-02 wt2 → 次の作業役。残りは完了条件 1・3・4)
- probe_view.hlsl の格子の大きさの所: `MAX_STEPS`・`IntersectBox` / `OnBoxEdge` の箱・光線の DDA の clamp と外の判定・`location < N`・断面の `min(location, N-1)`・端からの距離。
  **抽出の並び自体が仮の世界の形**(`ProbeCellIndex`・`ProbeBlockOfCell` + `PROBE_EXTRACTION_BLOCK_OFFSET`(活性の印)・覗き窓の段・物の表示〔`PROBE_EXTRACTION_BODY_OFFSET`・物理の座標 → セルに `PROBE_PHYSICS_CELL_SHIFT`〕)。
  N を値にするなら、セルの番号(x + N(y + Nz))と区画の先頭(活性の印・物)も定数で受ける必要がある = 見る体積の並びの定義(WorldViewVolume のコメントの「中身の並び」)を決めること。
  物の位置は「物理の座標 → 世界の mm → (mm − 原点)/ セルの大きさ」で、原点・セルの大きさを定数で受ければ PROBE_PHYSICS_CELL_SHIFT は要らない。
- ProbeViewConstants は 112 バイトで static_assert と hlsl の LoadConstants が組(足すなら 16 バイトの組で: 格子の大きさ・原点 xyz(int32 の mm で足りる)・セルの大きさ)。
- 面に沿っての印: shaders/sim/probe_surface.hlsl は世界のセル(RxCell)の物質量の合計がしきい値以上で 1。見る体積の抽出に「固い物の印」か「量の合計」があるか確かめてから、
  `WorldFrameInput::afterExtract`(context.view)で見る体積から作る形にする(`SetProbeExtractHook` には覗き窓だけ残す)。印は CPU の editor/surface_pick が使う(64³ ビット)。

- 2026-12-03(wt2・t-1441-r5-rest): 完了条件 1。ProbeViewConstants に見る体積の 32 バイト(N・ブロックの印 / 覗き / 物の欄の先頭・物理の座標 → セルの倍率と原点)を足し(144 バイト)、
  probe_view.hlsl は PROBE_GRID_SIZE・PROBE_EXTRACTION_*_OFFSET・PROBE_PHYSICS_CELL_SHIFT を使わない。区画の先頭は N の関数(probe_sim.hlsli の ProbeView*Offset。N = 64 で今の定数と同じことを static_assert)で、
  frame_loop の SetViewVolume が m_world->ViewVolume() から埋める。物の位置 = 物理 × (1000 / 2^20 / セルの mm) − 原点 ÷ セルの mm(セル 0.5 m・原点 0 で 2^-19 倍ちょうど = 前と同じ float)。
  確かめ(release): 下の「試験」。

## 引き継ぎ(2026-12-03 wt2 → 次。残りは完了条件 3・4 の面に沿っての印)
- **見る体積の今の中身(1 セル 4 語 = 温度・見る物質 3 つ)には「固い物の印」も「量の合計」も無い**ので、ProbeSurface(世界のセル RxCell の物質量の合計 ≥ しきい値)を見る体積から作れない。
  作るには見る体積の中身を足す必要がある = 口(WorldViewVolume)と新しい世界(R-6 の GW_VIEW_*)の両方の並びの決め事 → 土台の共通部分なので作業役は足さずに司令塔へ回す(CLAUDE.md §1-9)。
- 案(おすすめ順): (a) 見る体積の区画に「固い物の印」(N³ / 32 語。1 セル 1 ビット。しきい値は世界の作りが決める)を足し、ProbeSurface は afterExtract でその区画を読み戻すだけにする
  (仮の世界は抽出の段で書く。新しい世界は R-7 で同じ区画を書く)。(b) セルの 4 語の空きを使う(空きが無いので不可)。(c) R-7 まで今のまま(世界のセルから。SetProbeExtractHook に残す)。

## 判断待ち(作り手から見た違い)
- 【エンジン】見る体積に「固い物の印」の区画を足すか(上の (a))。作り手から見た違い: 筆の「面に沿って置く」が新しい世界でも動く(足さないと R-7 の世界では面に沿って置けない)。
  見る体積の 1 書き先あたり N³ / 8 バイト増える(N = 64 で 32 KiB)。
  → **2026-12-04 ユーザーの答え D-733(Q219): 足す。ただしエディタの時だけ持つ・埋める**(ゲームの実行では区画を持たない = 費用 0)。下の作業ログ。

## 作業ログ(2026-12-04 wt2・t-1441-solid-mark-editor)
- 見る体積の並びの最後に「固い物の印」の区画(N³ / 32 語・1 セル 1 ビット・番号 x + N(y + Nz))を足した。先頭は probe_sim.hlsli の `ProbeViewSolidMarkOffset(N)` = gpu_world.hlsli の `GwViewSolidMarkOffset` = 今の並びの終わり(N = 64 で PROBE_EXTRACTION_WORDS)。
- 口: `WorldViewVolume::solidMark`(区画を持つか)・`WorldFrameInput::writeSolidMark`(このフレームに書くか。筆が「面に沿って」の時だけ)。
  世界を作る値 `ProbeSimOptions::viewSolidMark`・`GpuWorldOptions::viewSolidMark` が偽(既定・ゲームの実行)なら、書き先は前と同じ大きさで、印の段のパイプラインも作らない。frame_loop は `--editor` の時だけ真にする。
- 書く側: 仮の世界は抽出の段の直後に shaders/sim/probe_surface.hlsl(区画の先頭を定数で受ける)、新しい世界は gpu_world.hlsl の `ExtractWorldSolidMark`
  (物とみなすのは gpu_world.hlsli の `GwIsSolidCell`。仮の世界の ProbeIsSolidCell と同じしきい値 20 mol・決まった数の回しで引き算なし)。
- 読む側: sim/view_solid_mark(`ViewSolidMarkReadback`)が口のフック `afterExtract` で区画だけを写す。どの世界でも同じ道 = 新しい世界(--new-world)でも面に沿って置ける。
  `ProbeSurface` の GPU 部分は消し、sim/probe_surface は CPU リファレンス `BuildProbeSurfaceMask` だけ。`SetProbeExtractHook` は覗き窓だけ。
- 試験: gpu_probe_place(区画を GPU で書き口と同じ道で読み戻した印が CPU とビット一致・抽出 +32 KiB・エディタでない仮の世界は前と同じ大きさ)、
  gpu_world(エディタの形の世界: 箱の外・空気は 0・置いた木は 1・印は 27 セル以下。ゲームの形: 書き先は前と同じ大きさ)。
- 確かめ(release・main 4f51f716 へ rebase の後。警告 0・archmap --check OK): world_port・surface_pick・float_check_* 5 本・dxil_alloca_check・gpu_world・gpu_probe_place(_warp)、
  window_place_* 4・window_replay_* 6・window_hot_reload(_game)_* 6・window_blank_* 3・window_newworld_* 9・image_probe_volume / slice(_capture)・image_newworld_*・image_compare_selftest(計 46 本すべて通った)。
- 費用: エディタでない時は書き先も段も前と同じ(試験で大きさを確かめた)。エディタでも筆が「面に沿って」の時だけ段 1 つ(64³ で 8192 スレッド)+ 32 KiB の写し(GPU の時間は測っていない = 未確認)。
