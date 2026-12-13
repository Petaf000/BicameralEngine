# T-1654 GpuWorld をページへ移す段 4: 温度の伝導 + スリープの見出し・ウェイク(ADR-0643 の段 4)

- Status: Todo(2026-12-14 wt2 が設計の案と引き継ぎだけ書いた。コードはまだ)
- 種類: 工学
- PC: 必須(ビルドと試験)
- 見積もり: チャット 2〜3 回分(段の中で 4a・4b・4c に割る。下)
- マイルストーン: R-13a の関門(D-750)/ 列 C
- 設計: docs/design/25-reset/design-gpuworld-pages.md §4 の段 4 / 親: T-1648・ADR-0643・D-767 / 前: T-1653(段 3 = 入口と出口・ADR-0654)/ ADR は ADR-0655 を使う(未作成)

## 目的
Pages の道(GpuWorldOptions::truth = Pages。既定は木のまま)で、温度の伝導(C-1a の形)をページの上で毎ティック回し、
ページの見出し(cell_page_store の CP_FLAG_ASLEEP・CP_H_QUIET・CP_H_WAKE)でスリープ・ウェイクする。法則は温度だけ(反応は段 5・気体は段 6・液体は段 7)。

## 完了条件
- [ ] 伝導の 1 面・1 セルの式を共通の 1 か所(shaders/common/cell_page_conduct.hlsli 仮名)・GPU の段(gpu_world_pages.hlsl に足す)・CPU の参照(sim/gpu_world_pages.cpp)
- [ ] Pages の道の CPU の参照とビット単位で同じ(整数だけ)・record/play を 2 回で同じハッシュ
- [ ] gpu_crossdevice の組に Pages の道を足して RTX と WARP で同じ
- [ ] スリープしても結果が変わらない(スリープを切った CPU の参照とビット単位で同じ = D-428)・ウェイク(置く・つつく・隣のページの縁が変わった)が 1 ティックで効く
- [ ] C-3 の bench(gpu_world_cell_pages_bench か gpu_cell_same_pass_bench)の温度だけ ≤ 0.1 ns/セル(C-1a で 0.05 = 測った)
- [ ] 木の道のハッシュ不変(gpu_world・gpu_world_reference・gpu_world_copy・window_newworld_record / play)・release の警告 0・dxil_alloca_check・float_check・archmap --check

## 案(仮・ユーザー未確認。作り手から見た違いは Pages の道だけ = 既定の世界は変わらない)
1. **物質ごとの熱の値を表から 1 回だけ作って GPU の器へ**(要約の物質の印 MakePageSpeciesMasks と同じ置き方・表の差し替えで写し直す):
   伝導率 k_i(表の thermalConductivity mW/(m·K))と体積あたりの熱容量 c_i = heatCapacity(mJ/(mol·K))÷ モル体積(mm³/mol。気体は GasReferenceMolarVolume)。
2. **セルの値は体積の割合で混ぜる**: k_cell = Σ 量_i × k_i ÷ 60000・C_cell = Σ 量_i × c_i × セルの体積 ÷ 60000(空きの体積は 0 = 真空)。
3. **面の流れは木と同じ式を呼ぶ(二重書きしない)**: heat_conduction.hlsli の HcFaceFlow と multires_conduction.hlsli の MrConductanceLimit・MrSubstep*Limit・MrSubstepCrossLevelFlow に、
   セルの値(温度 u16 → 木の温度の単位・k_cell → コンダクタンス・C_cell → 熱容量の上限 C/8)を渡す形(F = min(両側) × ΔT = C-1a と同じ min)。
   両側が同じ関数・同じ入力で同じ整数を出す(反対称)→ 熱は丸めの分を除いて保存(熱は ledger に入れない = D-709)。ΔT = ΣF ÷ C_cell を近い方へ丸める(同じ距離は 0 に近い方)。
4. **スリープは「何も変わらないページを回さない」だけにする(結果を変えない芯)**: ページの全部のセルの ΔT が 0 で、6 面の隣のページの縁のセルがこのティックに変わっていなければ CP_H_QUIET を 1 足し、
   N_s ティック続いたら CP_FLAG_ASLEEP。隣の縁が変わった・置く・つつくが当たったら CP_H_WAKE を立て、次のティックの初めに起こす。
   眠ったページは前のティックと同じ入力で同じ出力(ΔT = 0)になるので、回さなくてもビット単位で同じ(預かり・F0 は温度だけなら要らない。気体・液体の段 6・7 で C-5 の形を足す)。
5. **一様の値(一様なページ)は眠ったページと同じ扱い**: 隣との面の流れが 0 でない一様なページは、次のティックの初めに使い始める(段 3 の CpePlanMaterialize と同じ部品)。プールが尽きたら一様のまま(数えて C-6 へ = CC_W_PAGE_SHORTAGE は後)。
6. **レベルの違う隣(細かい側・粗い側)**: 面積 = 細かい側の面・距離 = 両側の辺の和の半分。粗い側は面に触れる細かいセル 4^(Δレベル) 個の流れを同じ関数で足す(ギャザー。決まった順)。
   段 4a は同じレベルの隣だけ・段 4b でレベルの違う隣・段 4c でスリープとウェイク、と割ってよい。

## 判断待ち
- 上の 1〜6 は設計 §4 の段 4 の言葉(「温度の伝導 + スリープの見出し(④ の温度の分・C-1a の形)・ウェイク(コマンド・隣)」)を読み下した一旦の決定。作り手から見た違いは Pages の道だけ。
  空きの体積を真空(k = 0・C = 0)と読むのは、空きのセルが熱を運ばない・持たないという意味になる(空気は物質として置かれている前提)。

## 作業ログ
- 2026-12-14 wt2: T-1653 の仕上げの後、案と引き継ぎだけ書いた(コードなし)。次の作業役は 4a(同じレベルの伝導 + CPU の参照 + gpu_world_pages の 5)から。
