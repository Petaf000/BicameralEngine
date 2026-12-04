# T-1564 R-13a-1 新しい世界が借りている部品を probe_* から出す(名前と置き場だけ・ハッシュ不変)

- Status: Todo(2026-12-04 wt6 が T-1563 の段の 1 本目として起票)
- 種類: 工学
- PC: 必須
- 見積もり: 2 時間(超えたら C++ の側とシェーダーの側で 2 本に分ける)
- マイルストーン: ROADMAP「★★ 必要条件の見直しの後の列」の R-13a(T-1563 の表の R-13a-1)
- 設計: docs/design/25-reset/design-rehome.md §3 R-13・docs/tickets/T-1563-r13-prep.md §1.3 / 決定: D-513

## 目的(1〜2 行)
GpuWorld(新しい世界)とその CPU の参照・見る体積が、仮の世界の probe_* のヘッダとシェーダーから借りている部品を、世界に依らない置き場へ移す。
仮の世界を消す段(R-13b)で、新しい世界まで壊れないようにする。動きは変えない(名前と置き場だけ)。

## 完了条件
- [ ] 移すもの(着手時に `grep -rn "Probe[A-Z]\|PROBE_\|probe_" engine/src/sim/gpu_world* shaders/sim/gpu_world* engine/src/sim/view_solid_mark* engine/src/sim/material_templates.h engine/src/sim/command.h engine/src/editor/edit_table.cpp engine/src/sim/world_layout.cpp` で確かめる):
  - 置く形: `common/probe_place.hlsli`(gpu_world.hlsl が読む)・ProbePlace / ProbePlaced / ProbePlaceCell / ProbePlaceBegin / ProbePlaceEnd / ProbePlaceCovers・DecodePlaceCommand・MakePlaceCommand → `common/world_place.hlsli`・`sim/world_place.h`(仮)
  - つつくエネルギー: ProbePokeEnergy(common/probe_world.hlsli)→ 同じ置き場
  - 見る体積の並び: PROBE_EXTRACTION_*・ProbeViewPeekOffset 等・ProbeViewSolidMark*・ProbeViewSpecies / PROBE_VIEW_SPECIES_COUNT・PROBE_GRID_SIZE → `common/view_volume.hlsli`(仮)。gpu_world.cpp の static_assert は新しい名前で残す
  - コマンドの型の名前: PROBE_COMMAND_TYPE_* → WORLD_COMMAND_TYPE_*(値は同じ = 記録の版 1〜3 が同じに読める)
- [ ] 仮の世界の側は新しい置き場を include して使う(仮の世界の動きも変えない)。古い名前の別名は作らない(R-13b で消す時に残らないように)
- [ ] release 警告 0・`python3 tools/archmap/archmap.py --check`(関数を移したら docs/architecture/map.yaml も)
- [ ] 試験: gpu_world・gpu_world_reference・world_port・replay_file・dxil_alloca_check・float_check 系・window_newworld_*・image_newworld_*・window_replay_record/play(仮の世界のハッシュも不変)

## メモ・参考
- 名前は docs/terms.md の一般の技術用語に合わせる。世界の側の名前は world_*・見る体積は view_*。
- シェーダーの置き場を移すと shaders/CMakeLists.txt の依存(.hlsli の一覧)も直す。シミュのコードなので浮動小数点を書かない(float_check)。
- wt4 が物の物理の GPU 版を進めている(physics_step)。触るのは置く形・見る体積・コマンドの型だけで、物理のファイルには触らない見込み。

## 作業ログ
