# T-1528 R-8b 新しい世界(GpuWorld)のスナップショットの早送り: adoptFrom(写す側)

- Status: Done(wt6 2026-12-04。ブランチ t-1528-r8b-adopt。t-1513-newworld-edit-hold の上)。残り(WorldCopy を口へ・window_copy_*)は T-1529
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(T-1513 の後の残りの時間)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-8b / 前: R-8a = T-1512・ADR-0583・T-1513 / 次: T-1529 → R-9
- 設計: docs/design/25-reset/design-rehome.md §2.1(adoptFrom)・§3 の R-8b・§4(写し = 本物は同じ機械・同じプロセスで保たれる)/ 前の形: T-0412・ADR-0198・T-0741

## 目的(1〜2 行)
GpuWorld に WorldFrameInput::adoptFrom(同じ作りの別の GpuWorld の S(firstTick) を GPU → GPU で写す)を持たせ、写し = 本物(同じ機械)を試験で確かめる。
スナップショットの早送り(WorldCopy・窓の写しのパネル)を新しい世界へ載せ替える土台。

## 完了条件(チェックできる形で)
- [x] GpuWorld::RecordFrame が adoptFrom を受ける(写す元は読むだけ・写す元の表へ替える・待っていたコマンドを捨てる・ティックの境界だけ・戻すと一緒は断る・形が違う写す元は理由つきで断る)
- [x] gpu_world: 本物を刻み 8 まで流し、写しが S(8) を写して同じコマンドで終わりまで → 最初から流した要約と同じ・写された本物の続きも同じ
- [x] release で警告 0・gpu_world・gpu_world_reference・window_newworld_*・dxil_alloca_check(main の落ちと同じ以外)・archmap --check
- [ ] (T-1529 へ)WorldCopy を sim::World の口で・条件は問い合わせの口・window_copy_* を新しい世界で(DISABLED を外す)

## メモ・参考
- 写す物 = セーブポイントが写すのと同じ状態の置き場(GpuMultires::SaveSpans: ブロック・セル・端数・数える欄・木の語・端数の空き・保存量の台帳)。
  語ごとにそのまま写す段 shaders/sim/gpu_world_adopt.hlsl(u4 = 写し先・u5 = 写す元。語の数は定数)。写す元の表は ReplaceTable で替える(同じ表でも替える)。
- 写しの VRAM は世界 1 つ分(今の窓の箱 32³ で状態 3.8 MiB。セーブポイントを持たせなければそれだけ)。
- 写すのはフレームの先頭(初めの箱の後・セーブポイントの前)。adoptFrom と saveTo は一緒に使える(写した状態をそのまま写す)。
- 呼ぶ側の約束(gpu_world_adopt.cpp の先頭): 写す元の最後のリストがティック firstTick の境界で終わった後・写す元の次のリストより前に、同じキューに投げる。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt6): engine/src/sim/gpu_world_adopt.cpp(CheckAdoptSource・RecordAdopt)と段 gpu_world_adopt.hlsl を足した。
  ValidateInput の「R-8b はまだ」を外し、写す元が同じ作りか(状態の置き場の並びと大きさ・表を替えられるか・初めの箱を写したか)を確かめる。
  gpu_world_test に CheckAdopt(写し = 本物・写された本物の続きも同じ)。SaveDriver に endTick・adoptNext を足した。

## 分けたもの・気付いたこと
- **T-1529**(R-8b の残り。工学。2 時間): sim/world_copy を ProbeSim から sim::World の口へ。今の WorldCopy は ProbeSim を持ち、条件に
  ProbeTickHash と 64³ のセル・熱の読み戻し(ProbeSpeciesAmount など)を渡す。新しい形:
  1. 写しの世界は「本物と同じ作りの World を作る関数」を呼ぶ側(frame/world_copy_runner の WorldCopyFactory)からもらう(仮の世界なら ProbeWorld・新しい世界なら GpuWorld)。
  2. 早送りは RecordFrame(adoptFrom = 本物)→ RecordFrame(単位 × N)。要約は WorldTickSummary(口の刻みの要約)。
  3. 条件の材料のセルの読み戻しを、design-rehome §2.1 の「問い合わせ」(この箱の中の物質の量の和・最高温度・しきい値以上のセルの数。答えは整数・体積で重み)に替える。
     **問い合わせの口の形は R-9(遊びの指標)と同じ物を使う = 【エンジン】判断になりうる**(作り手から見た違い: 条件を「場所の m の箱」で書くか、今の
     「世界全体のセルの配列」で書くか。前者はセルの大きさが変わっても書き直さない・後者は 64³ を毎回読み戻す)。おすすめは前者(仮で進める)。
  4. window_copy_record / window_copy_play を新しい世界(--new-world)で戻す: 止めた理由(D-521: 仮の世界の 1 ティック約 85 ms がフレームの予算を超える)は
     新しい世界の箱 32³ では当たらないはず(1 ティックの GPU 時間は未測定 → まず測る)。
  - 並走の注意: frame/world_copy_runner と frame_loop の UpdateWorldCopy を触る。再生ファイル(wt2 の R-10)は触らない。
- T-1530 は使わなかった。ADR-0588 は使わなかった(adoptFrom は design-rehome §2.1 の口の約束どおりで、作り手から見た選択が無かった)。
