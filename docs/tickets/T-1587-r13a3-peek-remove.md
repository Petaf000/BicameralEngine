# T-1587 R-13a-3: 覗き窓を消す(D-724 = 観察で細かくする影は止める)

- Status: Done(2026-12-05 wt6・t-1587-r13a-3。main〔Merge t-1570 の後〕へ rebase 済み)
- 種類: 工学(消すだけ。機能を減らすのは D-724 で決まった覗き窓だけ)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-3)
- 設計: docs/design/25-reset/design-rehome.md §3・§3.1 の 3(peek は消す)/ 決定: D-724(観察で細かくする影は止める。体中心の輪で近くは本当に細かい)・D-513(仮の世界を退かせる)

## 目的(1〜2 行)
仮の世界だけの道具の覗き窓(--peek・P キー・影の鎖 k = 1〜9 を抽出に書く段)を、エンジン・描画・試験から消す。
R-13b(仮の世界を消す)の前に、仮の世界に頼る所を 1 つ減らす。世界の結果(ハッシュ)は変えない(覗き窓は世界のバッファを読むだけだった。D-403)。

## 段の選び方(T-1563 の main の版 f02a9f85 の表)
- R-13a-1(T-1564)・R-13a-2(T-1572)の次は R-13a-3。R-13a-3 は「機能を減らさない段」の側で、関門(D-750 = 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)にも、
  D-751(版 1・2 の再生ファイルを読めなくする = R-13b-1)にも当たらない(既定の世界はそのまま・再生ファイルの形も変えない)ので、そのまま進めた。

## 完了条件
- [x] 消す: sim/probe_peek.{h,cpp}・shaders/sim/multires_peek.hlsl(multires_peek_mirror・multires_peek_extract)・tests/gpu_probe_peek_test.cpp と ctest の gpu_probe_peek(_warp)・window_replay_peek
- [x] 窓: FrameLoop の m_peek・ApplyPeekChange・覗き窓の表の差し替え / 巻き戻しの知らせ・ProbeWorld::SetProbeExtractHook。main.cpp の --peek・--peek-depth(渡すと「知らない引数」)
- [x] 描画: DebugViewController の P / PageDown / PageUp と PeekView・OrbitCamera::Focus(覗き窓だけが使っていた)・debug_view.hlsl の覗きの段の色・枠・箱・flags のビット 16〜19
- [x] 見る体積の並び(common/view_volume.hlsli)から覗きの欄(64 + 9 × 512 × 4 = 18,496 語)を外した = 物の欄はブロックの活性の印のすぐ後ろ。仮の世界の PROBE_EXTRACTION_*・新しい世界の ExtractWorldView・描画の定数(DebugViewConstants 144 → 140 バイト。peekOffset を外し、HLSL の読む位置を 4 バイトずつ前へ)を合わせた
- [x] window_hot_reload_record / play の --peek を外した(覗かずに同じハッシュ列。覗き窓は世界を変えなかった)
- [x] map.yaml(ProbePeek・gpu_probe_peek_test のノードと辺)・dxil_alloca の上限の表(multires_peek_extract)・archmap --check
- [x] release のビルド(警告 0)・試験(下の作業ログ)

## メモ
- 見る体積の並びは世界のハッシュに入らない(GpuWorld のハッシュは状態の区画、ProbeSim はセル)。描画の絵は覗いていない時と同じ式なので image_* は差 0 のはず。
- 残した物: OrbitCamera::MIN_DISTANCE = 0.001 セル(覗き窓のための小ささだったが、寄れる量を変えると手で触る感じが変わるので値はそのまま。コメントだけ直した)。
  IntersectSlice の「軸の座標をちょうど面に」(覗き窓の細かい段のためだったが、断面の色の揺れを防ぐので残した)。
- 司令塔へ: docs/design/25-reset/design-rehome.md の §1 の覗き窓の行と、T-1563 の表の R-13a-3 の行に「済(T-1587)」を付ける(本体の文書なので触っていない)。

## 作業ログ
- 2026-12-04(wt6・t-1587-r13a-3。t-1572-r13a-2 の先頭 44830c56 から): 上の消し込み。試験の前の基準として、t-1572 の release で 13:43 に記録した
  window_replay・window_newworld(_editor)・window_place・(12-02 の)window_hot_reload の再生ファイルを out/r13a3_base に写した(新しい実行ファイルで再生してハッシュ列が同じかを見る)。
- 同日: rebase の前の試験(release): debug_camera・dxil_alloca_check・gpu_world・image_probe_volume / slice(基準の絵と差 0)・image_newworld_fire / slice の写し・
  window_replay_*(record・play・editor・rewind・no_packages)・window_hot_reload_(copy・record・play)・window_newworld_*(10 本)が通った。
  前の実行ファイルの記録(out/r13a3_base)を新しい実行ファイルで再生: window_replay 113/113・window_newworld 110/110・window_newworld_editor 110/110・window_place 54/54 のハッシュが一致(世界の結果は変わらない)。
- 運転メモ: dxil_alloca_check は、消したシェーダーの古い asm(out/build/<preset>/shaders/asm/sim/multires_peek_extract.asm・multires_peek_mirror.asm)が
  ビルドのフォルダに残ると「multires_peek_extract: 1(上限 0)」で落ちる(ビルドは古い出力を消さない)。wt6 では最上階層の _to_delete/from_wt6/stale_asm へ移した。
  **マージした後、各作業ツリー(本体・wt2〜wt6)の release と debug のビルドのフォルダの同じ 2 つを _to_delete へ移す**(移さないと dxil_alloca_check が落ちる)。
- 同日: main(e2c6e79e = t-1566・t-1535・t-1557・t-1570 を入れた後)へ rebase。release のビルド(警告 0)・archmap --check・debug_camera・dxil_alloca_check・gpu_world・
  image_probe_volume / slice・image_newworld_*・window_replay_*・window_hot_reload_*・window_newworld_*(合わせて 26 本)が通った。
