# T-1653 GpuWorld をページへ移す段 3: 置く・つつく・見る体積・要約(ledger)・物質の付け替え(ADR-0643 の段 3)

- Status: Done(2026-12-14 本体 43 回目が main へマージ・試験合格・push)/ 前: Review(2026-12-14 wt2・ブランチ t-1653-pages-stage3 = 試験が通りマージ待ち)
- 種類: 工学
- PC: 必須(ビルドと試験)
- マイルストーン: R-13a の関門(D-750 = 既定の世界の切り替えは気体・液体・物が新しい世界に入ってから)/ 列 C
- 設計: docs/design/25-reset/design-gpuworld-pages.md §3・§4 の段 3 / ADR-0654(Proposed)/ 親: T-1648・ADR-0643・D-767(置き場は 48 B のページへ)・
  T-1652(段 2 = 表・プール・一様の値・ADR-0648)

## 目的
Pages の道(GpuWorldOptions::truth = Pages。既定は木のまま = 段 8 の T-1656 まで)で、置く・つつく(粗いセルには体積の割合で)・見る体積・
要約(ledger = レベル 0 のセルの体積の 1/60000 の整数)・表の差し替えの物質の付け替えをページの上で動かす。法則(伝導・反応・気体・液体)は段 4 から。

## 完了条件
- [x] 1 セルの式を共通の 1 か所(shaders/common/cell_page_edit.hlsli)・GPU の段(shaders/sim/gpu_world_pages.hlsl)・CPU の参照(sim/gpu_world_pages.cpp)
- [x] GpuWorld の Pages の道: 当てる単位・要約(ledger + ページの区画のハッシュ)・見る体積・付け替え・物質の印(sim/gpu_world_page_steps.cpp)
- [x] Pages の道の CPU の参照とビット単位で同じ(gpu_world_pages の 4 = 置き場・ledger・区画・見る体積)
- [x] record/play を 2 回で同じハッシュ(gpu_world_pages の 4 の 2 回目)
- [x] ledger が置いた量と一致(gpu_world_pages の 4・cell_page_edit)
- [x] 木の道のハッシュ不変(gpu_world・gpu_world_reference・gpu_world_copy・window_newworld_record / play)・release の警告 0・dxil_alloca_check・float_check・archmap --check

## 判断待ち(仮で進めたもの)
- **Q241【エンジン】要約の ledger と置くコマンドの量の単位を µmol から体積へ替えるか**: おすすめ = 体積を **仮(ユーザー未確認)** で入れた(ADR-0654 の 2)。
  作り手から見た違い(Pages の道だけ): 要約の液体・押す物質の量が体積の単位(1 単位 ≈ 2.08 cm³)の整数で、輪で細かくしても粗くしても同じ値・
  置く量はセルの体積の割合へ直る(切り捨て・u16 で止まる)。
  **Q241 が µmol になったら直す所**: (1) sim::GpuWorldPlaceUnits(engine/src/sim/gpu_world_pages.cpp。直す所はここ 1 つ)で直さず µmol のまま
  リングへ入れ、(2) cell_page_edit.hlsli の CpeApplyPlace の量を µmol からセルの単位へ GPU で直す(モル体積の表が要る)か、入口で直したまま
  (3) 要約(gpu_world_pages.hlsl の SummarizeWorldPages・CPU の SummarizeGpuWorldPages)で物質ごとのモル体積を掛けて µmol へ戻す
  (ledger は丸めの分だけ揺れ、差 0 で比べられなくなる = 設計 §6 の B)。WorldTickSummary::liquidAmount の説明も直す。
- **気体の基準のモル体積**(段 2 の仮 24 465 000 mm³/mol): おすすめどおり **世界の基準の大気(一番低い点の温度・地面の圧力)から R × T ÷ P** に替えた
  (GasReferenceMolarVolume)。大気の無い世界(ブランク)だけ 298.15 K・101 325 Pa(SI の標準の状態 = 世界の中身ではない)。
- 一旦の決定(作り手から見た違いは Pages の道だけ): 一様なページは置く時に空きスロットを使い始める(尽きたら当てない)・木は Pages の道では刻まない・
  実験室の箱のコマンド(LAB_COMMAND_*)は Pages の道では当てない・物質が消える表の差し替えは断る(段 5 で決める)。
- ゲームの中身へ: なし。

## 数え(段 2 の残り = design-gpuworld-pages §8)
- 密度を書いていない凝縮相: **0 種**(2026-12-14 cell_page_edit_test のログ。試験の表 = 燃焼の試験のパッケージ + 標準の物質〔data/standard/real_matter〕の凝縮相 4 種
  = 黒鉛・水・氷・セルロースは全部に density_kg_per_m3 がある。標準の real_matter の凝縮相もこの 4 種だけ)。
- 気体の基準のモル体積: 試験の表(標準の基準の大気あり)で 24 617 209 mm³/mol(段 2 の仮の 298.15 K・101 325 Pa は 24 465 000)。

## 土台に足りないもの・後へ
- 問い合わせ(WorldQuery・AnswerQueries)は Pages の道でもまだ木を読む(古い値)。段 4 でページから答える形へ。
- 同じ値に戻ったページを一様へ畳む・プールの空きが尽きた時の C-6 への要求(CC_W_PAGE_SHORTAGE)は書いていない(段 4 以降・T-1566 / T-1567)。

## 作業ログ
- 2026-12-14 wt2: cell_page_edit.hlsli(1 セルの式・範囲・一様なページを使い始める・粗いセルの割合・ledger・見る体積・付け替え)・gpu_world_pages.hlsl(5 つの段)・
  gpu_world_page_steps.cpp・CPU の参照・ADR-0654。GwRecordWord / GwCompareTick を common/gpu_world.hlsli へ・GwAddWide / GwWaveAddWide を sim/gpu_world_wide_add.hlsli へ移した(木の道の動きは同じ)。
  試験: cell_page_edit(CPU)・gpu_world_pages の 4 を段 3 の比べに替えた(段 2 の「Tree と Pages の要約が同じ」は Pages の要約がページから出るので外した)。release のビルドは通った(警告 0)。
- 2026-12-14 wt2: CPU の試験 cell_page_edit・cell_page_table(気体の参照を GasReferenceMolarVolume に直した)・cell_page_store・cell_plane_layout・dxil_alloca_check が通った。
  気付いて直した: 段 2 の試験 2(セーブポイント)は表・プール・一様の値に意味の無い値を写してから刻む → Pages の道の要約が壊れた表の入り口でプールの外を
  読みうる(ルートの UAV は範囲を見ない = 機械が落ちうる)。cell_page_edit.hlsli の CpeEntryValid(スロットの番号がプール・一様の値の数の中か)で
  要約・解く・見る体積が範囲の外を読まない形にし、段の定数を 8 語(4 = プール・5 = 一様の値のスロットの数)にした。直す前の gpu_world_pages_test.exe は
  GPU の順番待ちの間に _to_delete/from_wt2/ へ退けた(流れなかった = Not Run)。
- 2026-12-14 wt2(再開): GPU で gpu_world_pages を流して 2 つ直した。(1) Pages の道の要約で区画のハッシュの段の出口(u4 = GpuMultires の外の器 0)を
  要約へ結んでいなかった → 前の段(保存点)の置き場へ足し、保存点の見出しの失敗の印が立って「プールが尽きて写せなかった」になった
  (gpu_world.cpp の RecordSummarize で nest.SetExternalViews(summary, 0))。(2) 試験の 4 の球の置くが大きさ 2・3 に半径を入れていた →
  球は大きさ 1 だけ(cell_edit.hlsli の CellEditDecodePlace は大きさ 2・3 が 0 でない球を読まない)なので刻み 1・13 の球が置かれなかった
  (CPU の参照も同じく読まないので GPU と CPU は合い、置いた量との比べで分かった)。直した後 gpu_world_pages は通った(段 3 の比べ・record/play の 2 回目とも)。
- (前の作業役の)引き継ぎ: rebase main(t-1652 は main に入った)→ release のビルド → GPU の試験(gpu_world_pages は初回のシェーダーのキャッシュで 10〜15 分・上限 1800 秒)を
  順に投げた。gpu_world_pages の 4(段 3 の比べ)はまだ一度も GPU で流していない。落ちたら: 区画のハッシュ・使う印(器の段がスロットを返すか)・見る体積の順に疑う。
- 2026-12-14 wt2: rebase main(t-1644 の後)→ release のビルド(警告 0)→ CPU の cell_page_*・cell_plane_layout・float_check_*・dxil_alloca_check(10 本)と
  GPU の gpu_world・gpu_world_pages・gpu_world_reference・gpu_crossdevice_world・gpu_world_copy・window_newworld_record / play(7 本)が通った・archmap --check OK。
