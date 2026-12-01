# T-1376 ビルドと試験の重さを減らす(作業ツリーの並走数と vcpkg の重なり)

- Status: Doing(2026-12-01 wt6。案 ① 同時のビルドの上限を入れた。main に入れた後の測り直しが残り)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」
- 設計: — / 決定: D-710(claude/54「残っていること」)

## 目的
重いのはゲームの実行とビルド / 試験の両方(ユーザー回答 2026-11-30)。ビルド側は作業ツリーの並走数と vcpkg の重なりを減らす。

## 完了条件
- [x] 今の重さを測った(作業ツリーごとのビルドの時間・vcpkg の installed の重なり・同時ビルド時の待ち)= docs/design/25-reset/review-list.md §5.1〜5.2
- [x] 減らす案(vcpkg のバイナリキャッシュを共有・並走のビルドの数の上限・試験の組の分け方など)を比べて 1 つ入れた = 同時のビルドの上限 2 本(review-list §5.3 の ①)
- [ ] 入れた後に測り直して減った(仕組みは確かめた。全部の作業ツリーが新しい版になってからの合計の測り直しが残り = 下の「測り直しのやり方」)

## メモ・参考
- 2026-11-13 の記録: CMake の作り直しで vcpkg の「compiler hash」に長く止まって見えた(ほかの作業ツリーのビルドと重なり)。GPU の試験が重なると 10 倍遅い例(HANDOFF 32 回目)。

## 作業ログ

### 2026-12-01 wt6(ブランチ t-1376-build-mutex)

**入れたもの(案 ①)**
- `scripts/jobs/_buildlock.ps1`(新規): 名前付きミューテックス `Local\BicameralEngineBuild0`・`...Build1` を並べ、`WaitHandle.WaitAny` で空いた枠を 1 つ取る。
  **上限は `$script:BuildSlots = 2` の 1 か所**。空いていなければ「[build] ビルドの順番待ち」と書いて待ち、取れたら「待った N 秒・枠 i」と書く。
  Semaphore にしなかった理由: 持っていたジョブが殺される(ランナーの上限の taskkill)と、ミューテックスは OS が放棄として返すが Semaphore の枠は戻らない(枠が減ったままになる)。
  待った秒は GPU の順番待ちと同じ `$env:JOB_GPU_WAIT` のファイルに足す(_gpulock.ps1 の Write-GpuWaitFile を使う)= ランナーはジョブの上限からこの分を除く(T-0426)。runner.ps1 は変えていない。
- `scripts/jobs/build.ps1`: configure(`cmake --preset`)とビルドの両方を枠の中に入れた(compiler hash の止まりが並走の時だけだったため)。`-Clean` の消す所は枠の外。exit の値は前と同じ。
- `scripts/jobs/tidy.ps1`: clang-tidy も全部のコアを使う(run_clang_tidy.py の --jobs 既定 = cpu_count)ので同じ枠に入れた(仮。CMake は回さない。外すなら 2 行)。
- 絞らないもの: test.ps1(CPU だけの試験・GPU の試験は今までどおり GPU の枠だけ)・run・git・env。

**効く時期(入れる時の注意)**
- ジョブは `& .\scripts\jobs\<名前>.ps1` を**その作業ツリーの今のファイル**から実行する(runner_submit.py の build_body・runner.ps1 は Set-Location <作業ツリー>)。
  よって**ランナーの起動し直しは要らない**。各ランナーは、その作業ツリーが新しい版のブランチになった時から枠を使う(wt6 はもう使っている)。
- 古い版の作業ツリー(main からまだ載せ直していないブランチ)は枠を見ないので、その間は「新しい版どうしで 2 本 + 古い版は無制限」。全部が main の新しい版から切り直すと全体で 2 本になる。
- 枠の数を変える時は、全部の作業ツリーが同じ値の版になるまで名前の数が食い違う(例: 2 → 3 にすると古い版は Build0・1 だけを見る)。

**確かめた(wt6 のランナー)**
- release のビルド 1 回(ほかのランナーと重ならない時。10:07〜10:12): **328 秒**・653 段(t-1227-1228-stage2 → main に切り替えた後でほぼ全部の obj。PCH は作り直していない)・`[build] 待たずに取れた(枠 0)`。
  何も変えていない 2 回目のビルド(configure + 何もしない ninja): 5〜6 秒。
- 枠の待ち(runner/logs 20261201-011320-raw-t1376_lockcheck。手順は下): 持ち手 2 本(別の powershell.exe が _buildlock.ps1 で枠 0・1 を取る)で 2 枠を埋め、1 本を 25 秒後に Stop-Process で殺した。
  build.ps1 は「ビルドの順番待ち」→「前の持ち主が終わらずに消えた(枠 1)」→「取れた(待った 24 秒・枠 1)」→ BUILD OK。続けた 2 回目は待たずに枠 1。
  待ちのファイルは「24」= ランナーの上限から 24 秒が除かれた。もう 1 本の持ち手は 70 秒持って普通に離した。
- 本体のランナーとの同時は**確かめていない(意味がない)**: 本体のランナーは main の古い build.ps1 を実行するので枠を共有しない。代わりに上の「別のプロセスで枠を埋める」形で、wt6 の版どうしの 3 本目が待つことを見た。
  手順(raw): `$env:JOB_OUT` に持ち手のスクリプト(`. scripts\jobs\_buildlock.ps1; Enter-BuildLock; Start-Sleep N; Exit-BuildLock`)を書き、`Start-Process powershell.exe -NoNewWindow -File` で 2 本起こし、8 秒後に `& .\scripts\jobs\build.ps1 -Preset release`。

**前と後(ビルド 1 本の時間)**
- 前(2026-11 の 257 回。review-list §5.2): ほかと重ならない 中央値 77 秒 / ほかの 2 本以上と重なった 中央値 709 秒(約 9 倍)/ configure の 300 秒超 7 回(最長 1906 秒。どれも並走の時の compiler hash)。
- 後: 重ならない時は前と同じ(枠の取得は 1 秒未満)。2 本までの重なりでは前の「1 本と重なった」相当、3 本目以降は前のビルドが終わるまで待つ。**合計の効きは全部の作業ツリーが新しい版になってから測る**。

**測り直しのやり方(main に入って 1 巡した後)**
- §5.2 と同じく 6 本のランナーの runner/logs の *build*.result.json の seconds と started/ended から、重なりの本数ごとの中央値を出す。
  新しい版では log に `[build] 取れた(待った N 秒` / `待たずに取れた` が出るので、**seconds − 待った秒 = 正味のビルド**、待った秒 = 並べた費用として分けて数える。
  見る値: 正味のビルドの中央値(77 秒に近づくか)・待ちの合計・configure の 300 秒超が 0 になるか。2 本で足りなければ `$BuildSlots = 1` も比べる(1 か所)。

**次の案 ② PCH の共有(REUSE_FROM)の調べ(入れていない = T-1401 に分けた)**
- 今: PCH を持つ目標が release で **81 個**(bicameral・bicameral_gpu・bicameral_sim + 試験 78。`bicameral_add_gpu_test` の 53 本 + 個別の `target_precompile_headers` 26 本の一部)。1 個 約 212 MB(gpu_fixed_test.dir の cmake_pch.cxx.pch = 212,402,176 B)= 1 つのビルドフォルダで約 16 GB。
  PCH 1 個のコンパイルは .ninja_log で中央値 23.8 秒・最長 57 秒(wt6 release。並走の中の値)= 全部作り直す時に約 79 × 24 ≒ 32 CPU 分。
- **いつものビルドには効かない**: wt6 の PCH は 10-10 から作り直されていない(pch.h と旗が変わらない限り作り直さない)。今日の 653 段のビルドにも PCH は入っていない。
  効くのは ① ディスク(作業ツリー 6 本 × release 約 16 GB + debug)② pch.h・コンパイルの旗・vcpkg が変わった時の全部の作り直し ③ その時の書き出しのディスクの取り合い。
- 旗の揃い(compile_commands.json の cmake_pch.cxx を比べた。/Fo・/Fp・/Yc・/FI を除く): 81 個のうち **60 個が同じ旗の集まり**(並びだけ違う)・18 個は luau の -external:I が無いだけ(D の違いなし)・
  2 個(reaction_replay_table_test・world_layout_test)は -DBICAMERAL_DATA_PACKAGES_DIR・1 個(radiation_scene_measure)は -D 3 つが多い。
  bicameral(本体)は debug で BICAMERAL_GPU_VALIDATION・profile で BICAMERAL_PIX が PRIVATE で付く。release は /Zi なし・/FS あり。
- 形の案: `add_library(bicameral_test_pch OBJECT <空の .cpp>)` に bicameral_gpu・bicameral_fixed・Agility をつなぎ `target_precompile_headers(bicameral_test_pch PRIVATE engine/src/pch.h)`、
  `bicameral_add_gpu_test` と個別の 26 本のうち -D が同じものを `target_precompile_headers(<試験> REUSE_FROM bicameral_test_pch)` に。-D が多い 3 本と bicameral・bicameral_gpu・bicameral_sim は今のまま。
- 危なさ: (a) MSVC は /Yu の時に PCH を作った時と違う -D があると C4605 の警告(/W4。/WX は無いので止まらないが警告が出る)→ -D の違う 3 本は外す。include の違い(luau)は pch.h の中身が同じに解決するので問題ない見込み(未確認)。
  (b) debug(/Zi)では REUSE_FROM の時に PDB を共有する形になる(CMake が PCH の目標の .pdb を使う側へ写す・未確認)= debug のビルドで確かめが要る。
  (c) ビルドの依存: 試験は bicameral_test_pch に依存が足される(CMake が自動で)。`-Target gpu_x` で 1 本だけ建てる時も先に PCH の目標が建つだけ。PCH の目標の旗や pch.h が変わると共有する試験が全部作り直しになるのは今と同じ。
  (d) 試験の分離: PCH はコンパイルの時だけの物で、実行ファイルとその試験の動きには入らない(試験の分離は変わらない)。
- 確かめ方: release と debug の両方で -Clean のビルド(時間とフォルダの大きさを前後で)→ CPU の試験全部 + GPU の代表数本で答えが同じこと。全部の作り直しが 2 回要る(各 30 分ほど・未確認)ので、このチケットでは入れていない。

**ほかに分けたもの**
- T-1401 = 上の案 ②(docs/tickets/T-1401-test-pch-reuse.md)。
- 案 ③(vcpkg のバイナリキャッシュと downloads を作業ツリーの外の 1 か所に)と「試験の組を小さい組と入れる前の組に分ける」はチケットにしていない
  (③ は時間への効きが小さい見込み・組の分けは D-709 の新しい土台の試験の組と一緒に。review-list §5.3)。T-1402・T-1403・ADR-0546 は使っていない。
