# T-1529 R-8b の残り: スナップショットの早送り(WorldCopy)を世界の口へ・問い合わせの口・window_copy_* を新しい世界で

- Status: Doing(wt6 2026-12-04。ブランチ t-1529-copy-rehome)
- 種類: 工学(問い合わせの口の形は【エンジン】の判断 = 下の表。仮で進めた)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-8b の残り / 前: T-1528(adoptFrom)/ 次: R-9(遊びの指標)
- 設計: docs/design/25-reset/design-rehome.md §2.1(読む口 4 = 問い合わせ・adoptFrom)・§3 の R-8b・R-9・§4

## 目的(1〜2 行)
sim::WorldCopy を ProbeSim から世界の口 sim::World へ載せ替え、条件の材料を「セルの配列の丸ごとの読み戻し」から世界の問い合わせ(WorldQuery)にする。
窓の写しの早送り(window_copy_*)を新しい世界で戻す(DISABLED を外す)。問い合わせの口は R-9(遊びの指標)も同じ物を使う。

## 完了条件(チェックできる形で)
- [ ] 世界の口に問い合わせ: WorldFrameInput::queries → WorldFrameReadback::queryAnswers(GpuWorld・ProbeWorld の両方)
- [ ] WorldCopy は sim::World だけを使う(写しの世界は呼ぶ側が作る・adoptFrom・要約は WorldTickSummary・条件は問い合わせの答え)
- [ ] 窓(frame/world_copy_runner・frame_loop)はどちらの世界でも写しを回す(新しい世界の写しは同じ形の GpuWorld)
- [ ] 遊びの指標(play_metric_measure)も問い合わせで量を測る(CPU の参照はそのまま。R-9 で新しい世界へ)
- [ ] gpu_world_copy(新しい世界で書き直し: 写し = 本物・写された本物は変わらない・答えが基準と同じ・使い直し 2 回同じ)
- [ ] window_copy_record / window_copy_play を新しい世界で(DISABLED を外す)
- [ ] release 警告 0・gpu_world・gpu_world_reference・gpu_probe_rewind・gpu_play_metric・play_metric・window_newworld_*・dxil_alloca_check(自分の差で増えない)・archmap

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

## 分けたもの・気付いたこと
