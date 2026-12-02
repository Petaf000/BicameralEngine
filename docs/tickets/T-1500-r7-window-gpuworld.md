# T-1500 R-7 窓から新しい世界(GpuWorld)に置いて、燃えるのが見える

- Status: Done(R-7 の窓・つつく・置く・記録と再生。燃える範囲が狭いのは流れが無いため = 下の「分かったこと」)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(2 時間。残りは T-1501・T-1502)
- マイルストーン: R の列(docs/design/25-requirements-reset.md §9)
- 設計: docs/design/25-reset/design-rehome.md §2・§3(R-7)/ 決定: D-701〜D-710・D-726・ADR-0547・ADR-0557・ADR-0561・ADR-0568・ADR-0579

## 目的(1〜2 行)
窓(frame_loop)を、口 `sim::World` の向こうが仮の世界か新しい世界(GpuWorld)かを知らずに動かす。起動の `--new-world`(仮)で GpuWorld を選び、
クリック・自動の火つけ・筆の置くが新しい世界に当たり、燃えるのが窓の絵に出る。仮の世界の窓の試験(46 本)のハッシュは変えない。

## 完了条件(チェックできる形で)
- [x] GpuWorld が世界の長さのコマンド(つつく WORLD_COMMAND_TYPE_POKE_AT・置く PLACE_AT)を当てる(仮の世界と同じセルの形・同じ量。箱の外は当てない)
- [x] GpuWorld の見る体積が描画の抽出の並び(probe_sim.hlsli の並び。N = 64 で今の描画がそのまま読む)で書かれ、箱の外は空
- [x] 箱を世界のどこに置くか(GpuWorldOptions::boxOriginCells)と見る体積の大きさ(viewCellsPerSide)を選べ、組み立て(world_cells)は箱の場所から読む
- [x] `bicameral --new-world`: 窓が GpuWorld で動く(口に載らない仮の世界の道具 = 覗き窓・面に沿っての印・写し・トレース・伝導のグラフのカウンタは止まって、理由をログに)
- [x] 試験: window_newworld_record → window_newworld_play(別の起動・目標 fps を変えて同じハッシュ列)・image_newworld_fire_capture(燃えた後の絵を残す)
- [x] 仮の世界の窓の試験のハッシュ不変(window_* の組)・gpu_world・gpu_world_reference・world_port が合格・release のビルドの警告 0・archmap --check

## 判断(【エンジン】・仮 = ユーザー未確認)
- 【エンジン】**新しい世界の箱の大きさと窓の見る体積**(作り手から見た違い: 窓で触れる範囲の広さと、描画を今のまま使えるか)
  - 案 a(仮で進める・おすすめ): 新しい世界は今の箱の上限 32³ セル(16 m 角)のまま、窓の見る体積 64³(32 m 角・仮の世界と同じ)の真ん中に置く。
    箱の外は空(何も無い = 置いても当たらない)。描画・カメラ・クリックの座標は仮の世界と同じ。サンプルの世界の木箱(中央 8³)は箱に入る。
  - 案 b: 箱の上限(lab_box.hlsli の 1 軸 4 根 = 範囲の語の 5 bit)を広げて 64³ にする。共通の実験室の箱の語の形が変わる(記録の版にも効く)。
  - 案 c: 描画を見る体積の N で動くようにする(wt2 の T-1441・R-11 の領分)。箱 32³ をそのまま 32³ で描く。
  - おすすめは a(取り消しやすい。R-11 で輪の入れ子の体積にする時に c へ移る)。
  - 追記(2026-12-03 rebase の後): wt2 の T-1441 が main に入り、描画は見る体積の N と区画の先頭を定数で読むようになった(案 c の描画側はもうある)。
    GpuWorld の見る体積は同じ並び(GwView* = ProbeView*。gpu_world.cpp の static_assert)なので、`viewCellsPerSide = 0` にすれば箱 32³ をそのまま描ける。
    a のままにしたのは、窓の自動の操作(--auto-ignite の木箱の壁 (28, 32)・--auto-push の積み木)が 64³ のセルの番号で書かれているため(T-1501 で世界の mm に直してから c へ)。
- 【エンジン】**新しい世界の選び方**: 設計の下書きの `--world new` は、今の `--world`(中身 = blank / sample)と重なるので、別の起動の印 `--new-world`(仮)にした。
  中身(blank / sample = 組み立て)と世界の作り(仮 / 新しい)は別の軸。再生ファイルに世界の作りを入れるのは R-10(版 3)。それまで再生にも `--new-world` を付ける。
- つつく(POKE_AT)は仮の世界と同じく「約 2700 K 温める熱を足す」(probe_world.hlsli の ProbePokeEnergy を共有)。置く(PLACE_AT)は仮の世界の置く形(probe_place.hlsli)を共有する
  (同じ筆の運び = 同じセル・同じ量。R-11 で輪のセルの大きさに合わせる時に、世界の側の形へ移す)。

## メモ・参考
- 新しい世界にまだ無いもの(R-8 以降): 保存点・元に戻す・編集の状態のプレイの止め(R-8a)・写し(R-8b)・指標(R-9)・物・押す(物理)・液体の流れ(W-4)。
  「流れるのが見える」は W-4(GPU の液体)が GpuWorld の段に入った時に、この窓でそのまま見える(design-rehome §3)。
- wt2(T-1479・T-1441)の領分(frame_loop.cpp の VRAM・見る体積の描画)は触らない。frame_loop.cpp は世界を選ぶ所と、仮の世界の道具の null の扱いだけ。

## 分かったこと
- 窓の絵(image_newworld_fire / slice。out/build/release/tests/images/newworld_*.bmp): 箱 32³ の空気(断面の真ん中の四角)と、火をつけた木箱の壁のセルが白く熱い。
  仮の世界の絵(炎が上へ伸びる)と違い、燃えるのはほぼ火をつけたセルだけ: GpuWorld の段は反応 + 熱の伝導だけで気体が流れない(酸素が運ばれない)ため。
  「燃え広がる・流れるのが見える」は、気体と液体の段(W-4・C の列)が GpuWorld に入った時にこの窓でそのまま見える。ユーザーに見せるのはその後がよい。
- 1 刻みの GPU 時間(--new-world・箱 32³ = 根 64・release・この PC の GPU): 約 1〜2.5 ms/投入(1 刻み)。仮の世界の 64³ より軽いが、全部のブロックを毎刻み計算(スリープ無し)。

## 司令塔へ(マージの後・次のチケット)
- T-1501(仮): 窓の自動の操作(--auto-ignite・--auto-push・--auto-place の光線)を世界の mm で書き、新しい世界の見る体積を箱そのもの(案 c)にする。編集の状態の筆と元に戻すは保存点(R-8a)の後。
- 新しい世界で止めた道具(覗き窓・面に沿っての印・写し・トレース・伝導のグラフのカウンタ・保存点)は起動時に 1 行ログ。--editor --new-world は保存点なしで動く(巻き戻し・元に戻すは理由つきで使えない)が、試験はまだ無い。
- 表の差し替えで見る物質(viewSpecies)を選び直さない(仮の世界は選び直す)。物質の一覧が同じ表だけ差し替えられる今は困らない。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-03(wt6): GpuWorld に世界の長さのコマンド(つつく・置く → 箱のセルの形。probe_place.hlsli・ProbePokeEnergy を共有)・箱の場所と見る体積(描画の抽出の並び)を足し、
  frame_loop に --new-world(仮の世界だけの道具は m_probe が無ければ止める)。gpu_world_test に世界の長さのコマンドの場面。
  通した: gpu_world・gpu_world_reference・world_port・window_newworld_record/play・image_newworld_*_capture・window_replay_*・window_place_* ほか(返答)。
  image_probe_volume / slice は main の前からの落ち(T-1485)。
