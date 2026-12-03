# T-1515 gpu_world_apply の alloca を 0 に戻す(T-1500 の置く・つつくの後に 10)

- Status: Done(wt6 2026-12-03。ブランチ t-1515-world-apply-alloca)
- 種類: 工学
- PC: 必須
- 見積もり: 1 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)/ 前: T-1482・T-1500・T-1501

## 目的(1〜2 行)
main の release で dxil_alloca_check が落ちていた(gpu_world_apply の alloca 10。T-1482 で 0 にした後、T-1500 で世界の長さの置く・つつくを
probe_place.hlsli で当てるようにしてから)。limits.txt を上げずに 0 に戻す(CLAUDE.md §4・T-0397・T-1482)。

## 完了条件(チェックできる形で)
- [x] release で gpu_world_apply の alloca 0(limits.txt は上げない)
- [x] release で dxil_alloca_check・gpu_world・gpu_world_reference・gpu_probe_place・window_newworld_*・window_place_record/play が通る

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-03(wt6): 元は probe_place.hlsli の回しが開かれていなかったこと(release の asm で確かめた): ProbeDecodePlace の物質の回し(コマンドの
  12 語・物質 3 つ・量 3 つを動的な添字で読み書き = [12 x i32] × 2・[3 x i32] × 3・[3 x i64])と ProbeCellGasAmount・ProbeCellTotalAmount
  (セルの [8 x i32]・[8 x i64] × 2)。回しの数は全部決まっていたので FX_UNROLL を付け、数がコマンドで決まる回し(ProbePlaceEntryValid の j < i・
  ProbePlaceMaterial・ProbePlaceCell の i < count)は決まった数まで回して条件で飛ばす形にした(結果は同じ)。
- release: gpu_world_apply 10 → 0・probe_tick_apply 9 → 1(同じ道具を使う仮の世界の当てる段。limits.txt を 1 に下げた)。
  release で dxil_alloca_check・gpu_world・gpu_world_reference・gpu_probe_place・window_newworld_record/play/editor・window_place_record/play の 8 本が合格(runner/logs/20261203-021553-test)。

## 判断待ち(作り手から見た違い)
- なし(当てた結果は前と同じ。置き方の CPU の参照と GPU を比べる gpu_probe_place と、記録 → 再生のハッシュで確かめる)

## 分けたもの・気付いたこと
- なし
