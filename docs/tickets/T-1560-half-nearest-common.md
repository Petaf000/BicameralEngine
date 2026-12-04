# T-1560 f16 に詰める時の最も近い値を共通の決まりにする(design-foundation-gaps C-4)

- Status: Doing
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: 土台の共通部分(docs/inbox/design-foundation-gaps.md §3 の 6)
- 設計: docs/inbox/design-foundation-gaps.md C-4・docs/design/04-numerics-determinism.md §4 / 決定: ADR-0604(Proposed)・D-735・D-709

## 目的(1〜2 行)
液体だけが持っていた「f16 に詰める時の最も近い値」(ToHalfNearest・T-1476)を共通の置き場へ移し、気体の面のパス(今は試作)と C-5 の試作も同じ決まりで詰める。
float_check の例外(D-735)は広げない。

## 完了条件(チェックできる形で)
- [x] 共通の部品 `shaders/common/f16_pack.hlsli`(整数のビットの操作だけ・HLSL と C++)。液体の `ToHalfNearest` は名前を残して共通を呼ぶ
- [x] 試作の気体の面のパス(soft_pressure・cell_same_pass・cell_sleep)と cell_page が `f32tof16` をやめる
- [ ] release のビルド(警告 0)・`f16_pack`・`gpu_f16_pack`・`gpu_f16_pack_warp`・`gpu_liquid_pages`・dxil_alloca_check・float_check_*
- [ ] 試作の確かめ: gpu_cell_same_pass_bench(別々とまとめたがビット単位で同じ)・gpu_cell_sleep_bench

## メモ・参考
- **float_check の例外を広げずに済んだ**: 液体の形(f32tof16 の後に浮動小数点で隣と比べる)は浮動小数点なので、そのまま common へ移すと例外が広がる。
  整数のビットで最も近い値を作る形に書き直した(`F16NearestFromF32Bits(asuint(v))`)。【エンジン】の問いは無し。
- **ハッシュが変わる所**: (1) 液体: T-1476 の機械(f32tof16 が 0 へ向かう)では変わらない見込み = 真ん中は 0 に近い方にした。
  f32tof16 が最も近い値へ丸める機械では、真ん中(約 8192 回に 1 回)だけ変わる。gpu_f16_pack が液体の前の形との違いを数える(真ん中・最大越え以外は失敗)。
  (2) 試作の気体の面のパス: 変わる(0 へ向かう → 最も近い)。試作の合否は試作の中の比べなので変わらない見込み。測った値(減り方・ns / セル)は前と比べない。
- **wt5 への影響**: liquid_pressure.hlsli の差分は (a) 頭に `#include "common/f16_pack.hlsli"` 1 行 (b) `ToHalfNearest` の中身を 1 行に。名前と引数は同じ。
  wt5 が ToHalfNearest の近くを触っていれば rebase で当たるが、中身を 1 行にするだけなので解きやすい。
- soft_pressure.hlsl は main の時点で clang-format に合っていない(2 字下げ)。今回は足した数行だけで、全体の整形はしていない(wt6 の bench と当たらないように)。
- 司令塔へ: CLAUDE.md §4 の「liquid_pressure.hlsli の ToHalfNearest」を「common/f16_pack.hlsli(ADR-0604)」に直す(本体だけが直す)。gaps の C-4 を「済」に。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt3: f16_pack.hlsli(整数のビット)・液体の ToHalfNearest を共通へ・試作 4 つ・CPU / GPU の試験・04 §4・ADR-0604。
