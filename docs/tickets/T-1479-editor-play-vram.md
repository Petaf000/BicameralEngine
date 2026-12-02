# T-1479 エディタの --play で release のティックが 0.8〜0.9 s になる(VRAM の budget 超え)

- Status: Done(wt2 2026-12-02。ブランチ t-1479-editor-play-slow)
- 種類: 工学(不具合。D-468: 負荷で遅れるのは不具合)
- PC: 必須
- 見積もり: チャット 1 回分の半分
- マイルストーン: 不具合(R の列の確かめで見つけた。T-1442 の release の window_place_tick0_record)
- 決定: D-468 / 前: T-1442

## 目的(1〜2 行)
release の `--world sample --editor --play` でティックの GPU 時間が 63 ms → 0.8〜0.9 s になり、window_place_tick0_record が 120 フレームで終わらない。原因を見つけて直す。

## 原因(2026-12-02 に測った)
- **VRAM の budget 超え**。エディタは起動するとすぐ「表を変えたら測る」(遊びの指標の AutoMeasure の既定 = 入)で、測る物(元の世界 + スナップショットの世界 = 本物と同じ大きさの世界 2 つ)を作る。
  `nvidia-smi` で見ると、起動後 2 秒で GPU の使用量が 7.2 GB(8 GB の GPU・ほかのアプリ 1.2 GB を含む)に張り付き、そこからティックが桁で遅くなる(OS がリソースを追い出す)。
- 内訳(ログ): セーブポイント 8 個 × 333 MiB = 2.7 GB、本物の世界(既定のヒープ 797 MiB + 熱の放射 531 MiB + 液体 177 MB …)、指標の世界 × 2。
  セーブポイントを作った後の使用量 3728 MiB / budget 7249 MiB。`--save-points 2` にすると 64 ms に戻る(同じビルド)。
- 指標の世界を作った後の使用量は 5951 MiB / budget 6745 MiB(88 %)。**budget の中でも 63 ms → 0.9 s になる**(この GPU では、ほかのアプリと合わせて 8 GB の 9 割に届く所)。
- 2026-12-01 の main では同じ割り当て(ログの量が同じ)で通っていた = 際にいて、ほかのアプリの VRAM の使い方しだいで落ちる。**コードの変更が原因ではない**(二分探索は要らなかった)。

## 直し方(根: エディタのツールが作る別の世界は、VRAM の budget を確かめてから作る)
- gpu/video_memory: `QueryLocalVideoMemory`(DXGI の QueryVideoMemoryInfo。このプロセスの budget と使用量)。
- frame_loop: セーブポイントを作った時に使用量を測り、「本物の世界 1 つの VRAM」(使用量 − セーブポイントの合計 = 約 1061 MiB。既定のヒープ 797 MiB より大きい)を控える。
  遊びの指標の世界(2 つ)・スナップショットの世界(1 つ)を作る前に、その量 × 世界の数が budget の 80 % に入るかを見る(`VramShortage`)。
  見積もりが外れた時のために、作った後にも使用量を見て 80 % を超えたらその場で捨てる(`VramOverBudget`)。どちらも理由をログとパネルに出す
  (指標は同じ表の版では作り直さない = 既存の失敗の扱い)。
- 残す VRAM の割合は値(`VRAM_HEADROOM_PERCENT` = 20。88 % で遅くなったので 10 % では足りない)。
- 結果(release・同じ PC): `--world sample --editor --play` は「VRAM が足りないので遊びの指標の世界を作らない(要 2123 MiB・空き 2066 MiB)」と出し、ティックは 66 ms のまま。

## 完了条件(チェックできる形で)
- [x] release の `--world sample --editor --play` でティックが 63 ms 前後のまま(指標の世界は作らないか、作っても budget の中)
- [x] release で window_place_*・window_replay_*・window_play_* が通る

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-02(wt2): `--save-points 2` で 64 ms に戻ることと nvidia-smi の使用量(起動 2 秒で 7.2 GB)から VRAM と分かった。gpu/video_memory を足し、frame_loop のツールの世界の作成を budget で止める形にした。
- 確かめ(release・RTX 3070 Ti): window_replay_*(record / play / editor / rewind / peek / no_packages)・window_place(_tick0)_*・window_play_*・window_play_table_* の 15 本が通った。
  window_place_tick0_record 5.96 s(落ちていた)・window_play_record 271.8 s → 20.5 s・window_play_table_record 274.4 s → 21.7 s。

## 判断待ち(作り手から見た違い)
- 【エンジン】VRAM が足りない時に、エディタのツール(遊びの指標・スナップショットの早送り)を**作らずに理由を出す**(今回の直し)か、**セーブポイントの数を budget に合わせて減らす**(undo で戻れる範囲が短くなる)か。
  仮(ユーザー未確認): ツールを作らない(本物の世界の速さと undo の範囲を守る。ツールはセーブポイントを減らせば使える)。
- 遊びの指標の「表を変えたら測る」の既定(入)は T-0432 の判断待ちのまま。起動のたびに世界 2 つぶんの VRAM と GPU を使う。

## 分けたもの・土台に足りないもの
- セーブポイント 1 個 333 MiB × 8 = 2.7 GB は VRAM の最大の使い手。新しい世界(GpuWorld・R-8a)のセーブポイントは変わった所だけを持つ形にするのがおすすめ(この チケットの外)。
- 熱の放射の置き場 531 MiB は止めると決めた物(D-726 の止める側)だが、世界ごとに作られている。止める物のメモリを作らない形は R-13 で。
