# T-1610 R-13a-8: ホットリロードの窓の試験(window_hot_reload(_game)_*)と reaction_species_remap を新しい世界へ

- Status: Done(2026-12-05 wt6・t-1610-r13a-8)
- 種類: 工学(試験の乗り換え。シミュの結果は変えない)
- PC: 必須(ビルド・試験)
- 見積もり: チャット 1 回分の一部
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の段の表の R-13a-8)
- 設計: docs/design/25-reset/design-rehome.md §3 / 決定: D-750(既定の世界の切り替えは気体・液体・物が新しい世界に入ってから = 仮の世界の版は R-13a-9 で外す)・
  ADR-0603(物質の一覧が変わる表への差し替えで GpuWorld が箱の全部のセルを名前で付け替える。T-1542)

## 目的
反応表のホットリロード(壊す → 古い表のまま → 直す → 刻みの境界で差し替わる・物質を足す / 消す表を名前で付け替える)の窓の試験と、
物質の付け替えの CPU の試験の世界の部分を、仮の世界から新しい世界(GpuWorld と CPU の参照)へ移す。

## 完了条件
- [x] 窓の試験の新しい世界の版(R-13a-5 = T-1611 と同じ形 = 仮の世界の版は残し、--new-world の版を足す。再生には --new-world を付けない = 版 3 の再生ファイルが世界を選ぶ):
      window_hot_reload_newworld_{copy,record,play}(エディタ・--auto-reload --species-remap)・
      window_hot_reload_game_newworld_{copy,record,play}(通常の起動・保存点 4・--auto-rewind)。再生の判定に「一致 [1-9]」を足した
- [x] reaction_species_remap の世界の部分(足すだけの差し替えは同じ表への差し替えと名前で見て毎刻み同じ・消す差し替えは元素を保つ)を
      仮の世界の ProbeReference から新しい世界の CPU の参照(tests/new_world_reference.h の NewWorldReference)へ。
      NewWorldReference に箱の全部のセル(Cells)と最後の付け替えの報告(LastRemapReport)を足した(試験の部品だけ。エンジンは触っていない)
- [x] 合格: window_hot_reload_* の新しい世界の版で記録と再生のハッシュが一致・release 警告 0
- [x] rebase main・dxil_alloca_check を含む試験・archmap --check・ready の印

## 結果(2026-12-05 wt6・release・RTX の PC)
| 試験 | 結果 |
|---|---|
| window_hot_reload_newworld_record → play | 差し替え 3 回(刻み 31 = 直した表・74 = オゾンを足した表〔物質 12〕・94 = 消した表〔物質 11〕)・再生 ハッシュ 一致 106 / 106 |
| window_hot_reload_game_newworld_record → play | 差し替え(刻み 30)→ 刻み 0 の保存点へ巻き戻し(差し替えの印を足し直して刻み 30 にまた当たる)→ オゾンを足す(刻み 68)・消す(刻み 87)・再生 一致 97 / 97 |
| reaction_species_remap | 通過(0.7 秒)。消す差し替えの報告: セルロースなど 11,348 mol を元素に分けた・O の端数 0・化学のエネルギー +10.9 GJ(セルロースの生成熱の分。熱は保つ) |

## メモ
- frame_loop の表の差し替え(TakeTableSwaps・RemapLivePlaceCommands)と保存点は sim::World の口を通っているので、エンジンのコードは変えずに新しい世界で動いた。
- 仮の世界の版(window_hot_reload_*・window_hot_reload_game_*)は残した(R-13a-9 で外す)。gpu_probe_sim_test の付け替えのビット一致も仮の世界のまま(R-13a-9・R-13b)。
- 名前の残り(T-1563 の表の「表のホットリロード: ProbeCommand・ProbeFrameInput の名前」)は R-13b の名前の付け替えで(このチケットでは触っていない)。

## 作業ログ
- 2026-12-05(wt6・t-1610-r13a-8 = main d2741c6e〔t-1611 = R-13a-5 のマージの後〕から): 窓の試験の新しい世界の版 6 本を足し、reaction_species_remap の世界の部分を
  新しい世界の CPU の参照へ移した。release のビルド(警告 0)・上の試験が通った・archmap --check。
- 同日: main(34beb5d2 = t-1609 のマージの後)へ rebase。release のビルド(警告 0)・試験(release): reaction_hot_reload・slope_check・reaction_species_remap・
  dxil_alloca_check と window_hot_reload(_game)(_newworld)_{copy,record,play} の 12 本。仮の世界の window_hot_reload_play が 1 度 240 秒で時間切れ
  (同じ組の中。単独で流し直すと 12 秒で通過・一致 99 / 99。この枝の変更はこの試験に触れていない = 一時の遅れと見ている)。
