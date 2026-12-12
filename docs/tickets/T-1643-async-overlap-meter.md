# T-1643 窓で 2 つのキューの重なりを測る計器(シミュの COMPUTE キューと描画の DIRECT キューが GPU の上でどれだけ重なるか)

- Status: Todo(2026-12-12 T-1594 の wt6 作業役が書いた。実装はしていない)
- 種類: 工学(測りの結果で T-1644 をやるかが決まる)
- PC: 必須(RTX 3070 Ti)
- 見積もり: 1 本(2 時間)
- 親: T-1594 / 決定: ADR-0641(Proposed。非同期 compute を条件付きで採る)・ADR-0612(D-745 = 描画の空きにシミュを差し込む)・ADR-0011(1 フレームの予算ぶんずつ投げる)

## 目的(1〜2 行)
捨てる試作(tools/async_compute_probe)では組によって合計の GPU 時間が 1〜31 % 減った。本物の描画とシミュでどれだけ重なるかを窓で測れるようにする。

## 完了条件(チェックできる形で)
- [ ] 2 つのキューのタイムスタンプ(gpu/stage_stamps)を ID3D12CommandQueue::GetClockCalibration で CPU の時計に揃え、1 秒ごとと全体のログに「重なった ms・最初の始まり〜最後の終わり・描画の長さ・シミュの長さ」(平均・最大)を出す
- [ ] 比べる口 `--sim-on-direct`(シミュの単位を DIRECT キューに積む = 重ねない形。窓の世界の結果は変わらない)
- [ ] 場面: 新しい世界の再生(tests/window_newworld.bcreplay)・`--render-load` の重い描画・液体の場面で、重ねる / 重ねないの合計の GPU 時間を docs/perf.md に
- [ ] 再生のハッシュが `--sim-on-direct` の有無で一致(D-709)
- [ ] release のビルドが警告 0・archmap --check

## メモ・参考
- 試作の測り方: tools/async_compute_probe/async_compute_probe.cpp の ReadInterval(キューの時刻 → QPC の ms)。
- 重ねるとシミュのタイムスタンプは描画の間ずっと伸びる(試作 alu × chain: 単独 3.5 ms → 重ねて 12.2 ms)。今の予算の見積もり(単位ごとの GPU 時間)に入れる前に、この計器で伸び方を見る(T-1644)。
- 得の線: 合計が 5 % 以上減る場面が無ければ T-1644 はやらず、ADR-0641 を「採らない(形はそのまま)」で閉じる。
