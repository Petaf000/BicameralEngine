# T-1625 古い世界の image_probe_volume・image_probe_slice の落ちの原因を突き止める

- Status: Done
- 種類: 工学(不具合の切り分け)
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R-13a の間の保守(docs/plan/ROADMAP.md)
- 設計: docs/design/06-simulation-loop.md §4(抽出の組)/ 決定: D-745(絵は 60 fps に固定・先に進めるのは 2 ティックまで)・ADR-0623(抽出 7 組)

## 目的(1〜2 行)
古い世界(仮の世界)の image_probe_volume・image_probe_slice が 2026-12-05 から落ちている(ずれた画素 15.7 %・基準より暗く青緑の部分が無い)。
最後に通った所から二分探索して原因を突き止め、不具合なら直す・意図した変化なら基準を取り直す。

## 完了条件(チェックできる形で)
- [x] 原因のコミットを突き止める
- [x] 直すか基準を取り直す(どちらにしたか・根拠をここに)
- [x] image_probe_volume・image_probe_slice・image_probe_*_newworld・image_newworld_*・dxil_alloca_check・float_check が通る

## 原因(2 つ重なっていた)
1. **抽出の書き先の取り違え(T-1593 で表に出た。もとは T-1575)**: 仮の世界の抽出の段(shaders/sim/probe_tick.hlsl の StoreExtraction)は口が 3 つ
   (extraction0〜2 = u2・u3・u5)で、組 2 以上は全部 m_extractions[2] に書いていた。抽出の組が 5 組(T-1575・ADR-0621)→ 7 組(T-1593・ADR-0623)に
   増えてから、組 3〜6 への抽出は書かれず、描画はその組の古い中身(または 0)を見せた。T-1575 の 5 組の間は、止まるティック 240 の抽出が
   たまたま組 0〜2 に当たって通っていた(合わせて「抽出は 4 つまで GPU にあってよい」に変わった T-1593 で番号がずれ、組 3〜6 に当たった)。
   新しい世界(GpuWorld)は m_views[target] を直接結ぶので起きない(新しい世界の版が通る理由)。
2. **描画の質の段の自動の下げ(T-1576・T-1599)**: 1 を直しても 4.4 % ずれた。仮の世界は重い(シミュの GPU が 1 投入 30 ms 前後)ので、
   描画の質の段が自動で段 4「解像度 50 %・4 セルごと」に下がったまま写していた(ログ「描画の質 今の段 4」)。線が粗く、色の帯の大きさも違った。
   自動の段は GPU の重さで変わる = 基準と比べる絵には向かない。

## 直し
1. engine/src/sim/probe_sim.cpp・shaders/sim/probe_bindings.hlsli・probe_tick.hlsl: 抽出の段の口を 1 つ(u2 の `extraction`)にし、RecordExtract が
   抽出のたびに m_extractions[target] をその口に結ぶ(RecordSolidMark と同じ形)。u3・u5 はルートの並びを変えないために空きとして残し、重さの捨て場を仮に結ぶ。
   組の数(PROBE_EXTRACTION_COUNT)が変わってもシェーダーを直さずに済む形。
2. engine/src/frame/frame_loop.cpp: `--screenshot-tick` で `--render-quality` を指定しない時は、描画の質の段を 0 に固定する(main.cpp の説明も)。
   段を試す絵(image_newworld_fire_half の `--render-quality 3`)は今までどおり指定が勝つ。
- 基準の絵は取り直していない(直した後の絵が 2026-12-04 の基準と許容の内で一致 = 基準が正しかった)。

## 試験
- release ビルド 警告 0(20261212-071839-build・072812 ごろの差分ビルド)
- image_probe_volume / slice(古い世界)・image_probe_*_newworld 4 本・image_newworld_* 4 本・dxil_alloca_check・float_check 5 本 合格(20261212-072923-test)
- main(534b0311)に rebase した後: release 警告 0(20261212-073714-build)・上の 14 本 + gpu_probe_place / physics / physics_compute / blank・window_place_* 8 本(古い世界・新しい世界)合格(20261212-074239-test)・archmap --check OK

## 二分探索の記録(main の --first-parent)
- 良い: bc287586(Merge t-1588-r13a-4)・a6c494af(Merge t-1608)/ 悪い: 53981459(Merge t-1593-sim-lead-extract)・2869c343(今の main)
- 53981459 を 1 本目に当て(悪い)、bc287586(良い)・a6c494af(良い)で挟んだ → t-1593 のマージ。差分を読んで 1 の取り違えを見つけた。
- 直した後に残った 4.4 % はログの描画の質の段から 2 と分かった。

## 判断待ち
- なし(試験の時の質の段を 0 に固定するのは、写す絵が重さで変わらないための仕組みの直し。作り手から見た違いは「--screenshot-tick で写す絵が、重い場面でも段 0 で描かれる」だけ)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-12 wt2: main で再現(15.7 %)→ 二分探索で t-1593(抽出 7 組)を特定 → 仮の世界の抽出の段が 3 つの口しか持たず組 3〜6 に書かれていなかったのを直した
  → 残りの 4.4 % は自動の質の段(段 4)で写していたため → --screenshot-tick の既定を段 0 に固定 → 古い世界・新しい世界の画像の試験が全部合格。
