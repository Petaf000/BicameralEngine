# T-1404 止めた仕組みの試験を ctest から外す(付け替えの列 R-0)

- Status: Done(wt2 2026-12-01。ブランチ t-1404-r0-r1)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分の一部(R-1 = T-1405 と同じ回)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)の最初
- 設計: docs/design/25-reset/design-rehome.md §3・§3.1 / 25 §5.2・§5.3・§9 / docs/design/25-reset/inventory.md §6 / 決定: D-726・D-709・D-703・ADR-0547

## 目的(1〜2 行)
25 の見直しで止めた仕組み(放射の対・世界の中の光の距離ごとの段・相の層・物の殻の流れ・刻みの長さの研究)だけを見る試験を ctest で走らせない。
ソースと登録は消さない(消すのは R-13b と「止める物を消す」チケット)。最も重い試験がほぼ全部ここに入るので、ランナーの時間とビルドが軽くなる。

## 完了条件(チェックできる形で)
- [x] tests/CMakeLists.txt の末尾の一覧 `BICAMERAL_STOPPED_TESTS` に `DISABLED TRUE`(既存の登録の行は触らない = ほかの作業役の追加とぶつからない)
- [x] 止めた試験だけが使う実行ファイル 26 個を既定のビルド(ALL)から外す(`BICAMERAL_BUILD_STOPPED_TESTS=ON` で今まで通り)
- [x] debug のビルドが通る・CPU の試験の短い組(smoke・log・sim_scheduler・weight_check・time_control・brush_*・edit_table・surface_pick・debug_camera・replay_file・reaction_package)が通り、止めたもの 5 本は Not Run (Disabled)(ctest は 0 で終わる)
- [ ] ランナーの全体の時間の前後 — 未測定(全部の ctest を前後で流すのは GPU の順番待ちで他の作業役を長く止めるので見送り。止めた組の重さは下の表の後の注)

## 外した試験(52 本。inventory §6 の 48 本 + 数え漏れの刻みの長さの組 4 本)
| 束 | 試験 | 理由 |
|---|---|---|
| I3 放射の対・仮の世界の熱の放射(7) | radiation_reference・radiation_lines・radiation_scene・radiation_scene_spread・probe_radiation・gpu_probe_physics_radiation・gpu_radiation_cost | D-570 で置き換え済み・D-707 で正確な熱の放射は持たない。仮の世界の放射の段も止める |
| I2 世界の中の光の距離ごとの段(10) | cascade_light・cascade_face・cascade_light_swing・cascade_tree_grid・gpu_cascade_light(_warp・_wide)・gpu_cascade_tree_grid(_warp)・sky_port | D-717: 火が離れた物を温めるのは光の 1 つの帯の 1 / r²(遮る)。2 つ目の帯と距離ごとの段の形は使わない。光の新しい形の試験は作る時に新しく |
| M 相の層(11) | phase_layer(_tree・_face・_explicit_lag・_implicit・_world)・gpu_phase_layer(_warp)・probe_phase・probe_phase_porous_stone・probe_phase_checks | 凝縮相の熱の厚み = D-703 の例・D-665 取り下げ(D-726)。probe_phase は元から DISABLED(T-1368)。相変化そのものは反応の表で持つ(25 §5.1 の 3)ので、新しい土台の試験は C-4 で作る |
| L2 物の殻の流れ(5) | object_shell・gpu_object_shell_flow(_warp・_large)・grass_wake | D-667 取り下げ(D-726)。grass_wake は D-645 の研究の試作 |
| N 刻みの長さ・時間を飛ばす研究(19) | time_step_lab・time_step_tree・time_step_span_dump・time_step_event_merge・time_step_choose_dump(_none・_coupling_night・_coupling_fire_2・_coupling_fire_4・_coupling_night_4)・gpu_time_step_span・gpu_time_step_event(_cost)・gpu_time_step_choose(_none・_coupling_night・_coupling_fire_2・_coupling_fire_4・_coupling_night_4) | D-709「眠った所はまとめた決まりで一気に。差は見て分からなければよい」。inventory は「dump 系 6・gpu 7」と数えていたが、実際の登録は dump 8・gpu 9(foreach の 3 組) |

- ビルドから外した実行ファイル(26): radiation_reference_test・radiation_lines_test・radiation_scene_measure・probe_radiation_test・gpu_radiation_cost_test・cascade_*_test 4・gpu_cascade_light_test・gpu_cascade_tree_grid_test・sky_port_test・phase_layer*_test 6・gpu_phase_layer_test・probe_phase_test・object_shell_test・gpu_object_shell_flow_test・grass_wake_test・time_step_lab_test・time_step_tree_test・gpu_time_step_span_test・gpu_time_step_choose_test。
  gpu_probe_physics_test は放射以外の組が生きているので外さない。
- 外さなかったもの(止めたが一覧に無い): surface_detail・gpu_surface_detail(_warp)(I4 表面の細かい形。inventory は「× 候補・描画の版は描画で要るかだけ見る」で 48 本に入れていない)/
  気体の箱と別の木(gas_reference・gas_tree・gpu_gas 系・gpu_gas_tree 系・gas_fastest の検査。inventory §6「気体の箱と別の木を止めると加えて 約 15 本」= まだ止めると決まっていない)。→ 判断待ち 1。
- 止めた組の重さ(登録のコメントの記録。今回は測っていない): object_shell は release で約 870 秒・radiation_scene_spread 約 2 分・time_step_tree の上限 3600 秒・time_step の dump 8 本は上限 900 秒ずつ・
  GPU の組 21 本は全部のランナーで 1 本ずつ(GPU の順番待ち)。今の最も長い試験はほぼ全部この中(25 §5.2)。

## 前から DISABLED の窓の試験(R-0 で理由を控える。design-rehome §3 R-0)
- window_copy_record / _play・window_metrics_record / _play・window_regions_copy_record / _play: D-521・ADR-0342 から。仮の世界は気体・液体が世界いっぱいで流れ、
  地球の環境に依る世界の 1 刻み(約 85 ms)がフレームの予算全体を超える。写しの早送り・指標の写しは本物の余った予算でだけ進む(D-468)ので 1 刻みも進まない。
  → **今、窓の写しの早送りと指標は試験されていない**。戻すのは R-8b(写し)・R-9(指標)で新しい世界の上(design-rehome §3)。
- gpu_probe_fire(T-1366・T-1383): 現実の伝導率で木箱の火が広がらない・燃える気体を入れると爆発になる。基準は物の木箱で取り直す(T-1383)。R の列では触らない。

## 判断待ち(作り手から見た違い)
1. **surface_detail(I4)と気体の箱・別の木の試験も止めるか**: 止めると ctest がさらに軽くなる(気体の箱の試験は重い組がある)。代わりに、描画で表面の細かい形を使う時・気体の新しい形(柔らかい圧 C-2)を作る時に、
   前の形と比べる試験が無くなる。今は止めていない(D-726 の仕分けに名前が無いため)。
2. **止めた実行ファイルをビルドから外す(仮の一旦の決定)**: 作り手から見て、ビルドが速く・ディスクが小さくなる(GPU の試験 1 つの PCH 約 212 MB)。代わりに、止めた試験のソースが後の変更でコンパイルできなくなっても気付かない
   (止めた物は消す予定なので害は小さい)。戻すのは `-DBICAMERAL_BUILD_STOPPED_TESTS=ON` か、tests/CMakeLists.txt の末尾の `set_target_properties` を消すだけ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt2): inventory §6 の名前を登録と突き合わせた(刻みの長さの組は 19 本 = inventory より 4 本多い)。末尾に一覧と DISABLED・EXCLUDE_FROM_ALL の印。
  debug のビルド OK(393 s)・CPU の短い組 14 本が通り、止めた 5 本が Not Run (Disabled)。

## 分けたもの
- 止めた試験とソースを消す: 仮の世界の中の分(probe_phase*・probe_radiation・gpu_probe_physics_radiation)は R-13b、多重解像度の側(相の層・距離ごとの段・刻みの長さ・物の殻)は「止める物を消す」チケット(未起票)。
