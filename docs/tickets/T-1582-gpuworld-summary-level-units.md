# T-1582 GpuWorld の要約の帳簿の量(エネルギー・液体)を細かいレベルでも正しく数える

- Status: Done(2026-12-04 wt2。ADR-0619 Proposed)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(R-12 の続き。T-1557 の残り)
- 設計: docs/design/25-reset/design-rehome.md §2.3 / 決定: D-709(帳簿は液体・押す物質・体のエネルギーだけ)/ ADR-0614・ADR-0015 / 前: T-1557・T-1435
- **土台の共通部分に触った**: 刻みの要約の段(帳簿の共通部分。gpu_world.hlsl の SummarizeWorld・CPU の SummarizeGpuWorldNest)の
  数え方と、要約の並び(common/gpu_world.hlsli。32 語 → 36 語)。形の変更は余りの 4 語を後ろに足しただけ(区画の上限 12 は同じ・
  WorldTickSummary の形は同じ)。

## 目的(1〜2 行)
細かくした箱で、要約の energy・liquidAmount が細かい所を 8^レベル 倍に数えていた(ADR-0614 の未決)のを、セルの体積で正しく数える
(D-709 の帳簿は細かさで値が変わらない)。CPU の参照も同じ式。

## 完了条件(チェックできる形で)
- [x] GPU の要約の段と CPU の参照が、レベル k のセル(単位 8^-k)の和をレベル 0 の単位の整数部と 8^-7 の単位の余りに分けて足す
      (common/gpu_world.hlsli の GwSplitLevelAmount〔量〕・GwSplitLevelEnergy〔エネルギー。負になりうるので算術シフト〕・GwJoinLevelAmount)
- [x] 細かくする前と後で液体の量・エネルギーの要約が厳密に一致(整数。切り捨ての値 = 本当の和の切り捨て。丸めの幅 0。
      レベル 8 以上だけ、足す塊〔8 セル〕ごとに 8^-7 未満を切り捨てる = 今の実験室は 2 段までなので起きない)
- [x] 別に数えた厳密な値(試験の中でレベルごとの和を一番深い単位にそろえて割る)とも同じ(正と負のエネルギーが混ざる場面)
- [x] 既定の世界(細かくしない)の要約の値とハッシュは変わらない(レベル 0 は余り 0・整数部は前と同じ和)
- [x] release 警告 0・gpu_world_reference ほか(作業ログ)

## 判断(仮で進めたもの・ADR-0619。【エンジン】作り手から見た違い)
- 細かくした実験室の要約のエネルギー・液体の量は、レベル 0 の単位(µmol・mJ)の切り捨て。細かくする前と後で同じ値。
  代案: レベルごとの和を別の語に(語がレベルの数だけ要る)・ブロックごとに割って丸める(細かいブロックの数だけずれる・波の大きさで値が変わる)。
- 要約の並びは 36 語(余りの 4 語を後ろに)。区画は 12 個のまま。

## メモ・参考
- 最初の形はエネルギーも符号なしでずらしていた: スレッドの和が負だと 2^(64-3k) ずれる(負のスレッドの数が 8^k の倍数なら mod 2^64 で
  消えるので、一様な場面の試験では見えなかった)。エネルギーは算術シフト(-∞ 向きの切り捨て)に直し、試験に正と負が混ざる場面を足した。
- 帳簿の残り(押す物質・体のエネルギー)は要約にまだ無い。新しい世界に入る時に同じ関数で数える(ADR-0619 の未決)。
- 仮の世界(GpuLabBox・プローブ)の要約は触っていない(古い世界を退かせる時に消える)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2(t-1582-refine-ledger。t-1557-lab-refine の先頭から・後に main へ rebase): 要約の段と CPU の参照をレベル 0 の単位の
  整数部 + 8^-7 の余りで数える形に(ADR-0619 仮)。要約は 36 語。最初は符号なしでずらしてエネルギーの負の和がずれた → 算術シフトに直し、
  試験に正と負が混ざる場面を足した。gpu_world_reference(RTX 3070 Ti): CPU の帳簿「ブロック 2 → 11・液体 1020000000000 µmol・
  エネルギー -291413794240000 mJ が細かくする前と後で同じで、別に数えた厳密な値とも同じ」・GPU「細かくしたブロック 9 個・帳簿は細かくする
  前と同じ・CPU の参照との差 0」。既定の世界のハッシュは変わらない(window_newworld_play_strict ほか)。release 警告 0・archmap --check OK。
  rebase の前に通した: dxil_alloca_check・float_check 系 5 本・world_port・lab_box・gpu_lab_box・gpu_world・gpu_world_reference・gpu_lab_world・
  gpu_world_copy・gpu_play_metric・window_lab* 6 本・window_newworld_* 9 本。
- 同日 rebase(main = t-1557・t-1587 R-13a-3 ほかを入れた後。衝突なし): release 警告 0。dxil_alloca_check・float_check 系 5 本・world_port・
  lab_box・gpu_lab_box・gpu_world・gpu_world_reference・gpu_lab_world・gpu_world_copy・gpu_play_metric・window_lab* 6 本・window_newworld_* が通った
  (GPU の組 23 本)。dxil_alloca_check は 1 回目に、main で消えた覗き窓の古いシェーダー(multires_peek_extract・mirror の .asm・.cso)が
  ビルドの出力に残って落ちた → 最上階層の _to_delete/from_wt2_release_stale_peek/ へ移して通した(コードの問題ではない)。
