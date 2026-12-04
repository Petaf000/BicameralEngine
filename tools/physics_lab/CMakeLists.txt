# physics_lab: 物理の試作(double の AVBD。T-0016)。ツールなので浮動小数点を使ってよい(CLAUDE.md 原則 2)。
# 場面は engine の bicameral_physics(整数の定義)から読む。
# T-1425: 本体を physics_lab_core にまとめ、物ごとの直接の解きの GPU の測り(object_direct_gpu)と共有する。
add_library(physics_lab_core STATIC
  avbd_solver.cpp
  avbd_joints.cpp
  avbd_objects.cpp
  avbd_sleep.cpp
  beam_lab.cpp
  sleep_lab.cpp
  impact_lab.cpp
  box_collision.cpp
  convex_collision.cpp
  object_fixed.cpp
)
target_include_directories(physics_lab_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(physics_lab_core PUBLIC bicameral_physics bicameral_core bicameral_fixed impact_split_core)  # impact_split_core: T-1491

add_executable(physics_lab physics_lab.cpp)
target_link_libraries(physics_lab PRIVATE physics_lab_core)
# T-1491 O-5a: 割れた欠片の物理(直し fit = 塊の箱をボクセルに合わせる)の 7 場面と 2 回同じ。CPU だけ・release で 10 秒前後
add_test(NAME physics_lab_impact COMMAND physics_lab --impact)
set_tests_properties(physics_lab_impact PROPERTIES TIMEOUT 300)
# T-1503: 塊の当たりを丸めた凸のまとまり(ボクセルの中心の凸包 + ボクセルの半分。寄せた塊は寄せる前の塊ごと)にした 7 場面
add_test(NAME physics_lab_impact_convex COMMAND physics_lab --impact --fix roundedpc)
set_tests_properties(physics_lab_impact_convex PROPERTIES TIMEOUT 300)

# object_direct_gpu: 物の列 O-2c(T-1425。研究)。物の中のつなぎ目の直接の解き(整数の LDLᵀ)を 1 物 = 1 グループの Compute で走らせ、
# 時間(塊 16〜256・物 1 / 100 / 1000 個)と、CPU の手本(object_fixed.cpp)とのビット単位の一致・double との差を測る。
# シェーダーはここで DXC にかける(shaders/ の共通部分に足さない)。出力は bin/shaders/object_direct/<入口>.cso。
# 走らせ方: job.py run -Preset release -Exe object_direct_gpu
set(OBJECT_DIRECT_ENTRIES FactorPass SolvePass SolveFusedPass RhsPass LhsPass)  # 後ろ 3 つは T-1522 の 1 ティックの測り
# 形の違い(T-1437): <入口>_<形>.cso。v2 = T-1425 の形(段取りを groupshared 30 KB へ・64 スレッド)
set(OBJECT_DIRECT_VARIANTS v2 dev64 dev32 lanes64 lanes128 pack16x64 pack16x128 pack32x128 pack8x64 lanes64x128 lanes96 pack16x96)
set(OBJECT_DIRECT_DEFINES_v2 -D THREADS=64)
set(OBJECT_DIRECT_DEFINES_dev64 -D THREADS=64 -D SCHEDULE_IN_GROUPSHARED=0)
set(OBJECT_DIRECT_DEFINES_dev32 -D THREADS=32 -D SCHEDULE_IN_GROUPSHARED=0)
set(OBJECT_DIRECT_DEFINES_lanes64 -D THREADS=64 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_lanes128 -D THREADS=128 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
# packN x T: 1 物 N スレッド・グループ T スレッド(T / N 個の物を詰める)。対角は 1 列 6 スレッド(N ≥ 12)
set(OBJECT_DIRECT_DEFINES_pack16x64 -D THREADS=64 -D OBJECT_LANES=16 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_pack16x128 -D THREADS=128 -D OBJECT_LANES=16 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_pack32x128 -D THREADS=128 -D OBJECT_LANES=32 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_pack8x64 -D THREADS=64 -D OBJECT_LANES=8 -D SCHEDULE_IN_GROUPSHARED=0)
set(OBJECT_DIRECT_DEFINES_lanes64x128 -D THREADS=128 -D OBJECT_LANES=64 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_lanes96 -D THREADS=96 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_DEFINES_pack16x96 -D THREADS=96 -D OBJECT_LANES=16 -D SCHEDULE_IN_GROUPSHARED=0 -D DIAG_LANES=1)
set(OBJECT_DIRECT_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/object_direct_gpu.hlsl)
set(OBJECT_DIRECT_OUT ${CMAKE_BINARY_DIR}/bin/shaders/object_direct)
set(OBJECT_DIRECT_CSO "")
foreach(variant IN LISTS OBJECT_DIRECT_VARIANTS)
  foreach(entry IN LISTS OBJECT_DIRECT_ENTRIES)
    set(cso ${OBJECT_DIRECT_OUT}/${entry}_${variant}.cso)
    add_custom_command(
      OUTPUT ${cso}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${OBJECT_DIRECT_OUT}
      COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T cs_6_6 -E ${entry} -O3 -WX ${OBJECT_DIRECT_DEFINES_${variant}}
              -I ${PROJECT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR} -Fo ${cso} ${OBJECT_DIRECT_SOURCE}
      DEPENDS ${OBJECT_DIRECT_SOURCE} ${PROJECT_SOURCE_DIR}/shaders/common/physics_object_ldlt.hlsli
              ${PROJECT_SOURCE_DIR}/shaders/common/fixed.hlsli
      COMMENT "object_direct_gpu: ${entry}_${variant}"
      VERBATIM)
    list(APPEND OBJECT_DIRECT_CSO ${cso})
  endforeach()
endforeach()
add_custom_target(object_direct_gpu_shaders DEPENDS ${OBJECT_DIRECT_CSO})

add_executable(object_direct_gpu object_direct_gpu.cpp ${PROJECT_SOURCE_DIR}/engine/src/platform/agility_sdk.cpp)
target_precompile_headers(object_direct_gpu PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/pch.h)
target_link_libraries(object_direct_gpu PRIVATE physics_lab_core bicameral_gpu Microsoft::DirectX12-Agility)
add_dependencies(object_direct_gpu bicameral object_direct_gpu_shaders)  # bin/D3D12 とシェーダーを先に作る

# convex_contact_gpu: 丸めた凸の当たり(T-1503 の roundedpc)の GPU の費用の測り(T-1546。捨てる試作)。
# physics_lab --impact --fix roundedpc の場面を CPU の手本で走らせ、手本が当てた凸の組を記録して、同じ組を GPU の Compute
# (1 組 = 1 ウェーブ・float)で当てる。時間と CPU との合い方を出す。シェーダーはここで DXC にかける(shaders/ の共通部分に足さない)。
# 走らせ方: job.py run -Preset release -Exe convex_contact_gpu [-- --scenes 0,1 --counts 1000,4000]
set(CONVEX_CONTACT_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/convex_contact_gpu.hlsl)
set(CONVEX_CONTACT_CSO ${CMAKE_BINARY_DIR}/bin/shaders/convex_contact/CollidePass.cso)
add_custom_command(
  OUTPUT ${CONVEX_CONTACT_CSO}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/bin/shaders/convex_contact
  COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T cs_6_6 -E CollidePass -O3 -WX -Fo ${CONVEX_CONTACT_CSO} ${CONVEX_CONTACT_SOURCE}
  DEPENDS ${CONVEX_CONTACT_SOURCE}
  COMMENT "convex_contact_gpu: CollidePass"
  VERBATIM)
add_custom_target(convex_contact_gpu_shaders DEPENDS ${CONVEX_CONTACT_CSO})

add_executable(convex_contact_gpu convex_contact_gpu.cpp ${PROJECT_SOURCE_DIR}/engine/src/platform/agility_sdk.cpp)
target_precompile_headers(convex_contact_gpu PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/pch.h)
target_link_libraries(convex_contact_gpu PRIVATE physics_lab_core bicameral_gpu Microsoft::DirectX12-Agility)
add_dependencies(convex_contact_gpu bicameral convex_contact_gpu_shaders)  # bin/D3D12 とシェーダーを先に作る
