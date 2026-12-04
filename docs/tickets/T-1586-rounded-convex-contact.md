# T-1586 塊の当たりを丸めた凸に・転がりの抵抗は丸めの接触だけ(T-1555 の本 4b)(工学)

- Status: Todo(2026-12-04 wt4 の作業役が起票。本 4 = T-1585 で 2 時間を使ったので手を付けていない。下の「引き継ぎ」から始める)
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
- [ ] float_check: 例外のファイル以外は今のまま落ちる(shaders/CMakeLists.txt の BICAMERAL_FLOAT_ALLOWED に当たりの式のファイルだけを足す。同じ所のコメントを D-749 に直し、CLAUDE.md §4 の一覧と合わせる)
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

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt4): 起票(本 4 = T-1585 の後の引き継ぎ)。
