# T-1591 丸めた凸の当たりを GPU に(T-1555 の本 4b ②)(工学)

- Status: Todo(2026-12-04 wt4 の作業役が T-1586 から分けた)
- 種類: 工学 / PC: 必須(GPU)/ 見積もり: 1〜2 本(1 本 2 時間)
- 親: T-1586・T-1555 / 決定: D-748(割れた欠片の当たりは丸めた凸・転がりの抵抗は丸めた凸の接触だけ)・D-749(当たりの式だけ float)・D-746(物の物理の 1 ティックの目安 4 ms)/ ADR-0620

## 目的
CPU の手本(T-1586 ①)の丸めた凸の当たりを GPU の物の物理(shaders/sim/physics_*)に入れる。今の GpuPhysics は凸の物の場面を断っている。

## 完了条件
- [ ] 凸の組 1 つ = 1 ウェーブ(試作 tools/physics_lab/convex_contact_gpu.hlsl の形)。式は shaders/common/physics_convex_contact.hlsli の関数を使う(池は PX_CV_* のマクロ・g_convex* の器)
- [ ] float は当たりのパスのシェーダーだけ(dxil_float_check の例外の範囲をユーザーに確かめる。CLAUDE.md §4)。物の解きのシェーダーの DXIL に float が無い
- [ ] GPU = CPU は許容誤差つき(当たりの有無の差 1 % 未満。D-709)・同じ機械で 2 回一致・箱だけの場面は前と同じハッシュ
- [ ] 1 ティックの費用(丸めた凸の組の数ごと)を docs/perf.md に(目安 4 ms は本 7 の合格線)
- [ ] gpu_physics_pile_rolling を消すか丸めた凸の山に替える(箱には転がりの行が付かなくなった = pile と同じ動き)
- [ ] release で警告 0・dxil_alloca_check・archmap --check

## 作業ログ
- 2026-12-04(wt4): 起票。
