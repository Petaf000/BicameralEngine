# impact_split: 物の列 O-3「当たった所からの分け直し」の試作(T-1413。研究・CPU)。
# 物のボクセルを衝撃の記録 1 つで分け直し、断面と斜めの図(PNG)と CPU の費用を書き出す。
# ツールなので浮動小数点を使ってよい(CLAUDE.md 原則 2)。engine には依らない(捨てる試作。main の共通部分に足さない)。
add_library(impact_split_core STATIC
  voxel_object.cpp
  impact_split.cpp
)
target_include_directories(impact_split_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(impact_split
  impact_main.cpp
  image_out.cpp
)
target_link_libraries(impact_split PRIVATE impact_split_core)

# impact_split_gpu: 物の列 O-4(T-1414。GPU の費用の測り)。同じ分け直しを Compute のパス(impact_split_gpu.hlsl)で走らせ、
# V = 2 千〜26 万で時間を測り、CPU の結果と分かれ方を比べる。シェーダーはここで DXC にかける(shaders/ の共通部分に足さない。
# tools の中なので float_check の外)。出力は bin/shaders/impact_split/<入口>.cso。
# 走らせ方: job.py run -Preset release -Exe impact_split_gpu
set(IMPACT_SPLIT_GPU_ENTRIES
  ClearPass HistogramPass SetupPass ScatterPass SeedCompactPass AssignPass UnionPass CompressPass CountRootsPass
  ScanGroupsPass RootIdsPass RelabelPass InfoSumPass InfoFinishPass ExtentPass FacesPass HashCompactPass RankCountPass CutPass)
set(IMPACT_SPLIT_GPU_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/impact_split_gpu.hlsl)
set(IMPACT_SPLIT_GPU_OUT ${CMAKE_BINARY_DIR}/bin/shaders/impact_split)
set(IMPACT_SPLIT_GPU_CSO "")
foreach(entry IN LISTS IMPACT_SPLIT_GPU_ENTRIES)
  set(cso ${IMPACT_SPLIT_GPU_OUT}/${entry}.cso)
  add_custom_command(
    OUTPUT ${cso}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${IMPACT_SPLIT_GPU_OUT}
    COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T cs_6_6 -E ${entry} -O3 -WX -Fo ${cso} ${IMPACT_SPLIT_GPU_SOURCE}
    DEPENDS ${IMPACT_SPLIT_GPU_SOURCE}
    COMMENT "impact_split_gpu: ${entry}"
    VERBATIM)
  list(APPEND IMPACT_SPLIT_GPU_CSO ${cso})
endforeach()
add_custom_target(impact_split_gpu_shaders DEPENDS ${IMPACT_SPLIT_GPU_CSO})

add_executable(impact_split_gpu impact_gpu_main.cpp ${PROJECT_SOURCE_DIR}/engine/src/platform/agility_sdk.cpp)
target_precompile_headers(impact_split_gpu PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/pch.h)
target_link_libraries(impact_split_gpu PRIVATE impact_split_core bicameral_gpu Microsoft::DirectX12-Agility)
add_dependencies(impact_split_gpu bicameral impact_split_gpu_shaders)  # bin/D3D12 とシェーダーを先に作る

# impact_anim: 同じ分け直しで、欠片が離れていく動きを PNG の連番に書く(GIF にするのは外で make_gif.py。動きは簡単化。本番は O-5)
add_executable(impact_anim
  anim.cpp
  image_out.cpp
)
target_link_libraries(impact_anim PRIVATE impact_split_core)
