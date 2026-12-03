# T-1529 R-8b の残り: スナップショットの早送り(WorldCopy)を世界の口へ・問い合わせの口・window_copy_* を新しい世界で

- Status: Done(wt6 2026-12-04。ブランチ t-1529-copy-rehome)
- 種類: 工学(問い合わせの口の形は【エンジン】の判断 = 下の表。仮で進めた)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-8b の残り / 前: T-1528(adoptFrom)/ 次: R-9(遊びの指標)
- 設計: docs/design/25-reset/design-rehome.md §2.1(読む口 4 = 問い合わせ・adoptFrom)・§3 の R-8b・R-9・§4

## 目的(1〜2 行)
sim::WorldCopy を ProbeSim から世界の口 sim::World へ載せ替え、条件の材料を「セルの配列の丸ごとの読み戻し」から世界の問い合わせ(WorldQuery)にする。
窓の写しの早送り(window_copy_*)を新しい世界で戻す(DISABLED を外す)。問い合わせの口は R-9(遊びの指標)も同じ物を使う。

## 完了条件(チェックできる形で)
- [x] 世界の口に問い合わせ: WorldFrameInput::queries → WorldFrameReadback::queryAnswers(GpuWorld・ProbeWorld の両方)
- [x] WorldCopy は sim::World だけを使う(写しの世界は呼ぶ側が作る・adoptFrom・要約は WorldTickSummary・条件は問い合わせの答え)
- [x] 窓(frame/world_copy_runner・frame_loop)はどちらの世界でも写しを回す(新しい世界の写しは同じ形の GpuWorld)
- [x] 遊びの指標(play_metric_measure)も問い合わせで量を測る(CPU の参照はそのまま。R-9 で新しい世界へ)
- [x] gpu_world_copy(新しい世界で書き直し: 写し = 本物・写された本物は変わらない・答えが基準と同じ・使い直し 2 回同じ)
- [x] window_copy_record / window_copy_play を新しい世界で(DISABLED を外す)
- [x] release 警告 0・gpu_world・gpu_world_reference・gpu_probe_rewind・gpu_play_metric・play_metric・window_newworld_*・dxil_alloca_check(自分の差で増えない)・archmap

## 【エンジン】問い合わせの口の形(仮で進めた。ユーザー未確認)
作り手(エディタの条件・計器・遊びの指標のパッケージを書く人)から見た違い:
| 問い | 案 | 作り手から見て | おすすめ |
|---|---|---|---|
| 範囲の書き方 | A 世界の mm の箱 [min, max)(セルの中心が入るセル)/ B セルの番号の箱(今の指標の min_cell・size_cells) | A はセルの大きさ(輪・細かさ)が変わっても書き直さない。B は世界の作りが変わるたびに書き直す | **A(仮)** |
| 「しきい値以上」の答え | A 体積の和(mm³)/ B セルの数 | A は細かさによらず同じ意味(0.5 m のセル 1 個 = 125,000,000 mm³)。B は細かくすると数が変わる | **A(仮)**。今の指標(CellsAtOrAbove)は R-9 まで「体積 ÷ 仮の世界のセル 1 個」でセルの数に直す |
| いつ・どこで答えるか | A フレームに問いを付け、そのフレームの終わりのティックの境界で答える(ReadFrame で返る)/ B 別のリストで今の状態に問う | A は要約と同じ道で、問うたティックがはっきりする。同時に 1 つ(読み戻しの置き場が 1 つ)| **A(仮)** |
| 量の種類 | 最高温度・しきい値以上の体積・物質の量(design-rehome §2.1 の 3 つ)| 「この点の中身と温度」は箱を 1 セルにすれば同じ(足していない)| 3 つ(仮) |
- 答えの作り方は今は「状態を読み戻して CPU で足す」(sim/world_query の WorldQueryAccumulator。どちらの世界も同じ足し方)。GPU で縮める形は、
  重さが要る時に同じ答えで足す(作り手から見た違いは無い = 聞かない)。

## メモ・参考
- 仮の世界の問い合わせ: 抽出のフックの中で S(tick) のセルと熱のキャッシュを読み戻しへ写す(問い合わせのフレームは見る体積も書く)。
- 新しい世界の問い合わせ: フレームの終わりに木を丸ごと読み戻す(ReadState と同じ置き場)→ 箱のレベル 0 のセルを mm で足す(温度は RxComputeThermal)。
- 並走の注意(wt2 の R-12 = 実験室を GpuWorld の箱へ): GpuWorld に足したのは FrameSlot::queries・m_querySlot・m_queryNest・AnswerQueries と
  ValidateInput の問い合わせの確かめ・RecordFrame の読み戻しの分かれだけ(共通部分の組み替えなし)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt6): world_port.h に WorldQuery(種類・mm の箱・物質・しきい値)・world.h に WorldFrameInput::queries・読み戻しに queryAnswers。
  sim/world_query(WorldQueryAccumulator: セルを中心の mm・1 辺・温度で足す)をどちらの世界も使う。GpuWorld は木の読み戻し(ReadState と同じ置き場)、
  ProbeWorld は抽出のフックで S(tick) のセルと熱を写す(問い合わせのフレームは見る体積も書く)。
- WorldCopy は World だけ(Create は写しの世界を受け取る・前の ProbeSim 用の読み戻しのリストは無くした)。world_copy_runner・frame_loop の写しは
  どちらの世界でも(新しい世界は NewWorldOptions で同じ形の GpuWorld)。play_metric_measure は元の世界・写しを ProbeWorld に包み、量は問い合わせの答えから
  (CPU の参照は今のまま = gpu_play_metric の GPU と CPU の値の一致がそのまま通った)。仮の世界のセルの小さな道具は play_metric_measure へ移した。
- gpu_world_copy を新しい世界で書き直し(写し = 本物・写された本物が変わらない・4 刻みの答えが基準と同じ・使い直し 2 回同じ・全ティックに GPU 時間)。
  window_copy_record / play を --new-world で戻した(DISABLED を外した。17 秒・13 秒)。
- 試験(release・警告 0): gpu_world・gpu_world_reference・gpu_probe_rewind(_regions)・gpu_world_copy・gpu_play_metric・play_metric・world_port・
  window_copy_*・window_newworld_*(9)全部合格・archmap OK。dxil_alloca_check は main と同じ落ち(数は増えていない。343 本・合計 832)。
- gpu_world_copy は 1 回目 549 秒: ほとんどがワークグラフ Multires・MultiresPlace のプログラムの作成(430 秒・103 秒 = 新しい exe でドライバのキャッシュに当たらない)。
  試験そのものは 1 秒。2 回目からは速いはず(未確認)。

## 分けたもの・気付いたこと
- **T-1537(R-9 遊びの指標を新しい世界で。工学。2 時間)**: 今の指標は元の世界・写しとも仮の世界(ProbeWorld)で、場面はセルの番号(min_cell・
  size_cells・つつきのセル)、量は問い合わせ(この T-1529)から作るが CellsAtOrAbove は「体積 ÷ 仮の世界のセル 1 個」で数に直している。残り:
  1. パッケージの play_metrics の場面を世界の m で(範囲・つつきの場所。作り手から見て書き方が変わる = design-rehome §2.2 の決まり)。量 CellsAtOrAbove を体積へ。
  2. PlayMetricMeasurer の元の世界・写しを、窓と同じ作りの世界を作る関数から(新しい世界なら GpuWorld)。つつきは世界の長さのコマンド(MakeWorldPokeCommand)。
  3. CPU の参照は許容誤差で(D-709): 新しい世界は箱の CPU の刻み(StepLabBox)で同じ場面を流し、量を許容誤差で比べる(今の gpu_play_metric はビット一致)。
  4. window_metrics_record / play の DISABLED を新しい世界で外す。frame_loop の UpdatePlayMetrics の「仮の世界だけ」を外す。
- rebase main(f7b95dd3)の後: release 警告 0・CPU 4 本(dxil_alloca_check も合格)+ GPU 32 本(上の組 + window_place*・window_replay*・window_play*)全部合格。gpu_world_copy は 3 秒(キャッシュ)。
- 試験の名前: gpu_world_copy の使い直しの条件(最高温度 600 K 未満)は 400 ティックで着かない(火が残る)。2 回の一致は確かめているので、条件に着く形にするかは任意。
