# T-1540 前置和の共通の部品で器(ページの器)の段を並べて回す

- Status: Done(2026-12-04 wt3・t-1540-page-scan-dispatch。マージ待ち)
- 種類: 工学(土台の共通部分 C-1。司令塔の一旦の決定 = docs/inbox/design-foundation-gaps.md §3 の 6)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: 列 C・W(docs/design/25-requirements-reset.md §9)/ 前: T-1539(器)・T-1541(セーブポイント)・T-1489(C-6 の GPU の試作)
- 設計: design-foundation-gaps §2 C-1・§3 の 6 / T-1539「分けたもの」/ 決定: ADR-0593・ADR-0598・ADR-0601

## 目的(1〜2 行)
T-1539 の器の段(1 スレッドで番号の順に取る・返す)を、前置和(スキャン)と配る の共通の部品で多くのページを並べて回す形にする。
1 スレッドの段(CPU の参照)と像がビット単位で同じこと。C-6 の試作の前置和と配る も同じ部品にする(C-1 の「3 回書かない」)。

## 完了条件(チェックできる形で)
- [x] `shaders/common/page_scan.hlsli`(C++ と HLSL の共通。グループの中の前置和・配る数・スタック / リングの配る先)
- [x] shaders/sim/cell_page_store.hlsl の 1 つの段 = 8 つのパス(1 スレッドの CpsStep は外す)。作業の並びは cell_page_store.hlsli の CPS_SCAN_*
- [x] ctest `cell_page_store`: 並べて回す形の式(page_scan.hlsli)を CPU で写した段が 1 スレッドの段と乱数の 300 段でビット単位で同じ(プール 40・2500)
- [x] ctest `gpu_cell_page_store`: プール 64(前置和のグループ 1)と 3000(グループ 3)で、GPU の並べた段と CPU の像が 10 段ごとにビット単位で同じ・スリープしたページが変わらない・セーブポイントから戻して同じ
- [x] C-6 の試作(bench/cell_coarsen.hlsl)の CcScanLocal・CcGrant・GrantedPage を共通の部品に置き換え、`gpu_cell_coarsen_bench` の CPU のモデルとの突き合わせが今のまま合う
- [x] release(警告 0)・dxil_alloca_check・float_check・gpu_liquid_pages・gpu_world・C-5 / C-6 の試験・world_port・archmap --check

## 触る所(並走の注意)
- 新しく作る: shaders/common/page_scan.hlsli・ADR-0601。
- 変える: shaders/common/cell_page_store.hlsli(page_scan.hlsli を含める・作業の並び CPS_SCAN_* を足す。**今ある名前と並びは変えていない**)・shaders/sim/cell_page_store.hlsl(段のエントリ)・
  shaders/CMakeLists.txt(cell_page_store_step を 8 つのエントリに)・shaders/bench/cell_coarsen.hlsl(前置和の本体を共通の部品に)・tests の 2 本・map.yaml。
- **液体側(wt5)が使うインターフェース**: 液体のファイル(liquid_pressure.*)・ページの表(cell_page.hlsl の bench・multires_field_pages)は触っていない。
  器の並び(CP_*・CPS_* の既存の名前・語の位置)・CPU の CellPageStore のインターフェースは変えていない。変わったインターフェースは GPU の段のエントリだけ:
  `cell_page_store_step.cso`(1 スレッド)が無くなり、`cell_page_store_{release_scan,release_grant,release_apply,side,take_scan,take_grant,take_apply,take_clear}.cso` の 8 つ + 4 本目の UAV(作業の並び)になった。今これを呼ぶのは試験だけ(GpuWorld は器を持つが段は回していない)。

## 形(決めたこと。仮・ユーザー未確認・ADR-0601)
- 1 つの段 = 返す の前置和 → 配る(1 スレッド・フィールドごと)→ 当てる(返すページを空きのスタックの上に順位の順に積む)+ 見出しと密な並び → 取る の前置和 → 配る → 当てる(pageOf)+ 配ったページを 0 に。
  group.y / thread.y = フィールド(1 つのディスパッチで 2 つのフィールド)。バリアは 6 つ。「当てる」と「0 に」/「見出しと密な並び」は別の所を書くのでバリアなしで続ける。
- 順位はセルのページの番号の順の数え上げ = 1 スレッドで順に回した段と同じ(取れない要求の数・空きのスタックの並び・使った高さまで同じ)。
- 配ったページを 0 にするパスは CPS_CLEAR_GROUPS = 256 グループで順位を飛ばして回す(配った数は GPU だけが知るので、間接のディスパッチを使わずに決まった数で回す)。
- グループの始まりは 1 スレッドで ⌈N / 1024⌉ 個を足す(C-6 と同じ。N = 10 万ページでも 98 回)。
- ディスパッチの上限: 当てるパスは ⌈N / 64⌉ グループ ≤ 65535 → N ≤ 約 419 万ページ(足りる)。

## 判断待ち(司令塔へ。取り消しやすい一旦の決定)
- 1 スレッドの CpsStep を外した(CPU の参照が同じ順の段なので、比べの相手は CPU に一本化)。作り手から見た違い: 無い。
- C-6 の試作(捨てる試作)も共通の部品に置き換えた: 試作の中の 2 つ目の写しを消すため。作り手から見た違い: 無い。
- 【土台の共通部品の印】page_scan.hlsli は design-foundation-gaps §3 の 6(C-1 は shaders/common の 1 つの部品)のとおり。名前は gaps の仮名 page_pool.hlsli ではなく page_scan.hlsli にした(中身が前置和と配る先の式で、プールの器は持たないため)。
  リングのキュー(C-6 の空きのページ)の器は持たず、位置の式 PsRingPosition だけを置いた。C-6 を世界に入れる時(E-4)に器が要るかはそのチケットで。
- ゲームの中身へ: 無し。

## 結果(2026-12-04・RTX 3070 Ti・release)
- **既定の結果(ハッシュ)は変わらない**: 器の像は 1 スレッドの段(CPU の参照)とビット単位で同じ・器を回すのは試験だけ・GpuWorld の置き場は変えていない(gpu_world が今のまま通る)。C-6 の試作も CPU のモデルと毎ティック「厳密・同じ」。
- ctest `cell_page_store`: 並べて回す形の式の CPU の写しが 1 スレッドの段と 300 段同じ(プール 40・2500。断る要求のある場面)。
- ctest `gpu_cell_page_store`: 64 ページ(グループ 1)と 3000 ページ(グループ 3。端数: 取った 6075・返した 5375・断った 18673)の両方で 10 段ごとに CPU とビット単位で同じ・スリープした 8 ページが変わらない・セーブポイントから戻して 20 段後も同じ。
- `gpu_cell_coarsen_bench`(C-6): steady / burst / flicker の 6 場面すべて OK(量と CPU = 厳密・同じ)。`gpu_cell_sleep_bench`(C-5): EXIT 0(触っていない)。
- 通した試験: release(警告 0)・world_port・cell_page_store・float_check 5 本・dxil_alloca_check・gpu_world・gpu_liquid_pages・gpu_cell_page_store・gpu_cell_coarsen_bench・gpu_cell_sleep_bench・archmap --check。

## 分けたもの・残り
- GpuWorld が器の段を回す所(当てるパスが要求を書く・段を刻みの中に並べる)は、C の列の中身(T-1534・T-1535)が器を使う時に。段を並べる順は cell_page_store.hlsl の頭と試験の RecordStep(engine に移す時はそこから)。
- 1 段の時間(プール 1 万〜10 万ページ)を docs/perf.md に: 今の試験は正しさだけ。計る時は gpu_cell_page_store_test に --pages を足す。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt3): page_scan.hlsli・器の段の 8 つのパス・C-6 の試作の置き換え・試験 2 本(CPU の写し・3000 ページの場面)。1 回目のビルド(警告 0)と試験で全部通った。
  ランナー: timeout 25 で続けて投げた 3 本のうち 1 本が 0 バイトの .part で残った(_to_delete/from_wt3_runner_queue/ へ移して投げ直した)。
