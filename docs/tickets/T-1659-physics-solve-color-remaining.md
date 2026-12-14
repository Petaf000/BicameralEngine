# T-1659 物の物理の色ごとの解の残り(2.8 ms → 2 ms 前後)

- Status: Done(2026-12-14 wt3 の作業役。ADR-0656 = 組 × 点 × 行を 1 レーンずつ配る。SolveColorList 2.69 → 1.83 ms。ブランチ t-1659-solve-color-remaining は初め t-1638-color-rounds の上に積み、T-1638〔彩色を塗り終わるまで・ADR-0653〕が main に入った後〔a0692547〕に rebase main した)
- 種類: 研究
- PC: 必須
- マイルストーン: D-746(物の物理の 1 ティックの目安 4 ms)
- 前: T-1628(SolveColorList 5.69 → 2.8 ms。ADR-0646 = 1 物 1 ウェーブ・ウェーブの中の受け渡しで 6×6 の和)

## 目的
丸めた凸 1000 個の山(RTX 3070 Ti)で、色ごとの解(SolveColorList)を 2.8 ms → 2 ms 前後にする。合計は 4.8 ms で、ほかのパス(T-1629)と合わせて 4 ms に届かせる。

## 分かっていること(T-1628)
- 1 色の時間は物の数に比例する(500 / 1000 個 = 1.38 / 2.73 ms)。
- 内訳(点の寄与をもう一度作らせる測り): 点の寄与 約 1.6 ms・和と解きと読み書き 約 1.2 ms。
- 効かなかった手: 128bit の積の 32bit の近道(分かれ道つき。遅くなった)・組の点を詰めてレーンに配る(変わらない)。色は最大 4 で、色の数を減らす余地は小さい。

## 研究の打ち切り条件
1. まず Nsight / PIX で SolveColorList の 1 ウェーブの待ちの内訳(64bit の割り算・平方根・レジスタの数と占有率・メモリの待ち)を見る。
2. 試す順(結果〔ハッシュ〕が変わる手は入れない = D-428): (a) 点の寄与の 1 行の命令を同じ値のまま減らす (b) ウェーブの解き(12 段の割り算)の待ちを減らす
   (c) レジスタを減らして 1 SM に載るウェーブを増やす。
3. どれでも 1 色の時間が 2 割以上縮まなければ、解き方そのもの(反復の数・小刻み)の見直しとしてユーザーに出す。

## 引き継ぎメモ(2026-12-14 wt3 の作業役。T-1638 の後で時間切れ・未着手)
- この巡目は T-1638(彩色を塗り終わるまで・ADR-0653)で終わった。GPU の試験の順番待ちが 1 回 10〜12 分あり、測りの回を回せなかった。
- 1000 個の山の今の値(T-1638 の後・同じビルド): 合計 4.65〜4.68 ms・SolveColorList 2.68〜2.71 ms(176 回 = 実 44 回)。
- 次にやる測り(一時の計器・コミットしない): SolveBodyInGroup の中を 3 つに分けて、それぞれを消した版の SolveColorList の時間の差を取る
  (①ReduceSystemInWave の 5 段 ②SolveSymmetric6InWave〔Scale・Factor の 12 段の割り算・BackSubstitute〕③g_bodies の読み書き)。
  T-1628 の内訳(点の寄与 約 1.6 ms・和と解きと読み書き 約 1.2 ms)の後ろ半分を割る。Nsight Compute(ncu)がランナーの PC にあるかは未確認(`job.py env` で見る)。
- 打ち切り条件は上の「研究の打ち切り条件」のまま。

## 研究の打ち切り条件(2026-12-14 wt3 の作業役が始める前に足した。上の 1〜3 を具体にした)
- 前提: ランナーの PC に Nsight Compute / PIX は無い(`job.py env` 20261213-223950 で見えない)。待ちの内訳は、同じ値を出す形を入れ替えた版の時間の差で見る。
- 見立て: 1 色の時間は物の数に比例する(T-1628)= ウェーブの命令の数で決まっている。今は 1 レーン = 組の点 1 つ(8 枠のうち使う点は平均 3 前後で、残りのレーンは空回り)
  が 3 行(法線・接線 2 本)の 44 回前後の 128bit の積を順に行う。**(a') 組 × 点 × 行を 1 レーンに通し番号で配る**と、1 レーンの命令は約 1/3、
  回しは物の行の数 / 32 回(1000 個の山で 1〜2 回)になる。足し算は 2^64 を法とするので和は同じ(ハッシュ不変)。
- 試す順と見切り(どれもハッシュ 438a03887671a542 が変わる手は入れない = D-428):
  1. (a') 行をレーンに配る。SolveColorList 2.69 ms が 2.4 ms 以下(−10 %)にならなければ戻して 2 へ。
  2. (b) ウェーブの解き(SolveSymmetric6InWave の 12 段の割り算)の時間を、解きを飛ばした一時の版との差で測り、0.3 ms を超える時だけ割り算の待ちを減らす形を試す。
  3. (c) レジスタ(占有率)は、物 250 個 = ウェーブ 250 本が 1 色で、SM 48 本に 5 本ずつしか載らないので効かないと見て試さない(測りで違えば戻る)。
- 打ち切り: 2 時間(2026-12-14 の巡目)。1〜2 のどれでも 1 色の時間が 2 割以上縮まなければ、元の条件 3(反復の数・小刻みの見直しをユーザーへ)。

## 結果(2026-12-14 wt3。RTX 3070 Ti・convex_heap 1000・240 ティック・小刻み 1・反復 10。docs/perf.md)
- 試す順 1(a')で目安に届いた: **SolveColorList 2.69 → 1.83 ms(−32 %)・合計 4.68 → 4.11 ms**。最後のハッシュ 438a03887671a542 は同じ(D-428)。
  入れた形は ADR-0656(physics_bindings.hlsli の AddPointRowsInWave・AddPointRow・LoadPointRow。狭いウェーブの GPU は前の形を AddPointsInGroup に移しただけ)。
- 試す順 2(割り算の待ち)・3(占有率)は、目安に届いたので試していない。D-746(1 ティック 4 ms)まで残り 0.11 ms は、ほかのパス(T-1629・wt4)で縮める。
- 共通の式(shaders/common の PxAddPointRows・PxAddRow など)は変えていない。行 1 本の式は PxAddPointRows の回しの 1 回と同じ呼び方。

## マージの注意
- main(ba1806e7 = T-1638・T-1644・T-1637〔組の池〕などのマージの後)の上。T-1637 の後も PointContribution の読み方〔g_incident・ManifoldIndex・g_manifolds[index].count〕は同じで、AddPointRowsInWave はそのまま合う。
- wt4 の T-1637(組の枠を池に)も physics_bindings.hlsli を広く書き換える。こちらが触ったのは SolveBodyInGroup の点の寄与の回し(関数 2 つに分けて呼ぶだけにした)と、
  その前に足した新しい関数(PointRowsOf・LoadPointRow・AddPointRow・AddPointRowsInWave・AddPointsInGroup)。T-1637 の版の PointContribution・SolveBodyInGroup は
  main と同じ(2026-12-14 に wt4 の作業ツリーで確かめた)ので、文字の衝突は出ても位置がずれるだけのはず。
  **意味の衝突の候補**: こちらは g_incident[i * g_incidentPerBody + …]・ManifoldIndex(g_currentHalf, entry & ~INCIDENT_IS_A)・g_manifolds[index].count を、
  PointContribution と同じ形で読む。T-1637 が組の一覧(g_incident)や組の番号(ManifoldIndex)の意味を変えていれば、AddPointRowsInWave の読み方も PointContribution と同じに直す。
  マージ後に convex_heap のハッシュ 438a03887671a542・impact_rounded 0〜6・gpu_physics_* で確かめる。

## 作業ログ
- 2026-12-14 wt3: 打ち切り条件を書いてから (a') を入れ、1 回の測りで目安に届いた(20261213-225623-run)。試験は下。
- 試験(2026-12-14 wt3。t-1638-color-rounds〔a9e05667〕の上): release のビルド 20261213-224812-build(警告 0。float_check はビルドの中)・
  float_check_* 5 本 + dxil_alloca_check + gpu_physics_(stack|pile|wall|stack_warp|stack_alternative|pendulum|chain|bridge) 20261213-230601-test・
  gpu_physics_(convex_drop|convex_heap|convex_heap_alternative|convex_pile_rolling〔転がりの 5 行の組〕|bridge_break|pile_gravity_change)+ gpu_crossdevice_physics_heap 20261213-233235-test・
  割れた直後の 7 場面 + impact_box_2・all_joints 20261213-233336-test。すべて通った。archmap --check OK。CPU の物理(physics_*)はコードを変えていないので回していない(T-1638 の 20261213-210353-test で通過)。
- 2026-12-14 wt3: rebase main(a0692547 = T-1638・T-1644 のマージの後)の後: release のビルド 20261214-000317-build(警告 0)・float_check_* 5 本 + dxil_alloca_check +
  gpu_physics_(stack|stack_warp|stack_alternative|convex_heap|convex_pile_rolling|bridge|impact_rounded_0|impact_box_2)+ gpu_crossdevice_physics_heap 20261214-001430-test がすべて通った。
  測り直し 20261214-001706-run: SolveColorList 1.48 ms・合計 3.44 ms・ハッシュ 438a03887671a542(同じ)。1 回目(1.83 / 4.11)より速いのは揺れ(GPU のクロック・ほかの作業ツリーとの重なり)
  と見ている。前の値 2.69 は別の時刻の測りなので、**同じ時刻に前後を測った比べは未確認**(本体がマージの後に main の前後で測ると確か)。
- 2026-12-14 wt3: もう一度 rebase main(ba1806e7 = T-1637 組の池・T-1663 などの後。衝突は docs/perf.md の行だけ)。release のビルド 20261214-011841-build(警告 0)・
  float_check_* 5 本 + dxil_alloca_check + gpu_physics_(stack|stack_warp|convex_heap|convex_heap_alternative|convex_pile_rolling|impact_rounded_0|impact_box_2|bridge)+
  gpu_crossdevice_physics_heap 20261214-014954-test がすべて通った。測り 20261214-015136-run: SolveColorList 1.49 ms・合計 3.33 ms・ハッシュ 438a03887671a542(同じ)。
  **D-746(物の物理の 1 ティック 4 ms)の目安を下回った**(この 1 回の測り。前後を同じ時刻に比べたのではない)。
