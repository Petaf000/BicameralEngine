# T-1482 GpuWorld のコマンドを当てるパス(gpu_world_apply)の alloca を 0 に

- Status: Done(wt6 2026-12-02。ブランチ t-1482-world-apply-alloca)
- 種類: 工学
- PC: 必須
- 見積もり: 1 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)/ 前: T-1436・T-1435

## 目的(1〜2 行)
main の release で dxil_alloca_check が落ちていた(gpu_world_apply の alloca 21、T-1435 のイベントの後は 31。上限 0)。
limits.txt を上げずに、ローカルの配列を動的な添字で読み書きする所を直して 0 にする(CLAUDE.md §4・T-0397)。

## 完了条件(チェックできる形で)
- [x] release で gpu_world_apply の alloca 0(limits.txt は上げない)
- [x] release で dxil_alloca_check・gpu_world・gpu_world_reference・lab_box・gpu_lab_box・window_replay_* が通る

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-02(wt6): alloca の元は 3 つ: ① LabCommand の 16 語を、数がコマンドで決まるループ(LabContentsValid・LabApplyCommand の物質の数)で動的な添字で読む
  ([16 x i32] × 22)② LabApplyCommand の RxAddSpecies(空のセルへの差し込み = 動的な位置へ書く)③ LabSubtreeSlot の MrBlock::children[動的]([8 x i32] × 9)。
  ①② は LAB_MAX_FILL_SPECIES 回の FX_UNROLL に替え、物質は「ID が小さい物質の数 = 置き場」を全部の位置と比べて置く(RxAddSpecies で ID の順に足すのと同じ並び)。
  ③ は MR_CHILD_OF(8 つから選ぶ。T-1266 と同じ)。コマンドを写すループにも FX_UNROLL。
- 2026-12-02(wt6): release: gpu_world_apply 31 → 0・lab_box_apply 21 → 1(limits.txt を 1 に下げた)・lab_box_remap 5 のまま。
  dxil_alloca_check・lab_box・gpu_lab_box・gpu_world・gpu_world_reference(state hash は前と同じ)・window_replay_*・window_place_record/play は合格。
  window_place_tick0_record は release で「面に沿って拾った 0 / 3」で落ちた(下)。

## 判断待ち(作り手から見た違い)
- なし(当てた結果は前と同じ。CPU の lab_box_test と gpu_lab_box で確かめた)

## 分けたもの・気付いたこと
- window_place_tick0_record(release)が「面に沿って拾った 0 / 3」で落ちる: **main の release でも同じに落ちている**(本体の runner/logs/20261202-025444-test・
  wt2 の 20261202-022348-test。このブランチより前)。debug ではこのブランチで window_place_tick0_record / play とも合格。このブランチの問題ではない(司令塔へ)。
