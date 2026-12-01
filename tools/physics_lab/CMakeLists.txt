# physics_lab: 物理の試作(double の AVBD。T-0016)。ツールなので浮動小数点を使ってよい(CLAUDE.md 原則 2)。
# 場面は engine の bicameral_physics(整数の定義)から読む。
# T-1425: 本体を physics_lab_core にまとめ、物ごとの直接の解きの GPU の測り(object_direct_gpu)と共有する。
add_library(physics_lab_core STATIC
  avbd_solver.cpp
  avbd_joints.cpp
  avbd_objects.cpp
  beam_lab.cpp
  box_collision.cpp
  object_fixed.cpp
)
target_include_directories(physics_lab_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(physics_lab_core PUBLIC bicameral_physics bicameral_core bicameral_fixed)

add_executable(physics_lab physics_lab.cpp)
target_link_libraries(physics_lab PRIVATE physics_lab_core)

# object_direct_gpu: 物の列 O-2c(T-1425。研究)。物の中のつなぎ目の直接の解き(整数の LDLᵀ)を 1 物 = 1 グループの Compute で走らせ、
# 時間(塊 16〜256・物 1 / 100 / 1000 個)と、CPU の手本(object_fixed.cpp)とのビット単位の一致・double との差を測る。
# シェーダーはここで DXC にかける(shaders/ の共通部分に足さない)。出力は bin/shaders/object_direct/<入口>.cso。
# 走らせ方: job.py run -Preset release -Exe object_direct_gpu
set(OBJECT_DIRECT_ENTRIES FactorPass SolvePass)
set(OBJECT_DIRECT_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/object_direct_gpu.hlsl)
set(OBJECT_DIRECT_OUT ${CMAKE_BINARY_DIR}/bin/shaders/object_direct)
set(OBJECT_DIRECT_CSO "")
foreach(entry IN LISTS OBJECT_DIRECT_ENTRIES)
  set(cso ${OBJECT_DIRECT_OUT}/${entry}.cso)
  add_custom_command(
    OUTPUT ${cso}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OBJECT_DIRECT_OUT}
    COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T cs_6_6 -E ${entry} -O3 -WX -I ${PROJECT_SOURCE_DIR}/shaders
            -I ${CMAKE_CURRENT_SOURCE_DIR} -Fo ${cso} ${OBJECT_DIRECT_SOURCE}
    DEPENDS ${OBJECT_DIRECT_SOURCE} ${CMAKE_CURRENT_SOURCE_DIR}/object_ldlt.hlsli
            ${PROJECT_SOURCE_DIR}/shaders/common/fixed.hlsli
    COMMENT "object_direct_gpu: ${entry}"
    VERBATIM)
  list(APPEND OBJECT_DIRECT_CSO ${cso})
endforeach()
add_custom_target(object_direct_gpu_shaders DEPENDS ${OBJECT_DIRECT_CSO})

add_executable(object_direct_gpu object_direct_gpu.cpp ${PROJECT_SOURCE_DIR}/engine/src/platform/agility_sdk.cpp)
target_precompile_headers(object_direct_gpu PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/pch.h)
target_link_libraries(object_direct_gpu PRIVATE physics_lab_core bicameral_gpu Microsoft::DirectX12-Agility)
add_dependencies(object_direct_gpu bicameral object_direct_gpu_shaders)  # bin/D3D12 とシェーダーを先に作る
