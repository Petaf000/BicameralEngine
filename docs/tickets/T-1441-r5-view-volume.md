# T-1441 見る口: 見る体積で描画・面に沿っての印を一つに(付け替えの列 R-5)

- Status: Open(wt2 の作業役が R-4a で区切ったので引き継ぎだけ。2026-12-01)
- 種類: 工学
- PC: 必須
- 見積もり: チャット 1 回分(未確認。render/probe_view・shaders/render/probe_view.hlsl の PROBE_GRID_SIZE 21 か所・sim/probe_surface)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R(付け替え)
- 設計: docs/design/25-reset/design-rehome.md §1(窓の描画・筆で置くの行)・§2.1 の 3・§3(R-5)/ 決定: D-726・ADR-0547・ADR-0559 / 前: T-1440(R-4a)/ 並べて: T-1442(R-4b)

## 目的(1〜2 行)
描画が口の見る体積(`WorldViewVolume`: 原点の mm・セルの大きさ・N³)だけを見る。probe_view の格子の大きさを値にし、
筆の「面に沿って」の印(ProbeSurface。別の読み戻し)を見る体積の印から作る形に一つにする。

## 完了条件(チェックできる形で)
- [ ] render/probe_view(.h・.cpp・constants)と shaders/render/probe_view.hlsl が格子の大きさ・原点・セルの大きさを定数バッファの値で受ける(`PROBE_GRID_SIZE` を使わない)
- [ ] render/debug_view_controller・editor/surface_pick・frame_loop の `m_viewController(sim::PROBE_GRID_SIZE, ...)`・`PickSurfaceCell(..., sim::PROBE_GRID_SIZE)` を `ViewVolume().cellsPerSide` に
- [ ] 面に沿っての印(sim/probe_surface・shaders/sim/probe_surface.hlsl: 64³ の固い物の印)を、見る体積の相/固い物の印から作る(口のフック `afterExtract` だけを使う。`SetProbeExtractHook` から外す)
- [ ] **合格: image_* が同じ絵(差 0)・surface_pick の試験・window_place_* / window_hot_reload(--peek)が同じハッシュ列**

## 引き継ぎ(T-1440 の作業役から)
- 覗き窓(ProbePeek)は D-724 で止める側なので、`SetProbeExtractHook` に覗き窓だけ残してよい(R-13b で消える)。
- 見る体積の中身の並び(量の枠 3・温度・相の印)は今は probe_sim.hlsli の抽出の並び。新しい世界(R-7)も同じ並びで書く前提で、並びの定義を
  shaders/common の世界に依らない名前へ移すかどうかは R-5 で決める(移すなら wt6 の R-6 と相談 = world_port.h のコメントだけ)。
- frame_loop の `m_lastPokedCell{PROBE_GRID_SIZE / 2 ...}`・自動のクリックの `PROBE_GRID_SIZE / 18`・`PROBE_VIEW_Z` も見る体積の値に(試験の場所が変わらないこと: N = 64 なら同じ値)。

## 作業ログ(チャットごとに 3〜5 行、新しいものを下に)

## 判断待ち(作り手から見た違い)
- なし(今のところ)。
