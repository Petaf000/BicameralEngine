# シェーダーのビルド(T-0011、docs/design/04-numerics-determinism.md §4)。
#
#   shaders/sim/     シミュ(世界の状態と因果)。浮動小数点は禁止(D-205)。コンパイルのたびに DXIL を検査し、あればビルドを落とす
#   shaders/render/  描画。浮動小数点を使ってよい
#   shaders/common/  sim から読む共通のヘッダ(C++ からも読む)。ここも浮動小数点は禁止。描画だけの共通部品は shaders/render/ に置く
#   shaders/bench/   計測だけに使う(整数の費用を浮動小数点と比べるので、浮動小数点を使ってよい。シミュからは使わない)
#
# 成果物は bin/shaders/<sim|render>/<名前>.cso。逆アセンブル(検査に使う)は ビルドフォルダ/shaders/asm/ に残る。
# シェーダーを足すときは、このファイルの末尾に bicameral_add_shader() を 1 行足す。

set(BICAMERAL_SHADER_OUT ${CMAKE_BINARY_DIR}/bin/shaders)
set(BICAMERAL_SHADER_ASM ${CMAKE_CURRENT_BINARY_DIR}/asm)
set(BICAMERAL_FLOAT_CHECK_DIR ${PROJECT_SOURCE_DIR}/tools/float_check)
# 依存の取りこぼしを避けるため、どのシェーダーも shaders/ 以下のすべてのヘッダに依存させる(数が少ないうちはこれで十分)
file(GLOB_RECURSE BICAMERAL_SHADER_HEADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.hlsli)

# float_check の例外(CLAUDE.md §4 の一覧と同じ。広げる時はユーザーに聞く):
#  ① 液体の陰解法の圧力の解きの 2 ファイル(ADR-0567・D-735 Accepted。量は整数のまま)
#  ② 物の当たりの式 common/physics_convex_contact.hlsli(D-749 = 丸めた凸どうしの接触の点・法線・深さだけ。入口と出口は整数で、
#     物の解き〔AVBD〕へ float は漏れない。組ごとに独立なので同じ機械・同じ入力で同じ結果。T-1586・ADR-0620)
# f16 に詰める決まりは整数のビットで common/f16_pack.hlsli に置いた(T-1560・ADR-0604 = 例外を広げない)
set(BICAMERAL_FLOAT_ALLOWED sim/liquid_pressure.hlsl sim/liquid_pressure.hlsli common/physics_convex_contact.hlsli)
# DXIL だけ float を許す入口(ソースの検査は続ける = この入口のファイルに float は書けない。float は ② の式のファイルから来る):
#  sim/physics_convex.hlsl = 丸めた凸の当たりのパス 2 つ(ConvexNarrowphase・ConvexRecollide。T-1591・ADR-0624 = ② の式を呼ぶだけの入口。
#  物の解きのパス〔physics_step.hlsl・physics_graph.hlsl〕の DXIL は今のまま検査する。仮 = ユーザー未確認)
set(BICAMERAL_FLOAT_DXIL_ALLOWED sim/physics_convex.hlsl)

# Debug では最適化を切り、デバッグ情報を埋め込む(PIX でソースを見るため)。整数の結果は最適化で変わらない(04「未確認」、T-0013 で確かめる)
set(BICAMERAL_DXC_CONFIG_FLAGS $<$<CONFIG:Debug>:-Od$<SEMICOLON>-Zi$<SEMICOLON>-Qembed_debug>)
# ただしシミュのシェーダーは Debug でも最適化する(-O3。ADR-0079・T-0239): -Od では局所の配列(6×6 の行列など)がシェーダーの局所メモリに
# 残り、別の重いパイプライン(-Od の刻み)を同じキューで設定すると、後ろの物理の結果が起動ごとに CPU とずれた。PIX で 1 行ずつ追う時だけ
# BICAMERAL_SIM_SHADER_OD=ON で -Od に戻す(そのビルドの窓の再生・覗き窓は食い違うことがある)
option(BICAMERAL_SIM_SHADER_OD "Debug のシミュのシェーダーを -Od で作る(PIX で追う時だけ。T-0239)" OFF)
if(BICAMERAL_SIM_SHADER_OD)
  set(BICAMERAL_DXC_SIM_CONFIG_FLAGS ${BICAMERAL_DXC_CONFIG_FLAGS})
else()
  set(BICAMERAL_DXC_SIM_CONFIG_FLAGS $<$<CONFIG:Debug>:-O3$<SEMICOLON>-Zi$<SEMICOLON>-Qembed_debug>)
endif()
# Debug のシミュのシェーダーだけ、デバッグのリング(common/debug_ring.hlsli、T-0003)の DEBUG_PRINT・DEBUG_ASSERT・FX_ASSERT を有効にする。
# 計測(bench)は付けない(費用を測るのにデバッグの書き込みが混ざらないように)
set(BICAMERAL_DXC_SIM_DEBUG_FLAGS $<$<CONFIG:Debug>:-DBICAMERAL_GPU_DEBUG=1>)

# --- bicameral_add_shader(<shaders/ からの相対パス> PROFILE <cs_6_8|lib_6_8|...> [ENTRY <関数名>]
#                         [NAME <出力の名前>] [DEFINES <名前=値>...] [FLAGS <DXC の引数>...]) ---
#   ENTRY は compute などの入口。Work Graphs のライブラリ(lib_6_8)は省く。
#   NAME を付けると、同じソースを DEFINES 違いで何度もコンパイルできる(計測の変種など)。省けばソースの名前。
#   パスの最初のフォルダ(sim / render / bench)で、検査の有無と出力先が決まる。
function(bicameral_add_shader source)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "PROFILE;ENTRY;NAME" "DEFINES;FLAGS")
  if(NOT arg_PROFILE)
    message(FATAL_ERROR "bicameral_add_shader(${source}): PROFILE がない")
  endif()
  string(REGEX MATCH "^[^/]+" kind "${source}")
  if(NOT kind STREQUAL "sim" AND NOT kind STREQUAL "render" AND NOT kind STREQUAL "bench")
    message(FATAL_ERROR "bicameral_add_shader(${source}): シェーダーは shaders/sim/・render/・bench/ のどれかに置く")
  endif()

  get_filename_component(name "${source}" NAME_WE)
  if(arg_NAME)
    set(name ${arg_NAME})
  endif()
  set(input ${CMAKE_CURRENT_SOURCE_DIR}/${source})
  set(cso ${BICAMERAL_SHADER_OUT}/${kind}/${name}.cso)
  set(asm ${BICAMERAL_SHADER_ASM}/${kind}/${name}.asm)
  set(entryFlags "")
  if(arg_ENTRY)
    set(entryFlags -E ${arg_ENTRY})
  endif()
  set(defineFlags "")
  foreach(define IN LISTS arg_DEFINES)
    list(APPEND defineFlags -D ${define})
  endforeach()

  # シミュのシェーダーだけ、コンパイルの直後に DXIL の浮動小数点を検査する(違反なら .cso を消して失敗)
  set(checkCommand "")
  set(kindFlags "")
  set(configFlags ${BICAMERAL_DXC_CONFIG_FLAGS})
  list(FIND BICAMERAL_FLOAT_ALLOWED "${source}" allowedIndex)
  list(FIND BICAMERAL_FLOAT_DXIL_ALLOWED "${source}" dxilAllowedIndex)
  if(kind STREQUAL "sim")
    set(kindFlags ${BICAMERAL_DXC_SIM_DEBUG_FLAGS})
    set(configFlags ${BICAMERAL_DXC_SIM_CONFIG_FLAGS})
  endif()
  if(kind STREQUAL "sim" AND allowedIndex EQUAL -1 AND dxilAllowedIndex EQUAL -1)
    set(checkCommand COMMAND ${Python3_EXECUTABLE} ${BICAMERAL_FLOAT_CHECK_DIR}/dxil_float_check.py
                             ${asm} --source ${source} --remove ${cso})
  endif()

  add_custom_command(
    OUTPUT ${cso} ${asm}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BICAMERAL_SHADER_OUT}/${kind} ${BICAMERAL_SHADER_ASM}/${kind}
    COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T ${arg_PROFILE} ${entryFlags} -WX ${configFlags} ${kindFlags}
            ${defineFlags} ${arg_FLAGS} -I ${CMAKE_CURRENT_SOURCE_DIR} -Fo ${cso} -Fc ${asm} ${input}
    ${checkCommand}
    DEPENDS ${input} ${BICAMERAL_SHADER_HEADERS} ${BICAMERAL_FLOAT_CHECK_DIR}/dxil_float_check.py
    COMMENT "DXC: ${source} (${arg_PROFILE}) → ${name}"
    COMMAND_EXPAND_LISTS
    VERBATIM)
  set_property(GLOBAL APPEND PROPERTY BICAMERAL_SHADER_OUTPUTS ${cso})
endfunction()

# --- シミュのソースの浮動小数点の検査(C++ 側も。04 §4)-----------------------------------------------
# DXIL の検査は HLSL としてコンパイルされた部分しか見ない。共通のヘッダの C++ だけの分岐や CPU リファレンスはここで見る。
set(BICAMERAL_FLOAT_SOURCE_ROOTS
  ${CMAKE_CURRENT_SOURCE_DIR}/common
  ${CMAKE_CURRENT_SOURCE_DIR}/sim
  ${PROJECT_SOURCE_DIR}/engine/src/sim)
file(GLOB_RECURSE BICAMERAL_FLOAT_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/common/*
  ${CMAKE_CURRENT_SOURCE_DIR}/sim/*
  ${PROJECT_SOURCE_DIR}/engine/src/sim/*)
set(BICAMERAL_FLOAT_SOURCE_STAMP ${CMAKE_CURRENT_BINARY_DIR}/source_float_check.stamp)
set(BICAMERAL_FLOAT_ALLOW_FLAGS "")
foreach(allowed IN LISTS BICAMERAL_FLOAT_ALLOWED)
  list(APPEND BICAMERAL_FLOAT_ALLOW_FLAGS --allow ${CMAKE_CURRENT_SOURCE_DIR}/${allowed})
endforeach()
add_custom_command(
  OUTPUT ${BICAMERAL_FLOAT_SOURCE_STAMP}
  COMMAND ${Python3_EXECUTABLE} ${BICAMERAL_FLOAT_CHECK_DIR}/source_float_check.py
          ${BICAMERAL_FLOAT_SOURCE_ROOTS} ${BICAMERAL_FLOAT_ALLOW_FLAGS} --stamp ${BICAMERAL_FLOAT_SOURCE_STAMP}
  DEPENDS ${BICAMERAL_FLOAT_SOURCES} ${BICAMERAL_FLOAT_CHECK_DIR}/source_float_check.py
  COMMENT "浮動小数点の検査: shaders/common, shaders/sim, engine/src/sim"
  VERBATIM)

# --- シェーダーの一覧 ---------------------------------------------------------------------------------
bicameral_add_shader(sim/fixed_selftest.hlsl PROFILE cs_6_8 ENTRY Main)  # 整数の数学ライブラリの自己テスト(T-0010 / T-0013)
bicameral_add_shader(sim/work_graph_probe.hlsl PROFILE lib_6_8)  # Work Graphs が動くかの確認(T-0013)
bicameral_add_shader(sim/debug_ring_probe.hlsl PROFILE cs_6_8 ENTRY Main)  # デバッグのリングの確認(T-0003)
bicameral_add_shader(sim/debug_ring_graph_probe.hlsl PROFILE lib_6_8)    # 同じく Work Graphs のノードから(T-0003)
# 仮の刻みの単位と抽出・コマンドキュー(T-0004・T-0012・T-0086。フレームと刻みのループの確認。中身は T-0005 以降で本物に)。入口ごとに別の .cso
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY EnqueueCommands NAME probe_tick_enqueue)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY ApplyCommands NAME probe_tick_apply)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY WakeDueBlocks NAME probe_tick_wake_due)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY AddPhysicsHeat NAME probe_tick_add_physics_heat)  # T-0561
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY FinishPhysicsHeat NAME probe_tick_finish_physics_heat)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY RefreshTable NAME probe_tick_refresh_table)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY RemapSpecies NAME probe_tick_remap_species)  # T-0223
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY Extract NAME probe_tick_extract)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY Busy NAME probe_tick_busy)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY HashCells NAME probe_tick_hash_cells)
bicameral_add_shader(sim/probe_tick.hlsl PROFILE cs_6_8 ENTRY FlushEvents NAME probe_tick_flush_events)
# 仮の世界の気体の区画(T-0592。適用の単位の中。呼ぶ順)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasBegin NAME probe_gas_begin)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasCollect NAME probe_gas_collect)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasPrepare NAME probe_gas_prepare)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasGather NAME probe_gas_gather)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasCheck NAME probe_gas_check)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasScatter NAME probe_gas_scatter)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasFinish NAME probe_gas_finish)
bicameral_add_shader(sim/probe_gas_tick.hlsl PROFILE cs_6_8 ENTRY GasHash NAME probe_gas_hash)
# 仮の世界の GPU の液体の段(T-0613)。sim/probe_sim_liquid.cpp が呼ぶ順
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidRead NAME probe_liquid_read)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidPressure NAME probe_liquid_pressure)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidForces NAME probe_liquid_forces)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidOutgoing NAME probe_liquid_outgoing)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidMoveFaces NAME probe_liquid_move_faces)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidApply NAME probe_liquid_apply)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidLeaving NAME probe_liquid_leaving)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidAdvect NAME probe_liquid_advect)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidSettleFaces NAME probe_liquid_settle_faces)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidSettleCells NAME probe_liquid_settle_cells)
bicameral_add_shader(sim/probe_liquid_tick.hlsl PROFILE cs_6_8 ENTRY LiquidHash NAME probe_liquid_hash)
bicameral_add_shader(sim/probe_surface.hlsl PROFILE cs_6_8 ENTRY BuildSurfaceMask NAME probe_surface_mask)  # 筆の面に沿って置く物の印(T-0332。見る体積の区画へ T-1441)
bicameral_add_shader(sim/probe_conduct.hlsl PROFILE lib_6_8)  # 伝導の Work Graph(T-0005)
bicameral_add_shader(sim/work_graph_limits_probe.hlsl PROFILE lib_6_8)  # ノードのカウンタと上限の試験(T-0008)
bicameral_add_shader(sim/reaction_cells.hlsl PROFILE cs_6_8 ENTRY Main)  # 1 セルの反応の評価(T-0014)
bicameral_add_shader(sim/phase_layer_cells.hlsl PROFILE cs_6_8 ENTRY Main)  # 混ざったセルの 2 つのエネルギーのセルの段(T-1211)
bicameral_add_shader(sim/phase_layer_faces.hlsl PROFILE cs_6_8 ENTRY Main)  # 混ざったセルの伝導の面を部分ごとに流す式の GPU の確かめ(T-1230 段 2 ③)
# 物理の 1 刻みの Compute のパス(T-0090。呼ぶ順は engine/src/sim/gpu_physics.cpp)
foreach(_entry IN ITEMS Initialize BeginSubstep Broadphase Narrowphase PrepareManifolds ColorRound FinishColoring Recollide SolveColor UpdateDuals UpdateVelocity Finish BuildManifolds CollectHeat HeatSum HeatShare HeatFinish PeelRound BuildJointLists UpdateJointDamage GridPrepare GridClear GridMeasure GridCount GridScan GridFill SolveColorList ColorRemaining PairScan PairFill)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/physics_step.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME physics_${_snake})
endforeach()
# 丸めた凸の当たりのパス(T-1591。凸の組 1 つ = 1 グループ。DXIL の float は BICAMERAL_FLOAT_DXIL_ALLOWED)
bicameral_add_shader(sim/physics_convex.hlsl PROFILE cs_6_8 ENTRY ConvexNarrowphase NAME physics_convex_narrowphase)
bicameral_add_shader(sim/physics_convex.hlsl PROFILE cs_6_8 ENTRY ConvexRecollide NAME physics_convex_recollide)
bicameral_add_shader(sim/physics_graph.hlsl PROFILE lib_6_8)  # 物理の広域の選別 → 接触の生成の Work Graph(T-0092)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY WakeDue NAME multires_step_wake)  # 起こす段: 見出しを全部なめる(T-0121)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY StepWait NAME multires_step_wait)  # 待ちの丸めで全部を刻む(T-0121)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY StepExpandedWaitPass NAME multires_step_expanded_wait)  # 待ちの丸めで頁に広げて刻む(T-0121)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY StepWait NAME multires_step_wide_wait DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界を全部刻む(T-0176)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY StepExpandedWaitPass NAME multires_step_wide_expanded_wait DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界の頁に広げて刻む(T-0176)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY WideAllocatePass NAME multires_step_wide_allocate DEFINES MR_WIDE_CELLS=1)  # 溢れの塊を配る(T-0236)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY WideRetryPass NAME multires_step_wide_retry DEFINES MR_WIDE_CELLS=1)  # 塊が足りなかったブロックを刻み直す(T-0236)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY WideDeferredPass NAME multires_step_wide_deferred DEFINES MR_WIDE_CELLS=1)  # 伝導の段が回した溢れるセルを刻む(T-0272)
bicameral_add_shader(sim/multires_step.hlsl PROFILE cs_6_8 ENTRY WideBigPass NAME multires_step_wide_big DEFINES MR_WIDE_CELLS=1 MR_WIDE_BIG_PASS=1 RX_CELL_ACCESSORS=1)  # 速い形に入らないセルを作業場の形で刻む(T-0362)
bicameral_add_shader(sim/multires_graph.hlsl PROFILE lib_6_8)  # 多重解像度の細かくする・粗くする・影の引き戻し(T-0017・T-0018)
bicameral_add_shader(sim/multires_graph.hlsl PROFILE lib_6_8 NAME multires_graph_wide DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界の細かくする(子の頁へ溢れを写す。T-0237)
bicameral_add_shader(sim/multires_graph.hlsl PROFILE lib_6_8 NAME multires_graph_place DEFINES MR_REFINE_PLACE=1)  # 細かくする段で寄せるセルを置かれ方で配る世界(T-1188・ADR-0499)
bicameral_add_shader(sim/multires_refine_halo.hlsl PROFILE cs_6_8 ENTRY TreeRefineHalo DEFINES MR_REFINE_PLACE=1)  # 置かれ方の世界の細かくする段が読む隣のブロックの写し(T-1189)
bicameral_add_shader(sim/multires_activity_graph.hlsl PROFILE lib_6_8)  # 木の上の活性: 種と面の隣だけ刻む(T-0100)
bicameral_add_shader(sim/multires_conduct_graph.hlsl PROFILE lib_6_8)  # 熱の伝導の段の Work Graph 版(T-0107。D-302 で比べる)
foreach(_entry IN ITEMS TreeResolve TreeSettle TreeAllocate TreeRelease TreeClearIndex TreeFillIndex TreeQuiet TreeExpand TreeFoldCheck TreeFold TreeFractions TreeQuietCheck)  # 木の管理の段(T-0018・T-0101・T-0102・T-0103・T-0107・T-0113)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME multires_${_snake})
endforeach()
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeWideReserve NAME multires_tree_wide_reserve DEFINES MR_WIDE_CELLS=1)  # 細かくする子の頁・粗くする親の新しい面に溢れの塊を付ける(T-0237・T-0329)
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeResolve NAME multires_tree_wide_resolve DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界は粗くする要求を「入りきらない」で断らない(T-0329)・層の物質が 9 種以上になる粗くするは断る(T-1240)
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeSettle NAME multires_tree_wide_settle DEFINES MR_WIDE_CELLS=1)  # 一様の値の層を溢れの成分の量で結んで比べる(T-1240 の 7 の 5)
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeFoldCheck NAME multires_tree_wide_fold_check DEFINES MR_WIDE_CELLS=1)  # 畳む時に端数の溢れも帳簿へ返す(T-0347)
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeWideTrim NAME multires_tree_wide_trim DEFINES MR_WIDE_CELLS=1)  # 端数の枠が要らない塊を返す(T-0347)
bicameral_add_shader(sim/multires_tree.hlsl PROFILE cs_6_8 ENTRY TreeExpand NAME multires_tree_wide_expand DEFINES MR_WIDE_CELLS=1)  # 頁に広げる時に一様の値の溢れを写す塊も配る(T-0384)
foreach(_entry IN ITEMS ConductBegin ConductMark ConductPrepare ConductFlows ConductApply ConductEnd)  # 熱の伝導の段(T-0107・小刻みの終わり T-0109)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/multires_conduct.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME multires_${_snake})
  bicameral_add_shader(sim/multires_conduct.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME multires_wide_${_snake} DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界の伝導の段(T-0211)
endforeach()
foreach(_entry IN ITEMS Begin Start Smooth Restrict Prolong Converged CycleEnd Flows Mark LimitEnd LimitFaces Apply Tail PlanLevels PlanArgs SolveConverged SolveCheckEnd PlanColors)  # 細かいレベルの熱の陰解法の段(T-0117・Tail は T-0120・Plan は T-0136・Solve は一般の右辺 T-0531・PlanColors は T-0606)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/implicit_conduct.hlsl PROFILE cs_6_8 ENTRY Im${_entry} NAME implicit_${_snake})
endforeach()
foreach(_entry IN ITEMS Clear CountBlocks ScanBlocks NumberUnknowns FaceEntries ScanEntriesLocal ScanEntriesGroups ScanEntriesAdd Boundary Cells Faces ScanCellsLocal ScanCellsGroups ScanCellsAdd FillLists SortLists Apply)  # 陰解法の系を GPU で作る段(T-0129・解いた変化を伝導の表へ足す Apply は T-0132)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/implicit_build.hlsl PROFILE cs_6_8 ENTRY Build${_entry} NAME implicit_build_${_snake})
endforeach()
foreach(_entry IN ITEMS Clear Cells CellLinks NodeHash NodeFirst ParentScanLocal ParentScanGroups Parents LinkHash Count RowScanLocal RowScanGroups Place Sort AddCoefficients CoarseNodes Finish RoundEnd Tail)  # 陰解法の多重格子の段を GPU で作る段(T-0134・Tail は T-0135)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/implicit_levels.hlsl PROFILE cs_6_8 ENTRY Lv${_entry} NAME implicit_levels_${_snake})
endforeach()
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY ReconcileLayers NAME multires_layers)  # 層を合わせる段(T-1221)
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY ReconcileLayers NAME multires_layers_wide DEFINES MR_WIDE_CELLS=1)  # 溢れを使う世界の層を合わせる段(溢れの成分の量で結ぶ。T-1240 の 7 の 5)
bicameral_add_shader(sim/multires_field_gather.hlsl PROFILE cs_6_8 ENTRY GatherMark NAME multires_field_gather_mark)  # 集めて書く段の GPU(T-1252 段 2)
bicameral_add_shader(sim/multires_field_gather.hlsl PROFILE cs_6_8 ENTRY GatherAssign NAME multires_field_gather_assign)  # 集めて書く段の GPU(T-1252 段 2)
bicameral_add_shader(sim/multires_field_gather.hlsl PROFILE cs_6_8 ENTRY GatherWrite NAME multires_field_gather_write)  # 集めて書く段の GPU(T-1252 段 2)
bicameral_add_shader(sim/multires_field_gather_tree.hlsl PROFILE cs_6_8 ENTRY GatherTreeMark NAME multires_field_gather_tree_mark)  # GPU の世界の集めて書く段(T-1252 段 2 の 6 本目)
bicameral_add_shader(sim/multires_field_gather_tree.hlsl PROFILE cs_6_8 ENTRY GatherTreeFill NAME multires_field_gather_tree_fill)  # GPU の世界の集めて書く段(T-1252 段 2 の 6 本目)
bicameral_add_shader(sim/multires_field_gather_tree.hlsl PROFILE cs_6_8 ENTRY GatherTreeAssign NAME multires_field_gather_tree_assign)  # GPU の世界の集めて書く段(T-1252 段 2 の 6 本目)
bicameral_add_shader(sim/multires_field_gather_tree.hlsl PROFILE cs_6_8 ENTRY GatherTreeWrite NAME multires_field_gather_tree_write)  # GPU の世界の集めて書く段(T-1252 段 2 の 6 本目)
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY SnapshotGrainCells NAME multires_layers_grain_snapshot)  # 刻む前のセルの写し(T-1323)
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY ReconcileGrownLayers NAME multires_layers_grain_reconcile)  # 生まれた粒を層に足す(T-1323)
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY SnapshotGrainCells NAME multires_layers_grain_snapshot_wide DEFINES MR_WIDE_CELLS=1)  # 刻む前のセルと溢れの領域の写し(T-1340)
bicameral_add_shader(sim/multires_layers.hlsl PROFILE cs_6_8 ENTRY ReconcileGrownLayers NAME multires_layers_grain_reconcile_wide DEFINES MR_WIDE_CELLS=1)  # 生まれた粒を溢れの成分まで層に足す(T-1340)
bicameral_add_shader(sim/sun_column.hlsl PROFILE cs_6_8 ENTRY SunClear NAME sun_column_clear)  # 太陽の影の柱の出力を 0 に(T-0910)
bicameral_add_shader(sim/sun_column.hlsl PROFILE cs_6_8 ENTRY SunSweep NAME sun_column_sweep)  # 太陽の影の柱(T-0910・ADR-0396)
bicameral_add_shader(sim/sky_port.hlsl PROFILE cs_6_8 ENTRY SkyPortClear NAME sky_port_clear)  # 空との交換の口の出力を 0 に(T-1147)
bicameral_add_shader(sim/sky_port.hlsl PROFILE cs_6_8 ENTRY SkyPortSweep NAME sky_port_sweep)  # 空との交換の口を 1 回の起動で(T-1147・ADR-0474)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcInitState NAME cascade_light_init_state)  # 距離ごとの段の GPU: 状態を 0 に(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcInitBags NAME cascade_light_init_bags)  # 距離ごとの段の GPU: 袋の溜めを空に・初めの持ち越し(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcBeginTick NAME cascade_light_begin_tick)  # 距離ごとの段の GPU: 頭の語を 0 に(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcSources NAME cascade_light_sources)  # 距離ごとの段の GPU: 熱の放つ量(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcCarryIn NAME cascade_light_carry_in)  # 距離ごとの段の GPU: 持ち越しを放つ面へ(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcClearFaces NAME cascade_light_clear_faces)  # 距離ごとの段の GPU: 放つ面の量と印を 0 に(T-1010)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcLevel0Prepare NAME cascade_light_level0_prepare)  # 距離ごとの段の GPU: 段 0 の分け方(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcLevel0Walk NAME cascade_light_level0_walk)  # 距離ごとの段の GPU: 段 0 の光線(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcLevelWalk NAME cascade_light_level_walk)  # 距離ごとの段の GPU: 段 k の袋の光線(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcClearBags NAME cascade_light_clear_bags)  # 距離ごとの段の GPU: 袋の表を空に(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcResetBags NAME cascade_light_reset_bags)  # 距離ごとの段の GPU: 袋の数を 0 に(T-0959)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcPlanTick NAME cascade_light_plan_tick)  # 距離ごとの段の GPU: この刻みを流すかの印(起動の予告。T-1229)
bicameral_add_shader(sim/cascade_light.hlsl PROFILE cs_6_8 ENTRY RcTreeGrid NAME cascade_light_tree_grid)  # 距離ごとの段の GPU: 木の葉を 0.5 m の升目へ写す(T-1117)
bicameral_add_shader(sim/probe_radiation.hlsl PROFILE cs_6_8 ENTRY RadiationGrid NAME probe_radiation_grid)  # 仮の世界の GPU の放射: セル → 光の値・温度(T-1154)
bicameral_add_shader(sim/probe_radiation.hlsl PROFILE cs_6_8 ENTRY RadiationApply NAME probe_radiation_apply)  # 仮の世界の GPU の放射: セルへ当てる(T-1154)
bicameral_add_shader(sim/probe_radiation.hlsl PROFILE cs_6_8 ENTRY RadiationHash NAME probe_radiation_hash)  # 仮の世界の GPU の放射: 持ち越しのハッシュ(T-1154)
# 物の熱(物の箱のボクセルの熱と反応・セルとの対の面の 4 つの口・ブロックごとに眠らせる。T-1064・T-1098・ADR-0434・ADR-0459。呼ぶ順は tests/gpu_object_heat_test.cpp)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhWakeBlocks NAME object_heat_wake)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhPrepare NAME object_heat_prepare)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhFlowStep NAME object_heat_flow)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhReduce NAME object_heat_reduce)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhApplyCells NAME object_heat_apply_cells)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhReact NAME object_heat_react DEFINES RX_DIRECT_CANDIDATES=1)
# 起きている物の一覧(印・グループの和の前の和・一覧に書く・反応の後に物の起こす刻みを直す。T-1077)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhListMark NAME object_heat_list_mark)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhListTotals NAME object_heat_list_totals)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhListPlace NAME object_heat_list_place)
bicameral_add_shader(sim/object_heat.hlsl PROFILE cs_6_8 ENTRY OhFinishObjects NAME object_heat_finish_objects)
# 物のまわりの空気の層の流れ(物 1 つ = 1 グループで 1 刻みを中で回す研究の形。T-1200。比べと費用は tests/gpu_object_shell_flow_test.cpp)
bicameral_add_shader(sim/object_shell_flow.hlsl PROFILE cs_6_8 ENTRY OhShellFlowTick NAME object_shell_flow)
# 集めて書く段(セルごとに物の順で物の粗い量を足して 1 回だけ当てる。ADR-0500 の 3・T-1332)
bicameral_add_shader(sim/object_shell_flow.hlsl PROFILE cs_6_8 ENTRY OhShellApplyCells NAME object_shell_apply_cells)
# 同じ形のグループのスレッドの数を変えたもの(費用の比べだけ。--threads。T-1223)
bicameral_add_shader(sim/object_shell_flow.hlsl PROFILE cs_6_8 ENTRY OhShellFlowTick NAME object_shell_flow_t256 DEFINES OH_SHELL_GROUP_THREADS=256)
bicameral_add_shader(sim/object_shell_flow.hlsl PROFILE cs_6_8 ENTRY OhShellFlowTick NAME object_shell_flow_t512 DEFINES OH_SHELL_GROUP_THREADS=512)
# 物の熱の囲むセルを多重解像度の世界と写し合う(多重解像度のルート署名 + 外の u4・u5。T-1077。呼ぶ順は tests/gpu_object_heat_nest_test.cpp)
bicameral_add_shader(sim/object_heat_nest.hlsl PROFILE cs_6_8 ENTRY OhNestGather NAME object_heat_nest_gather)
bicameral_add_shader(sim/object_heat_nest.hlsl PROFILE cs_6_8 ENTRY OhNestMarkExpand NAME object_heat_nest_mark_expand)
bicameral_add_shader(sim/object_heat_nest.hlsl PROFILE cs_6_8 ENTRY OhNestFill NAME object_heat_nest_fill)
bicameral_add_shader(sim/object_heat_nest.hlsl PROFILE cs_6_8 ENTRY OhNestScatter NAME object_heat_nest_scatter)
bicameral_add_shader(sim/lab_box.hlsl PROFILE cs_6_8 ENTRY ApplyLabCommands NAME lab_box_apply)  # 実験室の箱のコマンドを当てる(T-0142)
bicameral_add_shader(sim/lab_box.hlsl PROFILE cs_6_8 ENTRY RemapLabSpecies NAME lab_box_remap)  # 実験室の箱の物質の付け替え(T-0242)
# 新しい世界の骨組み GpuWorld の刻みの要約と見る体積(多重解像度のルート署名 + 外の u4。R-6・T-1434)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY SummarizeWorld NAME gpu_world_summarize)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY SummarizeWorldRegion NAME gpu_world_summarize_region)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY ExtractWorldView NAME gpu_world_extract)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY ExtractWorldSolidMark NAME gpu_world_extract_solid)  # 固い物の印(エディタの時だけ。T-1441)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY EnqueueWorldCommands NAME gpu_world_enqueue)
bicameral_add_shader(sim/gpu_world.hlsl PROFILE cs_6_8 ENTRY ApplyWorldCommands NAME gpu_world_apply)
bicameral_add_shader(sim/gpu_world_save.hlsl PROFILE cs_6_8 ENTRY InitSaveStore NAME gpu_world_save_init)
bicameral_add_shader(sim/gpu_world_save.hlsl PROFILE cs_6_8 ENTRY ReleaseSaveRow NAME gpu_world_save_release)
bicameral_add_shader(sim/gpu_world_save.hlsl PROFILE cs_6_8 ENTRY SaveChunks NAME gpu_world_save_chunks)
bicameral_add_shader(sim/gpu_world_save.hlsl PROFILE cs_6_8 ENTRY RestoreChunks NAME gpu_world_save_restore)
bicameral_add_shader(sim/gpu_world_save.hlsl PROFILE cs_6_8 ENTRY FinishSaveStore NAME gpu_world_save_finish)
bicameral_add_shader(sim/gpu_world_adopt.hlsl PROFILE cs_6_8 ENTRY AdoptSpan NAME gpu_world_adopt)
# GpuWorld の物の状態のハッシュ(物を持つ世界だけ。T-1685・ADR-0659。呼ぶのは sim/gpu_world_objects.cpp)
bicameral_add_shader(sim/gpu_world_bodies.hlsl PROFILE cs_6_8 ENTRY SummarizeWorldBodies NAME gpu_world_summarize_bodies)
# GpuWorld の押すコマンド(物を持つ世界だけ。T-1686 = T-1641 段 b・ADR-0660)
bicameral_add_shader(sim/gpu_world_bodies.hlsl PROFILE cs_6_8 ENTRY ApplyWorldPushes NAME gpu_world_apply_pushes)
# GpuWorld のティックの初めの器の段の後ろ: C-6 の制御と計器・要求を 0 に(T-1565・ADR-0607。呼ぶ順は sim/gpu_world_cell_pages.cpp)
bicameral_add_shader(sim/gpu_world_cell_pages.hlsl PROFILE cs_6_8 ENTRY GwCellCoarsenControl NAME gpu_world_cell_coarsen_control)
bicameral_add_shader(sim/gpu_world_cell_pages.hlsl PROFILE cs_6_8 ENTRY GwCellPageClearRequests NAME gpu_world_cell_page_clear_requests)
# GpuWorld の Pages の道の入口と出口(T-1653・ADR-0654。呼ぶ順は sim/gpu_world_page_steps.cpp・1 セルの式は common/cell_page_edit.hlsli)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ApplyWorldPageCommands NAME gpu_world_pages_apply)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY SummarizeWorldPages NAME gpu_world_pages_summarize)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ExtractWorldPageView NAME gpu_world_pages_extract)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ExtractWorldPageSolidMark NAME gpu_world_pages_extract_solid)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY RemapWorldPages NAME gpu_world_pages_remap)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ConductWorldPagesMark NAME gpu_world_pages_conduct_mark)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ConductWorldPagesPlan NAME gpu_world_pages_conduct_plan)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ConductWorldPagesCache NAME gpu_world_pages_conduct_cache)
bicameral_add_shader(sim/gpu_world_pages.hlsl PROFILE cs_6_8 ENTRY ConductWorldPages NAME gpu_world_pages_conduct)
bicameral_add_shader(render/debug_view.hlsl PROFILE vs_6_8 ENTRY VSMain NAME debug_view_vs)
bicameral_add_shader(render/debug_view.hlsl PROFILE ps_6_8 ENTRY PSMain NAME debug_view_ps)
# 描画の質の段で解像度を下げた時の引き伸ばし(T-1599・ADR-0630。render/upscale.cpp)
bicameral_add_shader(render/upscale.hlsl PROFILE vs_6_8 ENTRY UpscaleVS NAME upscale_vs)
bicameral_add_shader(render/upscale.hlsl PROFILE ps_6_8 ENTRY UpscalePS NAME upscale_ps)

# 整数のルーチンの費用のマイクロベンチ(T-0010、04 §6)。1 つのソースを計測する演算ごとにコンパイルする。
# 一覧は tests/gpu_fixed_bench.cpp の BENCH_OPERATIONS と同じ順・同じ名前にする(番号 = BENCH_OP)。
# 浮動小数点の変種は -Gis(IEEE に厳密)で、DXC が掛け算の連鎖をまとめ直さないようにする。
set(BICAMERAL_BENCH_OPERATIONS
  base32 base64 add32 mul32 div32 add64 mul64 div64 fadd fmul fdiv
  mulshift32 mulshift64 mulfull128 divs64 divshift64 div128 recip32 recip64 recips64 makerecip64
  sqrt32 sqrt64 exp2 log2 exp ln sincos hash64 solve6)
set(benchIndex 0)
foreach(operation IN LISTS BICAMERAL_BENCH_OPERATIONS)
  set(benchFlags "")
  if(operation MATCHES "^f")
    set(benchFlags -Gis)
  endif()
  bicameral_add_shader(bench/fixed_bench.hlsl PROFILE cs_6_8 ENTRY Main NAME fixed_bench_${operation}
                       DEFINES BENCH_OP=${benchIndex} FLAGS ${benchFlags})
  math(EXPR benchIndex "${benchIndex} + 1")
endforeach()

# 新しい 48 B のセルの頁(8³・5 枚の面の SoA)の 温度だけ / 液体だけ の費用の測り(T-1408 = C-1a・C-1b。捨てる試作。
# 呼ぶ順は tests/gpu_cell_page_bench.cpp)。_scan は柱の圧を毎刻み全体の列で走査する比べの形
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpInit NAME cell_page_init)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpInitBottom NAME cell_page_init_bottom)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpHeat NAME cell_page_heat)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpLiquidFace NAME cell_page_liquid_face)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpLiquidFace NAME cell_page_liquid_face_scan
                     DEFINES CP_COLUMN_SCAN=1)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpLiquidLimit NAME cell_page_liquid_limit)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpLiquidApply NAME cell_page_liquid_apply)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpLiquidApply NAME cell_page_liquid_apply_scan
                     DEFINES CP_COLUMN_SCAN=1)
bicameral_add_shader(bench/cell_page.hlsl PROFILE cs_6_8 ENTRY CpColumnScan NAME cell_page_column_scan)

# 空気の柔らかい圧の捨てる試作(T-1431 = C-2。design-cells §3。呼ぶ順は tests/gpu_soft_pressure_bench.cpp)
foreach(_entry IN ITEMS Init:init OpenDoor:open_door Blast:blast Face:face Limit:limit Apply:apply)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/soft_pressure.hlsl PROFILE cs_6_8 ENTRY Sp${_function} NAME soft_pressure_${_name})
endforeach()

# 反応の新しい行の段の捨てる試作(T-1449 = C-4。design-cells §4。呼ぶ順は tests/gpu_cell_rows_bench.cpp)
foreach(_entry IN ITEMS Init:init Heat:heat HeatReact:heat_react React:react)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/cell_rows.hlsl PROFILE cs_6_8 ENTRY Cr${_function} NAME cell_rows_${_name})
endforeach()
bicameral_add_shader(bench/cell_rows.hlsl PROFILE cs_6_8 ENTRY CrHeatReact NAME cell_rows_heat_copy DEFINES CR_COPY_ONLY=1)

# 液体のセルだけの陰の圧力(C3)の捨てる試作(T-1453・ADR-0563・D-728。呼ぶ順は tests/gpu_liquid_pressure_bench.cpp)。
# 解きの数の形を 2 つ: liquid_pressure_* = 32bit の浮動小数点(c)・liquid_pressure_int_* = 64bit の整数(b)
foreach(_entry IN ITEMS Clear:clear Settle:settle Hydrostatic:hydrostatic Predict:predict Assemble:assemble
                       Residual:residual Direction:direction Update:update Reduce:reduce Velocity:velocity
                       Outflow:outflow Apply:apply ColumnPre:column_pre UpdatePage:update_page)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lp${_function} NAME liquid_pressure_${_name})
  bicameral_add_shader(bench/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lp${_function} NAME liquid_pressure_int_${_name}
                       DEFINES LP_INT64=1)
endforeach()

# 輪の境目(レベルをまたぐ面)の液体の跳ね返りを GPU で測る捨てる試作(T-1454。呼ぶ順は tests/gpu_liquid_levels_bench.cpp)
foreach(_entry IN ITEMS Clear:clear Settle:settle Hydrostatic:hydrostatic Predict:predict FaceAssemble:face_assemble
                       CellAssemble:cell_assemble Residual:residual Direction:direction Update:update ColumnPre:column_pre
                       Reduce:reduce Velocity:velocity Outflow:outflow Apply:apply)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/liquid_levels.hlsl PROFILE cs_6_8 ENTRY Ll${_function} NAME liquid_levels_${_name})
  # T-1478 の切り分け: 粗いセルの量を細かい単位で持つ形(端数のフィールドと同じ精度)
  bicameral_add_shader(bench/liquid_levels.hlsl PROFILE cs_6_8 ENTRY Ll${_function} NAME liquid_levels_fine_${_name}
                       DEFINES LL_FINE_COARSE=1)
endforeach()

# セルのページのスリープの捨てる試作(T-1470 = C-5。design-cells §5。呼ぶ順は tests/gpu_cell_sleep_bench.cpp)
foreach(_entry IN ITEMS Init:init ListBuild:list_build Wake:wake Events:events Face:face Limit:limit Apply:apply
                        Sleep:sleep TickEnd:tick_end)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/cell_sleep.hlsl PROFILE cs_6_8 ENTRY Sl${_function} NAME cell_sleep_${_name})
endforeach()

# f16 に詰める決まり(common/f16_pack.hlsli・ADR-0604)を GPU で確かめる(T-1560。前の形と f32tof16 のままも並べるので bench。tests/gpu_f16_pack_test.cpp)
bicameral_add_shader(bench/f16_pack_check.hlsl PROFILE cs_6_8 ENTRY Main)

# 気体の柔らかい圧の式の芯(common/soft_air.hlsli・T-1645・ADR-0642)を GPU で CPU と比べる確かめ(tests/gpu_soft_air_test.cpp)
bicameral_add_shader(bench/soft_air_check.hlsl PROFILE cs_6_8 ENTRY Main)

# 温度・気体・液体を同じパスに の捨てる試作(T-1519 = C-3。design-cells §2.2・§2.3。呼ぶ順は tests/gpu_cell_same_pass_bench.cpp)。
# 液体の式は sim/liquid_pressure.hlsl を include して呼ぶだけ(bench は浮動小数点の検査の外なので float_check の例外は広げない)
foreach(_entry IN ITEMS GasFace:gas_face GasLimit:gas_limit GasApply:gas_apply Limit:limit Settle:settle)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/cell_same_pass.hlsl PROFILE cs_6_8 ENTRY Cs${_function} NAME cell_same_pass_${_name})
endforeach()
# 液体の境のコードを持つ ② ④ は 内側と境の 2 つの版(liquid_pressure.hlsli の LQ_LIST。T-1535 2 本目・ADR-0613)
foreach(_entry IN ITEMS Face:face Apply:apply)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/cell_same_pass.hlsl PROFILE cs_6_8 ENTRY Cs${_function} NAME cell_same_pass_${_name}_interior
                       DEFINES LQ_LIST=1)
  bicameral_add_shader(bench/cell_same_pass.hlsl PROFILE cs_6_8 ENTRY Cs${_function} NAME cell_same_pass_${_name}_border
                       DEFINES LQ_LIST=2)
endforeach()

# 器が尽きたら粗く の GPU の捨てる試作(T-1489 = C-6。design-cells §5.4。呼ぶ順は tests/gpu_cell_coarsen_bench.cpp)
foreach(_entry IN ITEMS Init:init ScanLocal:scan_local Grant:grant Args:args EventMark:event_mark
                        EventMeasure:event_measure EventApply:event_apply Page:page Control:control
                        CoarsenMark:coarsen_mark CoarsenApply:coarsen_apply RefineMark:refine_mark
                        RefineApply:refine_apply TickEnd:tick_end)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(bench/cell_coarsen.hlsl PROFILE cs_6_8 ENTRY Cc${_function} NAME cell_coarsen_${_name})
endforeach()

# 気体の流れの 1 小刻みの Compute の段(T-0185 G3 の第 1 段。呼ぶ順は engine/src/sim/gpu_gas.cpp)
foreach(_entry IN ITEMS GasDerive GasFaceForce GasApplyForce GasFaceFlow GasOutflow GasFaceMoved GasMovedSum GasFaceFinal GasTransfer
                      GasViscosity GasViscosityApply)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/gas_step.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME ${_snake})
endforeach()

# 釣り合う家族の共通部品の GPU 版の段(T-0915。粗い段の重み・残差の計器。呼ぶ順は engine/src/sim/gpu_equilibrium.cpp)
foreach(_entry IN ITEMS EquilibriumLevel EquilibriumMeter)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/equilibrium.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME ${_snake})
endforeach()

# 部品の段 0 を CPU が組んだ系の写しから仕上げる法則の段(T-1111。時間を飛ばす試作の列の系を GPU で解き比べる。engine/src/sim/gpu_equilibrium_upload.cpp)
bicameral_add_shader(sim/equilibrium_upload.hlsl PROFILE cs_6_8 ENTRY EquilibriumUploadNode NAME equilibrium_upload_node)
# 段 0 の時間の測りの変種(T-1141。1 = 右辺の項を割らない・2 = 読むだけ。値は壊れる。gpu_time_step_span_test --stage-variants)
bicameral_add_shader(sim/equilibrium_upload.hlsl PROFILE cs_6_8 ENTRY EquilibriumUploadNode NAME equilibrium_upload_node_m1 DEFINES EQ_UPLOAD_MEASURE=1)
bicameral_add_shader(sim/equilibrium_upload.hlsl PROFILE cs_6_8 ENTRY EquilibriumUploadNode NAME equilibrium_upload_node_m2 DEFINES EQ_UPLOAD_MEASURE=2)
# 時間を飛ばす試作の刻みを選ぶ段(窓・隣の差 1 段)の GPU 版(T-1112・T-1213。engine/src/sim/gpu_time_tree_choose.cpp)
bicameral_add_shader(sim/time_tree_choose.hlsl PROFILE cs_6_8 ENTRY TtcWindowX NAME time_tree_choose_window_x)
bicameral_add_shader(sim/time_tree_choose.hlsl PROFILE cs_6_8 ENTRY TtcWindowY NAME time_tree_choose_window_y)
bicameral_add_shader(sim/time_tree_choose.hlsl PROFILE cs_6_8 ENTRY TtcWindowZ NAME time_tree_choose_window_z)
bicameral_add_shader(sim/time_tree_choose.hlsl PROFILE cs_6_8 ENTRY TtcSweep NAME time_tree_choose_sweep)
bicameral_add_shader(sim/time_tree_choose.hlsl PROFILE cs_6_8 ENTRY TtcFixup NAME time_tree_choose_fixup)

# 成分を持つ節の釣り合いの GPU の段(T-0970。成分の数 k = 1・2・3・6 ごとに別々に作る。呼ぶ順は engine/src/sim/gpu_equilibrium_block.cpp)
foreach(_k IN ITEMS 1 2 3 6)
  # Conjugate*: 共役勾配(EquilibriumBlockOptions::lineSearch。T-1085・ADR-0455)
  foreach(_entry IN ITEMS Finish Coarsen Smooth Restrict Prolong ConjugateSave ConjugateResidual ConjugateBeta
                          ConjugateDirection ConjugatePush ConjugateAlpha ConjugateUpdate)
    string(TOLOWER "${_entry}" _lower)
    bicameral_add_shader(sim/equilibrium_block.hlsl PROFILE cs_6_8 ENTRY EquilibriumBlock${_entry}
                         NAME equilibrium_block_k${_k}_${_lower} DEFINES EQB_K=${_k})
  endforeach()
endforeach()

# 気体の圧力の投影の 1 刻みの段(T-0845。本物の音速の陰解法の式を作る・当てる。段の重みと V は部品〔T-0915〕。呼ぶ順は engine/src/sim/gpu_gas_projection.cpp)
foreach(_entry IN ITEMS GasProjectFace GasProjectCell GasProjectPressure GasProjectFlow)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/gas_projection.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME ${_snake})
endforeach()

# 気体の多重解像度の木の 1 小刻みの Compute の段(T-0209。呼ぶ順は engine/src/sim/gpu_gas_tree.cpp)
foreach(_entry IN ITEMS GasTreeDerive GasTreeFaceForce GasTreeApplyForce GasTreeFaceFlow GasTreeOutflow GasTreeFaceMoved GasTreeMovedSum GasTreeFaceFinal GasTreeTransfer)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _snake "${_entry}")
  string(TOLOWER "${_snake}" _snake)
  bicameral_add_shader(sim/gas_tree_step.hlsl PROFILE cs_6_8 ENTRY ${_entry} NAME ${_snake})
endforeach()

# 表面の細かい形の整数の関数(研究 R-T1・T-0879。23 §7): 当たりと開き具合
bicameral_add_shader(sim/surface_detail.hlsl PROFILE cs_6_8 ENTRY Contacts NAME surface_detail_contacts)
bicameral_add_shader(sim/surface_detail.hlsl PROFILE cs_6_8 ENTRY Openness NAME surface_detail_openness)

# 新しいセルのページの器(見出し・密な並び・疎なフィールドの取る / 返す。T-1539・ADR-0593)。
# 1 つの段を前置和の共通の部品(common/page_scan.hlsli)で並べて回す(T-1540・ADR-0601。呼ぶ順は cell_page_store.hlsl の頭・tests/gpu_cell_page_store_test.cpp)
foreach(_entry IN ITEMS ReleaseScan:release_scan ReleaseGrant:release_grant ReleaseApply:release_apply Side:side
                        TakeScan:take_scan TakeGrant:take_grant TakeApply:take_apply TakeClear:take_clear)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(sim/cell_page_store.hlsl PROFILE cs_6_8 ENTRY Cps${_function} NAME cell_page_store_${_name})
endforeach()
bicameral_add_shader(sim/cell_page_store.hlsl PROFILE cs_6_8 ENTRY CpsFill NAME cell_page_store_fill)
# 押す物質の流れが止まったページに返す要求を足す(T-1561・D-741。器の段の前に 1 回)
bicameral_add_shader(sim/cell_page_store.hlsl PROFILE cs_6_8 ENTRY CpsPushFlowQuiet NAME cell_page_store_push_flow_quiet)

# 細かくする時の「置かれ方で配る」(T-1159。D-664・20 §10.5)。state_field.hlsli と placement_refine.hlsli を DXC で通す入口を兼ねる
bicameral_add_shader(sim/placement_refine_check.hlsl PROFILE cs_6_8 ENTRY Main)

# 液体の陰解法の圧力(C3)をページの上で(T-1476・T-1477 局所の水面と運動量の移流・float_check の例外 = BICAMERAL_FLOAT_ALLOWED)。呼ぶ順は tests/gpu_liquid_pages_test.cpp。
# liquid_pages_* = liquid_pressure.hlsli の LIQUID_SOLVE_INT64 の既定(Q215 仮 = (c) 32bit)・liquid_pages_int_* = 比べのための (b) 64bit の整数
foreach(_entry IN ITEMS Split:split Capture:capture Height:height Resolve:resolve Residual:residual Direction:direction
                       Update:update Reduce:reduce Outflow:outflow Settle:settle Quiet:quiet Sleep:sleep WakeList:wake_list
                       Wake:wake)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  bicameral_add_shader(sim/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lq${_function} NAME liquid_pages_${_name})
  bicameral_add_shader(sim/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lq${_function} NAME liquid_pages_int_${_name}
                       DEFINES LIQUID_SOLVE_INT64=1)
endforeach()
# スリープした隣との境のコードを持つパスは 内側(_interior。境のコードが無い)と 境(_border)の 2 つの版。LqSplit が分けた一覧を
# 間接の Dispatch で回す(liquid_pressure.hlsli の LQ_LIST。T-1535 2 本目・ADR-0613)
foreach(_entry IN ITEMS Predict:predict Assemble:assemble Velocity:velocity Apply:apply)
  string(REPLACE ":" ";" _pair "${_entry}")
  list(GET _pair 0 _function)
  list(GET _pair 1 _name)
  foreach(_list IN ITEMS 1:interior 2:border)
    string(REPLACE ":" ";" _listPair "${_list}")
    list(GET _listPair 0 _listValue)
    list(GET _listPair 1 _listName)
    bicameral_add_shader(sim/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lq${_function}
                         NAME liquid_pages_${_name}_${_listName} DEFINES LQ_LIST=${_listValue})
    bicameral_add_shader(sim/liquid_pressure.hlsl PROFILE cs_6_8 ENTRY Lq${_function}
                         NAME liquid_pages_int_${_name}_${_listName} DEFINES LIQUID_SOLVE_INT64=1 LQ_LIST=${_listValue})
  endforeach()
endforeach()

get_property(BICAMERAL_SHADER_OUTPUTS GLOBAL PROPERTY BICAMERAL_SHADER_OUTPUTS)
add_custom_target(bicameral_shaders ALL DEPENDS ${BICAMERAL_SHADER_OUTPUTS} ${BICAMERAL_FLOAT_SOURCE_STAMP})
