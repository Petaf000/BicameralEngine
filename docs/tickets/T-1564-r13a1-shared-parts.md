# T-1564 R-13a-1 新しい世界が借りている部品を probe_* から出す(名前と置き場だけ・ハッシュ不変)

- Status: Done(2026-12-04 wt6・t-1564-r13a-1)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間(超えたら C++ の側とシェーダーの側で 2 本に分ける)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の表の R-13a-1)
- 設計: docs/design/25-reset/design-rehome.md §3 R-13・docs/tickets/T-1563-r13-prep.md §1.3 / 決定: D-513

## 目的(1〜2 行)
GpuWorld(新しい世界)とその CPU の参照・見る体積が、仮の世界の probe_* のヘッダとシェーダーから借りている部品を、世界に依らない置き場へ移す。
仮の世界を消す段(R-13b)で、新しい世界まで壊れないようにする。動きは変えない(名前と置き場だけ)。

## 完了条件
- [x] 移すもの(着手時に `grep -rn "Probe[A-Z]\|PROBE_\|probe_" engine/src/sim/gpu_world* shaders/sim/gpu_world* engine/src/sim/view_solid_mark* engine/src/sim/material_templates.h engine/src/sim/command.h engine/src/editor/edit_table.cpp engine/src/sim/world_layout.cpp` で確かめる):
  - 置く形: `common/probe_place.hlsli`(gpu_world.hlsl が読む)・ProbePlace / ProbePlaced / ProbePlaceCell / ProbePlaceBegin / ProbePlaceEnd / ProbePlaceCovers・DecodePlaceCommand・MakePlaceCommand → `common/world_place.hlsli`・`sim/world_place.h`(仮)
  - つつくエネルギー: ProbePokeEnergy(common/probe_world.hlsli)→ 同じ置き場
  - 見る体積の並び: PROBE_EXTRACTION_*・ProbeViewPeekOffset 等・ProbeViewSolidMark*・ProbeViewSpecies / PROBE_VIEW_SPECIES_COUNT・PROBE_GRID_SIZE → `common/view_volume.hlsli`(仮)。gpu_world.cpp の static_assert は新しい名前で残す
  - コマンドの型の名前: PROBE_COMMAND_TYPE_* → WORLD_COMMAND_TYPE_*(値は同じ = 記録の版 1〜3 が同じに読める)
- [x] 仮の世界の側は新しい置き場を include して使う(仮の世界の動きも変えない)。古い名前の別名は作らない(R-13b で消す時に残らないように)
- [x] release 警告 0・`python3 tools/archmap/archmap.py --check`(関数を移したら docs/architecture/map.yaml も)
- [x] 試験: gpu_world・gpu_world_reference・world_port・replay_file・dxil_alloca_check・float_check 系・window_newworld_*・image_newworld_*・window_replay_record/play(仮の世界のハッシュも不変)

## メモ・参考
- 名前は docs/terms.md の一般の技術用語に合わせる。世界の側の名前は world_*・見る体積は view_*。
- シェーダーの置き場を移すと shaders/CMakeLists.txt の依存(.hlsli の一覧)も直す。シミュのコードなので浮動小数点を書かない(float_check)。
- wt4 が物の物理の GPU 版を進めている(physics_step)。触るのは置く形・見る体積・コマンドの型だけで、物理のファイルには触らない見込み。

## 作業ログ
- 2026-12-04(wt6・t-1564-r13a-1): 名前と置き場だけ動かした(値・式は同じ = ハッシュ不変の見込み。試験の結果は下)。
  - 置く形とつつく → **`shaders/common/cell_edit.hlsli`**(旧 probe_place.hlsli + probe_world.hlsli の ProbePokeEnergy + probe_sim.hlsli の PROBE_POKE_*)。
    名前は `CellEdit*`・`CELL_EDIT_*`(例 ProbePlace → CellEditPlace・ProbePlaceCell → CellEditApplyPlace・ProbeDecodePlace → CellEditDecodePlace・ProbePokeEnergy → CellEditPokeEnergy)。
    票の仮の名前 world_place は、sim/world_command.h に世界の長さの `WorldPlace`(R-4a)が既にあって重なるので、セルの形 = cell_edit にした。
    置く形の中心の範囲は `CELL_EDIT_GRID_SIZE = 64`(payload は 1 軸 8 bit)。仮の世界の PROBE_GRID_SIZE と同じことを probe_sim.h の static_assert が確かめる。
  - C++ の口 `ProbePlaceShape`・`MakePlaceCommand`・`DecodePlaceCommand` → **`sim/cell_edit.h/.cpp`** の `CellEditPlaceShape`・`MakeCellPlaceCommand`・`DecodeCellPlaceCommand`(Command を返す)。
  - コマンドの型 1〜4 → **`shaders/common/world_command.hlsli`** の `WORLD_COMMAND_TYPE_CELL_POKE`(1)・`PUSH`(2)・`TABLE`(3)・`CELL_PLACE`(4)。値は同じ = 記録の版 1〜3 が同じに読める。
    世界の長さの型(16・17)は sim/world_command.h のまま(POKE_AT・PLACE_AT と区別するため、セルの形の 2 つに CELL_ を付けた)。
    sim/command.h は save からも使い、save のライブラリはシェーダーの置き場を include できないので、command.h からは読まない(コメントで指すだけ)。
  - 見る体積の並び → **`shaders/common/view_volume.hlsli`**(`VIEW_VOLUME_*`・`ViewVolume*Offset/Words`)。仮の世界の PROBE_EXTRACTION_*(1 辺 64 の区画の先頭)と PROBE_EXTRACTION_COUNT は仮の世界のものとして probe_sim.hlsli に残し、view_volume の関数と同じかを static_assert で確かめる。
    描画 shaders/render/probe_view.hlsl は probe_sim.hlsli でなく view_volume.hlsli を読む(PROBE_BLOCK_SIZE → VIEW_VOLUME_BLOCK_EDGE)。R-13a-2 は改名だけになる。
    gpu_world.cpp の static_assert は GwView* と ViewVolume* を 1 辺 64・32・8 で比べる形に。`GpuWorld::CELL_SIZE_MM == PROBE_CELL_SIZE_MM` は probe_world.cpp へ移した。
  - 新しい世界(gpu_world.cpp・gpu_world_reference.cpp・gpu_world.hlsl・view_solid_mark.cpp・edit_table.cpp)は probe_* のヘッダを読まなくなった。
  - 残したもの: `PROBE_GRID_SIZE` は仮の世界の格子として残す(world_layout.cpp の BakeFlowAreas の「仮の世界は世界いっぱいの区画 1 つ」・main.cpp・gas_fastest_layout.cpp は仮の世界の意味で使っている = R-13b で消す時に一緒に直す)。
    GwView*(common/gpu_world.hlsli)と ViewVolume* の二重は、wt2・wt3 が GpuWorld を触っている間はぶつかりを避けて残した(R-13a-2 で 1 つにする)。ProbeViewSpecies(probe_sim.cpp)は仮の世界の関数のまま。
  - 確かめ: release 警告 0・archmap --check OK(235)。試験(rebase の前と、main 06372169 = t-1565 の後へ rebase した後の 2 回): dxil_alloca_check・float_check_*・world_port・replay_file・edit_table・
    reaction_replay_table・rest_return・world_layout・gpu_world・gpu_world_reference・gpu_world_copy・gpu_probe_place(_warp)・window_replay_record/play・window_place_*(tick0 を含む)・
    window_newworld_*(9 本)・image_newworld_*_capture・image_probe_*(基準の絵との差 0)がすべて通った。
  - 次の段(司令塔へ): R-13a-2 は probe_view の改名だけになった(並びは view_volume.hlsli を読む)。GwView* を ViewVolume* に 1 つにするのも R-13a-2 で(gpu_world.hlsli・gpu_world.hlsl・gpu_world_test。wt2・wt3 と重なるので並走の外で)。
