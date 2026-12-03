# T-1533 新しい世界の実験室の残り(R-13a で LabSession を消す前に要るもの)

- Status: Done(このチケットの分。残りは T-1542・T-1543)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 2〜3 回分(このチャットは依存の少ない 2 つ。残りは T-1542・T-1543)
- マイルストーン: R(R-12 の続き。docs/design/25-reset/design-rehome.md §3)
- 設計: design-rehome.md §2.3・§3 / 決定: D-709 / ADR-0589(T-1532)・ADR-0595

## 目的(1〜2 行)
T-1532 で足した新しい世界の実験室(sim::LabWorldSession)に、仮の世界の実験室(LabSession)が持っていて R-13a で消す前に要る機能を足す。

## 完了条件(チェックできる形で)
- [x] 済: 表の差し替え(物質の一覧・相が同じ表。GpuWorld::CheckTableSwap)。印はコマンドと別に持ち、GPU は tableSwaps・CPU の参照はそのティックで表を替える。
      記録では仮の世界と同じ印のコマンド。パネルの UseTable が次のティックから替える。--auto-lab(根 1)が火を付けたティックに表を替えて CPU と許容の内
- [x] 済: 記録のファイル BLAB 版 7(ハッシュの種類 LabHashKind・機械の指紋のバイト列 = save::SerializeReplayMachine)。版 1〜6 も読む。
      新しい世界のパネルで保存・読んで再生(指紋が違えば「ずれは不具合とは限らない」を出す)。仮の世界の LabSession は GpuWorld のハッシュの記録を断る
- [x] 済: 断面(待たずに頼む読み戻し LabWorldSession::RequestState。パネルは状態が古ければ毎フレーム頼み、GPU の温度で断面を描く・押すとセルを選ぶ)。
      --auto-lab が 1 ティック進めて頼み、今のティックの状態で火のセルが隅より熱い
- [x] lab_box(版 7 の往復・版 6 の形・壊れ方)・window_lab* 全部・gpu_world・dxil_alloca_check・archmap --check
- [ ] 残り(下の「分けたもの」= T-1542・T-1543)

## 判断(仮で進めたもの・ADR-0595)
- 【エンジン】物質の一覧が変わる表(物質を足す・消す)へは、新しい世界の実験室ではまだ替えられない(理由つきで断り、箱は前の表のまま)。
  GpuWorld が物質の付け替えを持つ(R-8 の続き)まで待つ = T-1542。作り手から見て: 物質を足すパッケージを書き換えながら実験室で試すには、箱を作り直す。
- 表の差し替えの印は GPU の箱をつつかない(GpuWorld の tableSwaps は表を替えるだけ)。仮の世界の LabSession は印のコマンドで箱をつついていた。
  CPU の参照も同じく、つつかずに表だけ替える(差は許容の比べで見る)。眠ったブロックが表の差し替えで起きないことがあるかは未確認(→ T-1542 で GpuWorld の差し替えの約束として確かめる)。

## 分けたもの
- T-1542 GpuWorld の側が要るもの: 物質の付け替え(物質の一覧が変わる表)・細かくする(LAB_COMMAND_TYPE_REFINE を当てる)・根が立方体に並ばない箱。
  どれも GpuWorld の共通部分(枠・見る体積・コマンドの当て方)に触るので、wt3(T-1539)・wt6(T-1529 → R-9)が入った後に。
- T-1543 パネルの側: 計器(lab_gauge)と比べる画面(window_lab_compare の新しい世界版)。

## メモ
- 触った所: sim/lab_world_session(表の印・Recording・Replay)・sim/lab_box(BLAB 版 7)・sim/lab_session(Replay が GpuWorld のハッシュの記録を断る 1 か所)・
  save/replay_file(SerializeReplayMachine・ParseReplayMachine)・editor/lab_world_panel・editor/lab_panel(UseTable・MakeLabAutoSwappedTable を外へ)。
  GpuWorld には触っていない(公開の口の tableSwaps・CheckTableSwap を使うだけ)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)
- 2026-12-04 wt2: 表の差し替え(物質の一覧が同じ表)・BLAB 版 7(ハッシュの種類・機械の指紋)・断面(RequestState)を足した。GpuWorld には触っていない。
  release 警告 0・RTX 3070 Ti で lab_box・replay_file・window_lab・window_lab_blank・window_lab_compare・window_lab_newworld(4.6 s。表の差し替え・BLAB の往復・断面を含む)・
  window_lab_newworld_blank・gpu_world・dxil_alloca_check・float_check_source_accepts が通った。物質の付け替え・細かくする・立方体でない箱は GpuWorld 側(T-1542)、計器と比べる画面は T-1543。
