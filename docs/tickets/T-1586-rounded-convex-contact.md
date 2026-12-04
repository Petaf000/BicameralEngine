# T-1586 塊の当たりを丸めた凸に・転がりの抵抗は丸めの接触だけ(T-1555 の本 4b)(工学)

- Status: In progress(2026-12-04 wt4: ① CPU の手本と式のファイルまで。② GPU のパス = T-1591・③ 7 場面の比べ = T-1592 に分けた)
- 種類: 工学(形は D-748・D-749 で決まった。当たりの式は試作 tools/physics_lab の convex_collision・convex_contact_gpu にある)
- PC: 必須(GPU。gpu_physics_* と physics_*)
- 見積もり: 2〜3 本(1 本 2 時間。① CPU の手本と式のファイル ② GPU のパス ③ 7 場面の比べ)
- マイルストーン: 25 §9 の列 O(T-1555 の本 4b)
- 設計: docs/design/25-reset/design-objects.md §1.3 / 決定: D-748(割れた欠片の当たりは丸めた凸・転がりの抵抗は丸めた凸の接触だけ)・
  D-749(当たりの式だけ浮動小数点を許す = 液体の圧の解き liquid_pressure と同じ扱い。同じ機械・同じ入力で同じ結果は守る)・
  D-746(物の物理の 1 ティックの目安 4 ms。本 7 の合格線。ここでは費用を記録するだけ)/ 洗い出し: gaps D-4

## 目的(1〜2 行)
塊の当たりの形を「ボクセルの中心の凸包をボクセルの半分で丸めた形」(physics_lab の roundedpc)にし、転がりの行を丸めの部分の接触だけに付ける(D-748)。
当たりの式(接触の点・法線・深さ)だけ 32bit float(D-749)で、物の解き(AVBD)は整数のまま。

## 完了条件(T-1555 の表の本 4b の合格)
- [ ] 7 場面(physics_lab の impact と同じ)で割れた直後の重なりが箱の約 1/4・同じ機械で 2 回の実行が一致・箱だけの場面のハッシュが変わらない
- [ ] CPU の手本と GPU は許容誤差つき(当たりの有無の差 1 % 未満。D-709)
- [x] float_check: 例外のファイル以外は今のまま落ちる(shaders/CMakeLists.txt の BICAMERAL_FLOAT_ALLOWED に当たりの式のファイルだけを足す。同じ所のコメントを D-749 に直し、CLAUDE.md §4 の一覧と合わせる)
- [ ] 1 ティックの費用を docs/perf.md に(丸めた凸の当たりの組の数ごと。目安 4 ms は本 7 の合格線)
- [ ] release で警告 0・dxil_alloca_check・archmap --check

## 引き継ぎ(2026-12-04 wt4。本 4 = T-1585 の後)
- 始める所: ブランチ t-1585-convex-contact の先頭(物の連立の CPU の手本が入っている)か、それが main に入った後の main。
- 式の元: tools/physics_lab/convex_collision.{h,cpp}(double。CollideCores + 丸め〔深さと点を半径ぶんずらす・法線は凸包どうし〕+ 4 点に減らす)と
  tools/physics_lab/convex_contact_gpu.hlsl(float。凸の組 1 つ = 1 ウェーブ 32 スレッド。T-1546 で 12000 組 0.39〜0.47 ms)。
- 置き場(案): 式は新しいファイル `shaders/common/physics_convex_contact.hlsli`(CPU の手本と GPU で共通。C++ でもコンパイルできる形 = fixed.hlsli の約束)。
  入力は整数の姿勢(2^-20 m・Q30)を float に直す所から、出力は今の PxContactGeometry(整数)に直す所まで、をこのファイルの中に閉じる
  (float が物の解きへ漏れない。float_check の --allow はこのファイルだけ)。
- 塊の欄(gaps D-4。塊の中 8 B): 凸の数 u8・凸包の池の始まり u32・丸め。PxBody は 472 B(static_assert)なので、欄を足すと GPU の並び(physics_bindings.hlsli)も直す。
  凸包の池(頂点・面・辺・面の頂点の輪)は物ごとではなく 1 つの池。箱(今の PxBody)は「凸の数 0 = 箱」で前の道をそのまま通す(箱だけの場面のハッシュを守る)。
- 転がりの行(D-748): 今は全部の接触点に転がりの行 2 本(T-1555 本 1。PxUsesRow・PxManifold.rollingQ16)。丸めの部分の接触(丸めた凸どうしで、深さを半径ぶんずらした点)だけに付ける。
  形は「接触点の印(丸めの接触か)」を PxContactPoint の空き(feature の上位ビットなど)に持ち、PxUsesRow を点の印でも絞る案(GPU の並びを変えない)。箱どうし・平らな面の接触には付けない。
  スピン(法線の回り)の抵抗は入れないまま・組の係数は両方の大きい方(どちらも仮のまま。D-748 で変えていない)。
- 7 場面: エンジンに割れが無い(T-1492 の残り)。physics_lab の impact の割れた直後の塊(位置・凸包)を場面のファイルに書き出して、エンジンの PhysicsScene に読む道具が要る(先にそれを作る)。

## 結果(① 2026-12-04 wt4・t-1586-rounded-convex。置き方は ADR-0620〔丸めた凸の当たりは float の式 1 ファイルに閉じる〕)
- 式 `shaders/common/physics_convex_contact.hlsli`(32bit float。試作の CollideCores + 丸め + 4 点に減らすを移した。入口と出口は整数)を
  float_check の例外に足した(BICAMERAL_FLOAT_ALLOWED・CLAUDE.md §4 の②)。凸包の池 `engine/src/sim/physics_convex.{h,cpp}`(格子の整数で厳密に)。
- 場面 `convexShapes` + 物の `convex`。PxBody の空き unusedMaterial → `convexHull`(0 = 箱。472 B のまま)。凸と当たる組だけ凸の式(箱どうしは前のまま)。
- 転がりの行は特徴のビット 29(PX_FEATURE_ROUNDED)の点だけ(`PxUsesRow(r, rollingQ16, feature)`。GPU も同じ関数)。
- GPU は凸の物の場面を断る(T-1591 で入れる)。
- 試験(release・rebase の前の t-1585 の上): physics_convex(新。立方八面体の凸包 = 頂点 12・辺 24・面 14 / 角のある凸の立方体が箱と同じ 0.50000 m に止まる /
  芯 0.8 m + 丸め 0.1 m の立方体が 0.50000 m・速さ 0 / 丸めた立方八面体 6 つの山が 4 s で一番低い中心 0.3125 m・食い込み 0.06 mm / 2 回で一致)・
  physics_rolling(柱を丸めた凸に: 係数 0 で倒れる・0.5 で立つ・**箱の柱は 0.5 でも係数 0 と同じ**)・physics_* の残り(箱だけの場面のハッシュ)は通った。
- 仮(ユーザー未確認): 丸めの和 > 0 の組の点は全部「丸めの接触」(平らな面どうしの 4 点にも転がりの行)・接線の回り 2 本だけ・組の係数は大きい方(D-748 のまま)・
  凸の物の質量と慣性と押す光線は halfExtent の箱のまま(割れの道具が凸の体積から作る)・1 つの物に凸包 1 つ(凸のまとまりは割れの本)。
- 作り手から見た違い: 箱に付けた転がりの抵抗の係数は効かなくなった(gpu_physics_pile_rolling は pile と同じ動きの比べになった。消すか丸めた凸の山に替えるのは T-1591)。

## 引き継ぎ(② T-1591・③ T-1592)
- ② GPU(T-1591): 凸の組 1 つ = 1 ウェーブ(試作 convex_contact_gpu.hlsl の形)。式のファイルの小さい関数(置く・面の問い・辺の問い・切り抜き・減らす・整数へ)を使い、
  池を g_convexHulls / g_convexVertices / g_convexFaces / g_convexEdges / g_convexLoops の器で渡す(PX_CV_* のマクロ)。式のファイルを include する GPU のシェーダーは
  dxil_float_check の例外の範囲をユーザーに確かめる(CLAUDE.md §4)。PxCvCandidates(候補 64 個)を 1 スレッドの局所に持つと alloca になる = groupshared に。
  GPU = CPU は許容誤差つき(当たりの有無の差 1 % 未満)。1 ティックの費用 → perf.md。HLSL でこのファイルをコンパイルした確かめもここで(今は C++ だけが読む)。
- ③ 7 場面(T-1592): physics_lab の impact の割れた直後の塊(位置・ボクセルの中心の点・丸め)を場面のファイルに書き出す道具 → PhysicsScene に読む →
  重なりが箱の約 1/4・2 回で一致。支えの点で頂点を 32 に減らす所は書き出す側(試作の SelectSupportPoints)で。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4): 起票(本 4 = T-1585 の後の引き継ぎ)。
- 2026-12-04(wt4・t-1586-rounded-convex): ① CPU の手本と式のファイル(ADR-0620)。physics_convex・physics_rolling ほか physics_* が通った。② を T-1591・③ を T-1592 に分けた。
