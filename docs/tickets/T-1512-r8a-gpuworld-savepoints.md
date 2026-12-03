# T-1512 R-8a 新しい世界(GpuWorld)の保存点と戻す・窓の元に戻す・巻き戻し

- Status: Done(wt6 2026-12-03。ブランチ t-1512-r8a-savepoints。t-1515-world-apply-alloca の上)
- 種類: 工学(保存点の形の選び方は【エンジン】の判断 = ADR-0583 Proposed)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-8a / 前: T-1500(R-7)・T-1501 / 次: R-8b(写しの早送り)

## 目的(1〜2 行)
新しい世界(GpuWorld)に保存点・戻すを持たせ、窓(--new-world --editor)の巻き戻し・元に戻す・プレイの止めを通す(design-rehome §3 の R-8a)。
仮の世界の保存点は丸ごと写しで VRAM の最大の使い手だった(T-1479・Q218)ので、**変わった所だけを持つ形**にする。

## 完了条件(チェックできる形で)
- [x] GpuWorld::CreateSavePoints・saveTo・restoreFrom・DiscardSavePointsAfter・SavePointTick(失敗した保存点は UINT64_MAX)
- [x] gpu_world: 写しても要約は同じ・戻して同じコマンドを足し直すと最初から流した要約と同じ(D-709 の同じ機械)・共有でチャンクが減る・プールが尽きた保存点は戻れない印
- [x] window_newworld_rewind(再生しながら巻き戻して同じハッシュ列)・window_newworld_editor(プレイ + 巻き戻し)。--auto-play(編集の状態の置く・元に戻す・やめる)は T-1513 へ分けた
- [x] release で警告 0・gpu_world・gpu_world_reference・window_newworld_*・world_port・window_place_*/window_replay_* の回帰・archmap --check
- [x] docs/perf.md に保存点の VRAM(時間は未測定)

## 【エンジン】判断(仮で進めた。ADR-0583)
作り手から見た違い:
| 案 | 戻れる範囲 | 戻す時間 | VRAM |
|---|---|---|---|
| A 丸ごと写す | 数 × 間隔(いつも) | 状態を 1 回写す | 状態 × 数(仮の世界は 333 MiB × 8) |
| **B 変わったチャンクだけ(比べて共有)= おすすめ・仮** | 同じ。プールが尽きた保存点だけ「戻れない」(巻き戻しは理由つきで断る) | 同じ | 1 個目 = 状態・2 個目から = 前から変わった量。写す時に比べる読みが状態 × 2 |
| C 書いたページの印 | 同じ | 同じ | B と同じ・比べる読み無し。ただし書く段の全部に印を足す = 土台の共通部分(§1 の 9)を変える → 新しいセルの法則が揃ってから |
- プールは今は自動 = 全部変わっても入る数(上限 256 MiB)を予約する。今の箱 32³ は状態が数 MB なので予約しても小さい。
  世界が大きくなる R-11 で「予約したリソース(tiled)で使った分だけ割り当てる」か「古い保存点から捨てる」を測って決める(ADR-0583 の残り)。
- 研究の部分は無い(比べて共有は結果が読める工学)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-03(wt6): 状態 = GpuMultires::SaveSpans(RecordReadback が読む 7 つのバッファ)を 1 KiB のチャンクに切る。保存点は「チャンク → スロット」の表・
  スロットは参照の数と空きのスタック(shaders/sim/gpu_world_save.hlsl の 5 段・common/gpu_world.hlsli の並び・engine/src/sim/gpu_world_save_point.cpp)。
  写す時は最後に写した・戻した保存点と比べる。戻すとリングを空にし CPU の待ちの数も初めから・保存点の境界の表へ(T-0548)。見出し 1 KiB だけ読み戻して失敗の印を見る。
- frame_loop の「新しい世界は保存点を持たない(R-8a)」の分かれを外した。window_newworld_editor は --auto-play に、window_newworld_rewind を足した。
- 途中で司令塔の頼みで T-1515(gpu_world_apply の alloca)を先にやった。このブランチはその上。
- release: 警告 0・dxil_alloca_check・world_port・gpu_world・gpu_world_reference・window_newworld_record/play/editor/rewind・window_place_*(4)・
  window_replay_*(record/play/editor/rewind/peek/no_packages)の 18 本合格(runner/logs/20261203-023422-test)・archmap --check OK。
  gpu_world: 刻み 0・8・16 で写しても要約は保存点なしと同じ・16 → 8 → 0 と戻して足し直すと最初から流した要約と同じ・3 個で 397 / 996 チャンク・
  プール = 1 個分の世界は刻み 8 の保存点が戻れない印になり刻み 0 へは戻れる。窓の箱 32³ は状態 3.8 MiB・保存点 8 個の置き場 31 MiB(perf.md)。
- 1 回目の試験の失敗: 2 つ目の世界の試験で同じフェンスの値を 0 から数え、待たずに読んでいた(試験の誤り)。

## 判断待ち(作り手から見た違い)
- ADR-0583(上の表)。

## 分けたもの・気付いたこと
- **T-1513**: 新しい世界で --auto-play(編集の状態で置く → (E, 1) で止まる)が「終わらなかった」。auto_play の EditSettled が
  カーソル (E, 単位 1) を待つが、GpuWorld は 1 刻み 1 単位なので単位 1 が無い。design-rehome §2.1 の「単位 0 = コマンドを当てる単位」の約束を
  GpuWorld でも守る(1 刻み 2 単位 = 当てる / 刻む に分ける)か、止まり方を世界の単位の数に合わせるかを決めて直す。
- frame_loop の CheckAutoRewindRefused・m_noSavePointReason(保存点の無い世界で断られるかの確かめ)は、どの世界も保存点を持てるようになって使われない。消すかは司令塔へ。
