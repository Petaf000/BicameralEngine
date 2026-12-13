# T-1653 GpuWorld をページへ移す段 3: 置く・つつく・見る体積・要約(ledger)・物質の付け替え(ADR-0643 の段 3)

- Status: Doing(2026-12-14 wt2・ブランチ t-1653-pages-stage3)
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
- [ ] Pages の道の CPU の参照とビット単位で同じ(gpu_world_pages の 4 = 置き場・ledger・区画・見る体積)
- [ ] record/play を 2 回で同じハッシュ(gpu_world_pages の 4 の 2 回目)
- [ ] ledger が置いた量と一致(gpu_world_pages の 4・cell_page_edit)
- [ ] 木の道のハッシュ不変(gpu_world・gpu_world_reference・gpu_world_copy・window_newworld_record / play)・release の警告 0・dxil_alloca_check・float_check・archmap --check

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
- 密度を書いていない凝縮相: (cell_page_edit の試験のログで数える。下の作業ログ)

## 土台に足りないもの・後へ
- 問い合わせ(WorldQuery・AnswerQueries)は Pages の道でもまだ木を読む(古い値)。段 4 でページから答える形へ。
- 同じ値に戻ったページを一様へ畳む・プールの空きが尽きた時の C-6 への要求(CC_W_PAGE_SHORTAGE)は書いていない(段 4 以降・T-1566 / T-1567)。

## 作業ログ
- 2026-12-14 wt2: cell_page_edit.hlsli(1 セルの式・範囲・一様なページを使い始める・粗いセルの割合・ledger・見る体積・付け替え)・gpu_world_pages.hlsl(5 つの段)・
  gpu_world_page_steps.cpp・CPU の参照・ADR-0654。GwRecordWord / GwCompareTick を common/gpu_world.hlsli へ・GwAddWide / GwWaveAddWide を sim/gpu_world_wide_add.hlsli へ移した(木の道の動きは同じ)。
  試験: cell_page_edit(CPU)・gpu_world_pages の 4 を段 3 の比べに替えた(段 2 の「Tree と Pages の要約が同じ」は Pages の要約がページから出るので外した)。release のビルドは通った(警告 0)。
