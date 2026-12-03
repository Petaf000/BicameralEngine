# T-1516 R-10 再生ファイル版 3: 世界の作り「新しい世界」・機械の指紋・ずれの扱い

- Status: Done
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(付け替え。docs/design/25-reset/design-rehome.md §3 の R-10)
- 設計: docs/design/25-reset/design-rehome.md §4・R-10 の行 / 決定: D-709・D-730・25-requirements-reset.md §9 の Claude の一旦の決定 / ADR-0584

## 目的(1〜2 行)
D-709(決定性は同じ機械・同じ入力まで)に合わせ、再生ファイルに「どの世界の作り(仮の世界 / 新しい世界)の記録か」と「記録した機械の指紋」を持たせる。
指紋が同じならハッシュのずれは今まで通り失敗(不具合)、違えば止めずに「ティック t からずれた」を 1 回知らせる(`--replay-strict` で失敗に)。

## 完了条件(チェックできる形で)
- [x] 版 3 の形(見出しの後ろに世界の作りと機械の指紋のブロック)を書き、版 1・2・3 を読む。replay_file の試験で往復・版 1・版 2 の読み・壊れ方の拒否・ずれの扱い
- [x] 新しい世界(`bicameral --new-world`)で record → 別の起動で `--new-world` を付けずに play = 同じハッシュ列(ファイルが世界の作りを決める。window_newworld_play)
- [x] 指紋が違うファイル(試験で指紋とハッシュを書き換えたもの)を流すと止まらず(終了コード 0)ずれを知らせ、`--replay-strict` なら失敗
- [x] release ビルド警告 0・replay_file・window_newworld_*・window_replay*・window_play*・dxil_alloca_check・world_port・archmap --check

## メモ・参考
- 並走: wt6(T-1513)が frame_loop の --auto-play まわりを触る。ここで frame_loop に触るのは
  (1) CreateParts で再生ファイルの世界の作りから `options.newWorld` を決める所、(2) FrameLoop の構築で記録・再生に世界の作りと指紋を渡す所(`m_recorder.SetWorld` の隣)、
  (3) FinishReplay のログ。どれも数行。保存点(R-8a・ADR-0583)には触らない。
- 指紋の中身: GPU(ベンダー・デバイス・サブシステム・リビジョン・名前・ソフトウェアか)・ドライバ(UMD)の版・エンジンのビルド(実行ファイルの中身のハッシュ)・
  シェーダーの版(exe の横の shaders/ の .cso の中身のハッシュ)。測るのは --record か --replay の時だけ(起動の時に 1 回)。
- D-730(共有と再生ファイルは数秒ごとの状態を入れる。司令塔のプロンプトでは D-729 と書かれていたが DECISIONS では D-730)は版 3 には入れない:
  状態の形は保存点(R-8a・ADR-0583・wt6)の形を使い回すので、R-8a が main に入ってから別のチケット(T-1517)で版 4 として足す。

## 判断待ち(仮で進めたもの)
- 【エンジン】エンジンのビルド(exe の中身のハッシュ)を指紋に入れるか(ADR-0584 の「作り手から見た違い」)。仮 = 入れる:
  ビルドし直した後の前の記録のずれは失敗にならず知らせるだけ(`--replay-strict` で失敗に)。入れない案ならビルドが変わっても前の記録を回帰の試験に使えるが、法則を直すたびに記録を取り直す。
- 今の機械の指紋が取れない時(アダプタを引けない)は「違う機械」として扱う(ずれは知らせるだけ)。
- 仮の世界の記録(版 3・Probe)に `--new-world` を付けて再生すると、理由つきで起動を止める(黙って仮の世界で流さない)。

## 分けたもの
- T-1517 再生ファイル版 4: D-730 の「数秒ごとの状態」を入れ、ずれたら直前の状態から流し直す(状態の形は R-8a の保存点 = ADR-0583 を使い回す。R-8a が main で固まってから)。
- T-1518 ずれの大きさを測る(D-730): 同じ場面を本物の GPU と WARP で流し、最初にずれたティックと量(保存量の台帳の差)を docs/perf.md に。今回の「ティック t からずれた」のログと `--replay-strict` なしの再生で測れる。

## 司令塔へ(土台・main の気づき)
- dxil_alloca_check は main(d990aa0d)の時点で落ちている: multires_wide_conduct_flows 16(上限 15)・probe_conduct 4(上限 5 → 下げる)。
  wt6 の 12-03 21:14 の試験でも同じ。このチケットはシェーダーに触っていない。limits.txt の直しは並走で衝突するので触らず司令塔へ。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: 版 3(見出しの後ろに機械のブロック)・ReplayPlayer::SetCurrentMachine(指紋が違えばずれを知らせるだけ・--replay-strict)・frame/replay_machine(GPU・UMD・exe・.cso のハッシュ)・
  版 3 の記録が --new-world を決める。release 警告 0・replay_file・blank_world・reaction_replay_table・world_port・window_newworld_* 7 本・window_replay* / window_play* 11 本が通った。
  RTX 3070 Ti で指紋を変えた記録 = 「ティック 55 からずれた(ずれたハッシュ 1 個)」→ 再生: OK で 0 終了、strict で FAILED。dxil_alloca_check は main の既存の落ち(上の「司令塔へ」)。
