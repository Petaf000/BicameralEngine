# async_compute_probe: T-1594【研究】非同期 compute の捨てる試作。シミュ風の整数の compute を COMPUTE キューで、描画風の画面いっぱいの PS を
# DIRECT キューで同時に投げ、GPU の上で重なるか(1 フレームの合計の GPU 時間)と、別のキューでも結果が同じか(D-709)を測る。
# シェーダーはここで DXC にかける(shaders/ の共通部分に足さない。tools の中なので float_check の外)。出力は bin/shaders/async_probe/<入口>.cso。
# 走らせ方: job.py run -Preset release -Exe async_compute_probe [-- --frames 31 --soak 300]
set(ASYNC_PROBE_ENTRIES
  InitCs:cs_6_6 AluCs:cs_6_6 LocalCs:cs_6_6 StreamCs:cs_6_6 HashCs:cs_6_6 FullVs:vs_6_6 RenderPs:ps_6_6)
set(ASYNC_PROBE_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/async_probe.hlsl)
set(ASYNC_PROBE_OUT ${CMAKE_BINARY_DIR}/bin/shaders/async_probe)
set(ASYNC_PROBE_CSO "")
foreach(pair IN LISTS ASYNC_PROBE_ENTRIES)
  string(REPLACE ":" ";" parts ${pair})
  list(GET parts 0 entry)
  list(GET parts 1 profile)
  set(cso ${ASYNC_PROBE_OUT}/${entry}.cso)
  add_custom_command(
    OUTPUT ${cso}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${ASYNC_PROBE_OUT}
    COMMAND ${DIRECTX_DXC_TOOL} -HV 2021 -T ${profile} -E ${entry} -O3 -WX -Fo ${cso} ${ASYNC_PROBE_SOURCE}
    DEPENDS ${ASYNC_PROBE_SOURCE}
    COMMENT "async_probe: ${entry}"
    VERBATIM)
  list(APPEND ASYNC_PROBE_CSO ${cso})
endforeach()
add_custom_target(async_probe_shaders DEPENDS ${ASYNC_PROBE_CSO})

add_executable(async_compute_probe async_compute_probe.cpp ${PROJECT_SOURCE_DIR}/engine/src/platform/agility_sdk.cpp)
target_precompile_headers(async_compute_probe PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/pch.h)
target_link_libraries(async_compute_probe PRIVATE bicameral_gpu Microsoft::DirectX12-Agility)
add_dependencies(async_compute_probe bicameral async_probe_shaders)  # bin/D3D12 とシェーダーを先に作る
