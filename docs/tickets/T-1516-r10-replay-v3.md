# T-1516 R-10 再生ファイル版 3: 世界の作り「新しい世界」・機械の指紋・ずれの扱い

- Status: Doing
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: R(付け替え。docs/design/25-reset/design-rehome.md §3 の R-10)
- 設計: docs/design/25-reset/design-rehome.md §4・R-10 の行 / 決定: D-709・D-730・25-requirements-reset.md §9 の Claude の一旦の決定 / ADR-0584

## 目的(1〜2 行)
D-709(決定性は同じ機械・同じ入力まで)に合わせ、再生ファイルに「どの世界の作り(仮の世界 / 新しい世界)の記録か」と「記録した機械の指紋」を持たせる。
指紋が同じならハッシュのずれは今まで通り失敗(不具合)、違えば止めずに「ティック t からずれた」を 1 回知らせる(`--replay-strict` で失敗に)。

## 完了条件(チェックできる形で)
- [ ] 版 3 の形(見出しの後ろに世界の作りと機械の指紋のブロック)を書き、版 1・2・3 を読む。replay_file の試験で往復・版 1・版 2 の読み・壊れ方の拒否・ずれの扱い
- [ ] 新しい世界(`bicameral --new-world`)で record → 別の起動で `--new-world` を付けずに play = 同じハッシュ列(ファイルが世界の作りを決める。window_newworld_play)
- [ ] 指紋が違うファイル(試験で指紋とハッシュを書き換えたもの)を流すと止まらず(終了コード 0)ずれを知らせ、`--replay-strict` なら失敗
- [ ] release ビルド警告 0・replay_file・window_newworld_*・window_replay*・window_play*・dxil_alloca_check・world_port・archmap --check

## メモ・参考
- 並走: wt6(T-1513)が frame_loop の --auto-play まわりを触る。ここで frame_loop に触るのは
  (1) CreateParts で再生ファイルの世界の作りから `options.newWorld` を決める所、(2) FrameLoop の構築で記録・再生に世界の作りと指紋を渡す所(`m_recorder.SetWorld` の隣)、
  (3) FinishReplay のログ。どれも数行。保存点(R-8a・ADR-0583)には触らない。
- 指紋の中身: GPU(ベンダー・デバイス・サブシステム・リビジョン・名前・ソフトウェアか)・ドライバ(UMD)の版・エンジンのビルド(実行ファイルの中身のハッシュ)・
  シェーダーの版(exe の横の shaders/ の .cso の中身のハッシュ)。測るのは --record か --replay の時だけ(起動の時に 1 回)。
- D-730(共有と再生ファイルは数秒ごとの状態を入れる。司令塔のプロンプトでは D-729 と書かれていたが DECISIONS では D-730)は版 3 には入れない:
  状態の形は保存点(R-8a・ADR-0583・wt6)の形を使い回すので、R-8a が main に入ってから別のチケット(T-1517)で版 4 として足す。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
