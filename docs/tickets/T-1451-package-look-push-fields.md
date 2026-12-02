# T-1451 パッケージに物質の見え方の欄と押す物質の印を足す(網羅の検査 ①・② を本物の表で効かせる)

- Status: Done(2026-12-02 wt3。ブランチ t-1451-package-look。マージ待ち)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: 列 C
- 設計: docs/design/25-reset/design-cells.md §4.3・25 §1 の物差し ① / 決定: D-701・D-703・ADR-0562 / 前: T-1449 / 関わる: T-1450 の 2

## 目的(1〜2 行)
網羅の検査の ①(押す物質 × 各量)と ②(全部の物質に見え方)は、パッケージに欄が無いので今の表では空振りか全部誤りになる
(T-1449: 見え方 9 物質すべて誤り・押す物質の印 0)。欄の形だけをエンジンに足す(値は作り手)。

## 完了条件
- [x] 物質の欄 `look`(色・光り・透け・見えない気体は「何で見えるか」の参照)と `pushed`(押す物質)を Luau の型と読み手に足す
- [x] 描画の見え方(D-702・D-723)と同じ値を読む(二重に持たない)。光の値(光の帯)とどう分けるかを描画の設計と合わせる
- [x] 試験のパッケージ combustion_test の仮の値は試験の値として書く(ゲームの中身は非公開側。D-006)

## 結果
**欄の形**(data/types/bicameral.d.luau の `Species.look: SpeciesLook?`・`Species.pushed: boolean?`。読み手 engine/src/script/reaction_package.cpp。名前は仮):
`look = { tint = "#rrggbb", glow_cd_per_m2 = 整数, seen_by = "flame" | "heat_haze" | "reaction" }`(どの欄も省ける)・`pushed = true`。
ベイクが `BakedReactionTable::speciesLook`(sim::SpeciesLook 16 B = u32 × 4。描画がそのまま GPU へ写せる並び)と `speciesPushed` に置く(engine/src/sim/species_look.h・sim::BakeSpeciesLook)。GPU の反応の表は変わらない。

**光の値との分け方(決めたこと)**: 明るさ・透けは**光の値**(短い帯の吸い込み・照り返し・屈折。法則と描画が同じ値)で、look には書かない。look は描画だけが読む 3 つ:
色合い(明るさは使わない・黒は書けない)・光り(温度によらない発光。法則の光源ではない)・何で見えるか。
理由: 23 §2.2「一つの値は一つの意味(通しやすさ = 1 − 吸い込み)」・D-621「色合いは描画だけ」・D-628「描画だけの光は法則の光源ではない」。透けを look に持つと光の値と二重になり、日の当たり(法則)と見え方が食い違う。
描画の今のコード(render/probe_view・shaders/render/probe_view.hlsl)は温度と抽出の物質の枠を塗るデバッグの表示だけで、物質ごとの見え方を読む所が無い → 「同じ値」はベイクした speciesLook 1 か所にし、検査 ② も描画もそれを読む形にした(描画は触っていない)。
**それ自体が見える** = 短い帯の吸い込み > 0・屈折 > 1・光り > 0 のどれか(照り返しだけは数えない: 光の値の照り返しは吸い込みで重み付けるので、吸わない気体の照り返しは効かない)。look を書かなくても光の値から決める。

**検査 ②(tests/cell_rows_table.h)**: look が無い → 誤り / それ自体は見えず seen_by も無い → 誤り / `flame` は入る物か相手になる行が要る・`reaction` はそれ自体が見える物(帳簿でない)を出す行が要る(無ければ誤り)・`heat_haze` はいつも通る / 押す物質がそれ自体では見えない → 注意(D-701 の芯の案)。
**検査 ①** は写しの pushed(パッケージの印)を読む(前は試験の中で仮の魔素に印を付けていた)。

**今のパッケージ(combustion_test)に流した結果**: 誤り 10・注意 6 → **誤り 2・注意 7**(② は 誤り 9 → 0。酸素〔写しでは酸素の不足〕は燃える行の相手で炎・水蒸気は凝縮の行で出来る水で見える、が実際に効いて通る。
① は印が届いて 誤り 1〔mana_test × 液体: 行も引きずりも無い〕・注意 2)。残りは 0 形 1(触媒 + 酸素の不足の行)・③ 明滅 2 と空き 1・④ 2(T-1449 のまま。値は作り手)。
試験の値: combustion_test/species.luau に現実の物質 10 の色合いか seen_by と、仮の魔素の `pushed = true`・色合い・光り 20 cd/m²(**試験の値**。ゲームの中身ではない。D-006)。real_matter(標準パッケージ)には書いていない。

## 判断待ち(司令塔へ。どれも仮〔ユーザー未確認〕で進めた・取り消しやすい)
- **【エンジン】色合いの明るさ**: 案 A(仮・おすすめ)tint の明るさは使わず、暗さ・白さは光の値の照り返しで書く(`#202020` と書いても暗くならない。黒は読み手が断って理由を出す)/
  案 B tint の明るさから短い帯の照り返しを導く(1 か所で書けるが、色を変えると日なたの暖まり方〔法則〕が変わる = D-621 に反する)。作り手から見た違い: 煤を黒くするのに書く欄が tint か光の値か。
- **【エンジン】押す物質がそれ自体で見えない時**: 注意(仮)か誤りか。D-701 の芯の案「押す物質はいつも見える」をユーザーが確かめたら誤りにする(1 行の変更)。作り手から見た違い: 透明な押す物質を書けるか。
- **【エンジン】何で見えるかの書き方**: 決まった 3 語(仮)か、行の名前・物質の名前を参照する形か。3 語なら描画が決まりを 3 つ持つだけで済み、検査も行から効くかを確かめられる。参照にすると「石灰水に通すと白く濁る」の物質を名指しできる。おすすめ 3 語のまま(足りなくなったら語を足す)。
- 見え方の書き忘れを**本物のベイクの誤り**にするのは T-1450 の段 3(検査を engine/src/sim へ移す時)。その時、標準パッケージ real_matter・場面 grass_fire_river・試験の中で作る表(reaction_test_table の hydrogen・ozone など)に look が要る(値は作り手 / 試験の値)。今のベイクは誤りにも警告にもしない(警告の数を数える試験が多い)。
- ゲームの中身へ: 押す物質(魔素)の色合い・光り・何で見えるか(値で選べる)。

## 分けたもの
- 描画が物質の見え方(speciesLook)と seen_by の 3 つの決まり(炎・陽炎・行で出来る物)を読む = T-1458(R 列の描画の作り替えの時)。
- 押す物質の印を GPU の物質の表(新しい行の形の物質の語 CR_SPECIES_PUSHED)へ = T-1450 の段 2(試作のベイクは既に pushed から立てる)。

## 土台に足りないもの
- 無し(sim::World の口・欄の型・当てる段は触っていない。BakedReactionTable に CPU だけの列を 2 つ足した)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt3): T-1449 で起票。
- 2026-12-02(wt3): 形 engine/src/sim/species_look.h(SeenBy・SpeciesLookDefinition・SpeciesLook 16 B)、読み手 reaction_package.cpp(look・pushed。色合い・光り・seen_by の書き方の誤りは場所付き)、
  ベイク reaction_table.cpp(BakeSpeciesLook・speciesLook・speciesPushed)、型 bicameral.d.luau、試験の値 combustion_test/species.luau。
- 検査 ② を光の値から決める「それ自体が見える」と seen_by の決まりが効くかに直し(tests/cell_rows_table.h)、写し(cell_rows_test §4)は look・pushed をパッケージから読む。① ② が本物の表で効くことを合否に入れた。
- 試験: debug の reaction_package(読み方・誤り 9 種・GPU の表が変わらない)・cell_rows・luau_type_check・luau_package・blank_world・reaction_replay_table 合格。release のビルド(362 秒)・float_check 4 種・cell_rows・reaction_package など 10 本合格・gpu_cell_rows_bench --check-only 合格・archmap --check OK。
