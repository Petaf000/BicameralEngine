# T-1513 新しい世界(GpuWorld)の編集の状態の止まり方 (E, 1)・--auto-play を新しい世界で

- Status: Done(wt6 2026-12-04。ブランチ t-1513-newworld-edit-hold)
- 種類: 工学(1 刻みの単位の分け方は【エンジン】の判断になりうる)
- PC: 必須
- 見積もり: 2 時間
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)R-8a の残り / 前: T-1512

## 目的(1〜2 行)
`bicameral --new-world --world sample --editor --auto-play` が「通らなかった(終わらなかった)」(T-1512 の 20261203-023016-test)。
編集の状態で置くと、窓は (E, 単位 1) で止まる約束(T-0509。design-rehome §2.1「単位 0 はいつもコマンドを当てる単位」)だが、GpuWorld は 1 刻み 1 単位で単位 1 が無い。

## 案(作り手から見た違い)
- a GpuWorld を 1 刻み 2 単位(単位 0 = コマンドを当てるだけ・単位 1 = 刻む + 要約)にする: 口の約束がどの世界でも同じ。1 フレームに投げる単位が倍の数え方になる(GPU の仕事は同じ)。
- b 止まり方を UnitsPerTick() に合わせる(1 単位の世界は「E のコマンドを当てて E + 1 の前」で止まる): GpuWorld は変えないが、frame_loop・auto_play・scheduler に世界ごとの分かれが入る。
- おすすめ a(口の約束を 1 つに保つ = 継ぎはぎにしない)。

## 完了条件(チェックできる形で)
- [x] window_newworld_editor を --auto-play(置く・元に戻す・やり直す・プレイ・やめる・2 回のプレイのハッシュ列が同じ)に戻して通る・記録 → 再生(window_newworld_editor_play)
- [x] window_newworld_*・gpu_world・gpu_world_reference・window_play_* の回帰

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04(wt6): 案 a を仮で入れた。GpuWorld は 1 ティック 2 単位(単位 0 = 表の差し替え + コマンドを当てる・単位 1 = ティック + 要約)。
  フレームは単位の途中で区切れる(firstUnit 1 から)・要約は終えたティックごと・GPU の時間は単位ごと・セーブポイントはティックの境界(firstUnit 0)だけ。
  1 フレームの上限は 128 単位 = 64 ティック(前と同じティック数)。frame_loop・auto_play・scheduler は変えていない(仮の世界と同じ道)。
- gpu_world に CheckUnitSplit(3 単位ずつ = (E, 1) から始まる・(E, 1) で終わるフレームが交互)を足した: 最初から流した要約と同じ。
- --auto-play の C(プレイ中に置く)が新しい世界の箱 32³ の外(気体の区画の 1/4 = 16 セル右 = セル 48)で当たらず「C の後に違う 0 ティック」で落ちた。
  MakeAutoPlayStrokes の C のずらしを見る体積の中に球が収まる所までに抑えた(仮の世界は 64³ なので変わらない)。
- frame_loop の CheckAutoRewindRefused・m_noSavePointReason・m_autoUndo*/m_autoRewind*(T-1501 の「保存点の無い世界で断られる」確かめ)を消した。
  m_noSavePointReason はどこでも代入されず、T-1512 の後はどの世界もセーブポイントを持つので通らない道だった。
- window_newworld_editor = --auto-play + 記録(前の --play --auto-rewind の形は window_newworld_editor_rewind に名前を変えて残した)。

## 判断待ち(作り手から見た違い)
- 【エンジン】a / b → **a を仮(ユーザー未確認)で入れた**。作り手から見た違い:
  - 編集中に置いた物: a・b とも、置いた物は当たって見え、ティック E は進まない(エディタの見え方は同じ)。
  - セーブポイントと戻す: a は「S(E) = 当てる前」と「(E, 1) = 当てた後・ティック前」がはっきり分かれ、どの世界も同じ番号の付け方
    (元に戻すは S(E) へ戻して当て直す = 仮の世界と同じ道)。b は 1 単位の世界だけ「E のコマンドを当てて E + 1 の前」を別の印で持つ
    ことになり、frame_loop・auto_play・scheduler に世界ごとの分かれが入る。
  - コスト: a はティックごとに単位が 1 つ増える(タイムスタンプ 1 つ・GPU の仕事は同じ)。1 フレームの単位の上限を 64 → 128 にした。
  - 取り消し: a は GpuWorld の中だけ(gpu_world.h/.cpp と保存点の確かめ 1 行)。b にするなら frame_loop 側を変える。

## 分けたもの・気付いたこと
- dxil_alloca_check が main から作ったばかりのワークツリー(wt6・wt2)で落ちる(multires_wide_conduct_flows 16 / 表 15・probe_conduct 4 / 表 5)。
  この変更は HLSL を触っていない。main で確かめて表を直すか原因を探すのは司令塔へ。
