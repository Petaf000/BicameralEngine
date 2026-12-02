# T-1435 GpuWorld の刻みの要約を状態の区画から・出来事のリング(付け替えの列 R-6b)

- Status: Done(wt6 2026-12-02。ブランチ t-1435-r6b-summary)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(未確認)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §2.3・§3(R-6b)/ 決定: D-726・D-709・ADR-0557 / 前: T-1434

## 目的(1〜2 行)
T-1434 の要約(セルを混ぜた整数の和)を、状態の区画の一覧(multires_state の VisitNestState)から GPU のバッファの一覧を作って求める形にし、
帳簿の量(液体・押す物質・体のエネルギー = D-709 で守る量)と GPU の出来事のリング(当てた・置いた・つついた。場所は世界の mm)を足す。

## 完了条件(チェックできる形で)
- [x] 要約が CPU の HashWholeNest と同じ並びの区画から作られる(同じ機械で CPU の要約と比べる試験。ビット一致でなく区画の一覧の一致)
- [x] 帳簿の欄(口の WorldTickSummary に欄が要る = T-1434「口に足りないもの」4)
- [x] 出来事のリング(置いた・つついた。場所は世界の mm)と読み戻し
- [x] 要約の段をグループの中で先にまとめる(広い世界で原子的な足し算を減らす。費用を docs/perf.md に)

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-02(wt6): ティックの summary の state hash = VisitNestState のうち hash に入る区画(今は 7 つ)ごとの GPU の hash(語〔セルの区画はセル〕ごとの混ぜた値の
  整数の和)を区画の順に FxHashCombine。区画の GPU の置き場は `GpuMultires::StateRegionSpans(name)`(R-8a の保存点にも使える形)、作る時に CPU の大きさと突き合わせる。
  混ぜ方は common/gpu_world.hlsli の FX_FN で CPU の `SummarizeGpuWorldNest` と共有 = 読み戻した木の summary と GPU の summary はビット単位で同じ(gpu_world_reference で確認)。
- 2026-12-02(wt6): WorldTickSummary に保存量の台帳の欄 liquidAmount・pushedAmount・bodyEnergy(既定 0)。GpuWorld は液体(表の相が Liquid の物質の µmol)だけ埋める。
  イベント: 当てる段のスレッド 0 がコマンドの順にフレームの枠のリストへ(置いた = PlaceApplied・温度を決めた = PokeApplied。場所は形の真ん中のセルの中心の mm・detail = sequence)。
  summary の段は wave の中で先に整数の和(原子的な足し算は 1 セル 5 回 → wave ごとに数回)。費用は docs/perf.md(8³ で release 16 µs/ティック・debug 65〜120 µs。広い世界の伸びは T-1467)。
- 2026-12-02(wt6): gpu_world(HW・--no-gbv)・gpu_world_reference・world_port・window_place_*・window_blank_*・window_replay_* 合格・release のビルドと gpu_world(release)合格。

## R-7 に要るもの(インターフェースに足りないもの。T-1435 の後)
1. **初めの世界の選び方**: 今は `GpuWorldOptions::start`(インターフェースの外)。窓の起動 `--world new` から LabFill / Layout と箱の形を選ぶ口(作る関数の引数で足りる。World には足さない案がおすすめ)。
2. **見る物質の選び方**: `GpuWorldOptions::viewSpecies`。窓は今 仮の世界の見る物質 3 つを使うので、同じ ID を GpuWorld に渡す道が要る(表の差し替えで ID が変わる時も。R-8)。
3. **見る体積の並びの版**: WorldViewVolume に 1 セルの語の数・版が無い(T-1434 の 2)。probe_view.hlsl が仮の世界の 4 語を前提 → GpuWorld も同じ 4 語なので R-7 では今のままで出る(wt2 の R-5 と合わせる)。
4. **保存点**: GpuWorld::CreateSavePoints(count > 0) は false。窓は編集の状態・元に戻すで保存点を作る → R-7 では「保存点なしで動く道」(作らない・戻せない表示)か、R-8a を先に。おすすめ: R-7 は保存点 0 で起動できるよう frame_loop の側で断る道を作る(取り消しやすい)。
5. **状態を読むインターフェース**: 試験は `GpuWorld::ReadState`(外)。窓の計器・指標は問い合わせ(WorldBoxQuery。R-9)で。R-7 では要らない。
6. **イベントのリングバッファ**: できた(T-1435)。窓のログ・音は今 PlaceApplied / PokeApplied を読むだけでよい。GPU 側の容量はフレーム 256 件(超えたら droppedEventCount)。

## 判断待ち(作り手から見た違い)
- なし(一旦の決定は ADR-0568: state hash は区画ごとの和を CPU で順に混ぜる・液体 = 表の相・押す物質と体のエネルギーは欄だけ 0・イベントの場所は形の真ん中のセルの中心)。

## 分けたもの
- T-1467: 広い世界での summary の段の費用を測り、固定費が主なら 1 回の起動にまとめる(急がない)。

## 土台に足りないもの
- 押す物質の印が表に無い(pushedAmount を埋められない)。押す物質を表で印にする欄は見立て・表の共通部分なので足していない。
- 体のエネルギーの置き場が世界に無い(bodyEnergy は 0)。
- GpuMultires に `StateRegionSpans`(区画 → GPU の置き場)と `RecordExternalDispatches`(u5 と定数だけ替えて続けて起動・最後にバリア 1 回)を足した(GPU の器の読む口だけ。法則の段は変えていない)。
