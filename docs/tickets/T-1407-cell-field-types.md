# T-1407 C-0 欄の型(u8・u16・f16)と「頁の面に置く」印・頁の面の並びを登録から出す

- Status: Done(2026-12-01 wt3。ブランチ t-1407-c0-c1。マージ待ち)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: 列 C(docs/design/25-requirements-reset.md §9)
- 設計: docs/design/25-reset/design-cells.md §1.1〜§1.3・§7 / 決定: D-709・D-726・ADR-0548 / 次: T-1408(C-1)

## 目的(1〜2 行)
新しいセル(48 B)の欄を、今の欄の登録(state_field)の上に書けるようにする。並び(頁の 5 枚の面)は手で書かず登録から出す。今の欄は変えない。

## 完了条件(チェックできる形で)
- [x] `SF_TYPE_U8`・`SF_TYPE_U16`・`SF_TYPE_F16` と `SF_FLAG_PAGE_PLANE`(頁の面に置く・密)を足した(shaders/common/state_field.hlsli)
- [x] `SfDescValid` の決まり: 保存量は U16 か整数(U8・F16 は保存量にしない)/ F16 は頁の面だけ・SAME・保存量でない / 頁の面の欄は真実のセル・面の欄・U8 / U16 / F16・ハッシュに入る・1 セル 16 B 以内・内訳 / 配り手 / この刻みだけ / 導かれる値の印を持たない
- [x] `SfValueFits` に U8(0〜255)・U16 / F16(0〜65535。F16 は半精度のビット)
- [x] 面の並びの関数 `SfMakePlaneCursor`・`SfPlaneSlotOf`・`SfPlaceOnPage`・`SfPlaneCellBytes`・`SfPlanePageBytes`(CPU と HLSL の共通。配列なしで値を受けて値で返す)。design-cells §1.1 の順の登録で 面 5 枚(8・16・8・8・8 B)・頁 24 KB が出る
- [x] 試験 `cell_plane_layout`(新しく足した。tests/cell_plane_layout_test.cpp)が通る
- [x] 今の欄の試験(field_storage・field_owner・placement_refine・multires_state・multires_sparse・GPU の field_*)が通る

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-01(wt3): 実装。面の並びの規則 = 欄を登録の順に 2 B 単位で積み、今の面に収まらなければ面を閉じて新しい面を開く(面の 1 セルは開いた時の最初の欄で 8 B か 16 B)。閉じた面の残りは詰め物。余り(6 B)を登録しなくても面 C は 8 B に揃うので 48 B のまま。
- f16 の変換(f32tof16 / f16tof32)は共通のコードに置かない(浮動小数点の検査 tools/float_check は shaders/common・shaders/sim・engine/src/sim を見る)。共通のコードは F16 を 16 bit の値として並びと範囲だけ扱い、変換は使う段の側に置く。C-1 の測りのシェーダーは shaders/bench/(浮動小数点を許す計測の場所)に置いた。**C-3 で本物の段を shaders/sim に置く時は float_check の許す場所を決め直す要がある**(25 §8・D-709 の「書き換える」まだ。下の「分けたもの」)。
- 新しい欄の型は今の疎な欄の器(64bit で持つ・multires_fields.cpp)では範囲の約束だけ。`SF_FLAG_PAGE_PLANE` の欄を今の器に登録すると疎な欄として場所を取る(器はこの印をまだ読まない)→ 頁の器が面を持つのは C-3 以降。

## 判断待ち
- なし(決まりは一旦の決定。ADR-0548)

## 分けたもの
- tools/float_check と CLAUDE.md 原則・04 §4 の書き換え(f16 の変換を sim の段に書けるように)= C-3 の着手の時(25 §8 と同じ)。
- 頁の器(multires の頁のプール)がセルの 5 枚の面を持つ形・欄の器が `SF_FLAG_PAGE_PLANE` を疎な置き場から外す = C-3。
