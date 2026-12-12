# Native C/C++ test fixtures and CTest suite registration.

# ---- C/C++ fixtures ----
if(NR_BUILD_LAYER OR MSVC)
  nr_layer_fixture(test_exchange layer/test_exchange.c)
  target_link_libraries(test_exchange PRIVATE Threads::Threads)
endif()

nr_fixture(test_surface_policy layer/test_surface_policy.c)
target_include_directories(test_surface_policy PRIVATE "${PROJECT_SOURCE_DIR}/src/layer")
target_link_libraries(test_surface_policy PRIVATE nr_vulkan Threads::Threads)

foreach(t test_weights_c test_net_c test_image_c)
  nr_fixture(${t} engine/${t}.c)
  target_link_libraries(${t} PRIVATE nr_runtime_c xmx)
  add_dependencies(${t} xmx shaders)
  if(MSVC)
    set_target_properties(${t} PROPERTIES C_STANDARD 11)
    # Delay-load libxmx so host-only checks run on machines without a Vulkan loader (CI).
    target_link_options(${t} PRIVATE "/DELAYLOAD:$<TARGET_FILE_NAME:xmx>")
    target_link_libraries(${t} PRIVATE delayimp)
  endif()
endforeach()

nr_fixture(test_daemon_c daemon/test_daemon_c.c)
target_include_directories(test_daemon_c PRIVATE
  "${PROJECT_SOURCE_DIR}/src/daemon"
  "${PROJECT_SOURCE_DIR}/src/ipc"
  "${PROJECT_SOURCE_DIR}/src/engine")
target_link_libraries(test_daemon_c PRIVATE nr_daemon_core nr_runtime_c)
set_target_properties(test_daemon_c PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(test_daemon_c PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(test_daemon_c PRIVATE m)
endif()

if(NR_BUILD_LAYER)
  foreach(test test_layer_loader test_present)
    nr_fixture(${test} layer/${test}.c)
    target_link_libraries(${test} PRIVATE nr_vulkan Threads::Threads)
  endforeach()
  foreach(test test_settled test_transfer_resources)
    nr_layer_fixture(${test} layer/${test}.c)
  endforeach()
  target_link_libraries(test_settled PRIVATE Threads::Threads)
  if(NOT WIN32 AND NR_BUILD_LAYER32)
    add_executable(test_layer_loader32 layer/test_layer_loader.c)
    target_compile_options(test_layer_loader32 PRIVATE -O2 -m32 -UNDEBUG)
    target_include_directories(test_layer_loader32 PRIVATE "${NR_VULKAN_INCLUDE}")
    target_link_options(test_layer_loader32 PRIVATE -m32)
    target_link_libraries(test_layer_loader32 PRIVATE vulkan)
    nr_output(test_layer_loader32)
  endif()
endif()

if(WIN32)
  foreach(test test_gpu_bridge test_gpu_rpc test_gpu_rpc_native)
    nr_fixture(${test} ipc/${test}.c)
    target_include_directories(${test} PRIVATE "${PROJECT_SOURCE_DIR}/src/ipc")
    target_link_libraries(${test} PRIVATE nr_vulkan)
  endforeach()
  nr_layer_fixture(test_device_teardown layer/test_device_teardown.c)
  nr_layer_fixture(test_gpu_only daemon/test_gpu_only.c)

  nr_fixture(test_gpu_interop ipc/test_gpu_interop.c)
  target_include_directories(test_gpu_interop PRIVATE "${PROJECT_SOURCE_DIR}/src/ipc")
  target_link_libraries(test_gpu_interop PRIVATE nr_vulkan user32)
  add_dependencies(test_gpu_interop xmx shaders)

  nr_fixture(test_gpu_d3d12 ipc/test_gpu_d3d12.c)
  target_include_directories(test_gpu_d3d12 PRIVATE "${PROJECT_SOURCE_DIR}/src/ipc")
  target_link_libraries(test_gpu_d3d12 PRIVATE d3d12 dxgi)
  add_dependencies(test_gpu_d3d12 xmx shaders)

  if(TARGET nr_layer)
    nr_fixture(test_gpu_present layer/test_gpu_present.c)
    target_link_libraries(test_gpu_present PRIVATE nr_vulkan user32 gdi32)
    add_dependencies(test_gpu_present nr_layer xmx nr_image nr_alloc shaders)
  endif()

  if(MSVC)
    target_compile_options(test_gpu_interop PRIVATE /utf-8)
    target_compile_options(test_gpu_present PRIVATE /utf-8)
    foreach(test test_menu_panel test_menu_side test_menu_keys test_menu_language
        test_menu_actions test_menu_pacing test_menu_choices)
      add_executable(${test} overlay/${test}.cpp)
      nr_layer_flags(${test})
      target_link_libraries(${test} PRIVATE nr_menu nr_vulkan_headers user32 gdi32)
      nr_output(${test})
    endforeach()
    nr_fixture(test_menu_persist overlay/test_menu_persist.c)
    nr_layer_flags(test_menu_persist)
    target_link_libraries(test_menu_persist PRIVATE nr_menu nr_vulkan_headers user32 gdi32)

    nr_fixture(test_focus_gate overlay/test_focus_gate.c "${PROJECT_SOURCE_DIR}/src/layer/nr_focus.c")
    nr_fixture(test_raw_mouse overlay/test_raw_mouse.c "${PROJECT_SOURCE_DIR}/src/overlay/nr_raw_mouse.c")
    nr_fixture(test_input_guard overlay/test_input_guard.c "${PROJECT_SOURCE_DIR}/src/overlay/nr_input_guard.c")
    foreach(test test_focus_gate test_raw_mouse test_input_guard)
      target_include_directories(${test} PRIVATE
        "${PROJECT_SOURCE_DIR}/src/layer"
        "${PROJECT_SOURCE_DIR}/src/overlay")
      target_link_libraries(${test} PRIVATE nr_vulkan_headers user32)
    endforeach()
  endif()
else()
  nr_fixture(test_gpu_rpc_linux ipc/test_gpu_rpc_linux.c)
  target_include_directories(test_gpu_rpc_linux PRIVATE "${PROJECT_SOURCE_DIR}/src/ipc")
  target_link_libraries(test_gpu_rpc_linux PRIVATE Threads::Threads)

  nr_fixture(test_gpu_interop ipc/test_gpu_interop.c)
  target_include_directories(test_gpu_interop PRIVATE "${PROJECT_SOURCE_DIR}/src/ipc")
  target_link_libraries(test_gpu_interop PRIVATE nr_vulkan)
  add_dependencies(test_gpu_interop xmx shaders)
endif()

# ---- CTest checks ----
find_package(Python3 REQUIRED COMPONENTS Interpreter)

nr_test(layer_surface_policy "$<TARGET_FILE:test_surface_policy>")
set_tests_properties(layer_surface_policy PROPERTIES LABELS "host")
if(NR_BUILD_LAYER)
  nr_test(layer_transfer_resources "$<TARGET_FILE:test_transfer_resources>")
  set_tests_properties(layer_transfer_resources PROPERTIES LABELS "host")
endif()
nr_test(layer_daemon_owner "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_daemon_owner.py")
nr_test(layer_gpu_transport "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ipc/test_gpu_transport.py")
nr_test(layer_gpu_only_daemon "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_gpu_only.py")
set_tests_properties(layer_daemon_owner layer_gpu_transport layer_gpu_only_daemon PROPERTIES LABELS "host")

if(WIN32)
  foreach(name gpu_bridge gpu_rpc gpu_rpc_native device_teardown gpu_only)
    nr_test(layer_${name} "$<TARGET_FILE:test_${name}>")
    set_tests_properties(layer_${name} PROPERTIES LABELS "host")
  endforeach()
  if(NR_ENABLE_GPU_SMOKE_TESTS)
    get_filename_component(NR_COMPILER_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
    nr_test(gpu_win32_interop "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/ipc/test_gpu_interop.py"
      --executable "$<TARGET_FILE:test_gpu_interop>")
    set_tests_properties(gpu_win32_interop PROPERTIES LABELS "gpu;manual;win32" TIMEOUT 90
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_interop>;$<TARGET_FILE:xmx>;${NR_SPV}")
    set_property(TEST gpu_win32_interop APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")

    nr_test(gpu_win32_d3d12 "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/ipc/test_gpu_d3d12.py"
      --executable "$<TARGET_FILE:test_gpu_d3d12>")
    set_tests_properties(gpu_win32_d3d12 PROPERTIES LABELS "gpu;manual;win32" TIMEOUT 90
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_d3d12>;$<TARGET_FILE:xmx>;${NR_SPV}")
    set_property(TEST gpu_win32_d3d12 APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")

    nr_test(gpu_win32_d3d12_network "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/ipc/test_gpu_d3d12.py" --network
      --executable "$<TARGET_FILE:test_gpu_d3d12>")
    set_tests_properties(gpu_win32_d3d12_network PROPERTIES LABELS "gpu;manual;win32" TIMEOUT 600
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_d3d12>;$<TARGET_FILE:xmx>;$<TARGET_FILE:nr_image>;$<TARGET_FILE:nr_alloc>;${NR_SPV};${NR_WORK_DIR}/mlxw/dlssnr-logical.safetensors")
    set_property(TEST gpu_win32_d3d12_network APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")

    if(TARGET test_gpu_present)
      nr_test(gpu_win32_present "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/layer/test_gpu_present.py" --run --sync-validation --exercise-controls
        --fixture "$<TARGET_FILE:test_gpu_present>" --layer "$<TARGET_FILE:nr_layer>")
      set_tests_properties(gpu_win32_present PROPERTIES LABELS "gpu;manual;win32" TIMEOUT 180
        REQUIRED_FILES "$<TARGET_FILE:test_gpu_present>;$<TARGET_FILE:nr_layer>;$<TARGET_FILE:xmx>;$<TARGET_FILE:nr_image>;$<TARGET_FILE:nr_alloc>;${NR_SPV};${NR_WORK_DIR}/mlxw/dlssnr-logical.safetensors")
      set_property(TEST gpu_win32_present APPEND PROPERTY ENVIRONMENT
        "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")
    endif()
  endif()
endif()

if(NR_BUILD_LAYER)
  nr_test(settled "$<TARGET_FILE:test_settled>")
  nr_test(layer_daemon "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_daemon.py")
  foreach(name ui_mask present temporal toggle panel)
    nr_test(layer_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/layer/test_${name}.py")
  endforeach()
  nr_test(layer_present_negative "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/layer/test_present.py" --negative-control)
  set_tests_properties(layer_present_negative PROPERTIES SKIP_RETURN_CODE 77)
  nr_test(layer_gpu_async "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/layer/test_gpu_async.py")
  set_tests_properties(layer_gpu_async PROPERTIES SKIP_RETURN_CODE 77)
  if(WIN32)
    nr_test(layer_menu_ui_fixtures "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/overlay/test_menu_ui_fixtures.py")
    set_tests_properties(layer_menu_ui_fixtures PROPERTIES
      REQUIRED_FILES "${NR_WORK_DIR}/test_menu_panel.exe;${NR_WORK_DIR}/test_menu_side.exe;${NR_WORK_DIR}/test_menu_keys.exe;${NR_WORK_DIR}/test_menu_language.exe;${NR_WORK_DIR}/test_menu_actions.exe;${NR_WORK_DIR}/test_menu_pacing.exe;${NR_WORK_DIR}/test_menu_choices.exe")
    foreach(name focus_gate raw_mouse input_guard)
      nr_test(layer_${name} "${NR_WORK_DIR}/test_${name}.exe")
      set_tests_properties(layer_${name} PROPERTIES REQUIRED_FILES "${NR_WORK_DIR}/test_${name}.exe")
    endforeach()
    nr_test(layer_menu_rows "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/overlay/test_menu_rows.py")
  endif()
  nr_test(layer_settings_live "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_settings_live.py")
endif()

foreach(name publish_check claims_check build_check)
  nr_test(${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/checks/${name}.py")
endforeach()
foreach(name release setup_proxy player_reports windows_wizard windows_launch
    windows_controls windows_setup windows_wizard_bridge nr_weights game_library)
  nr_test(packaging_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/packaging/test_${name}.py")
endforeach()
nr_test(profile_tables "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/bench/frame_profile.py" --tables)

foreach(name device_pick gemm_contract denorm input_fp16 compact_head
    window_block global_attention gemm_residual window_residual window_attention
    gemm_qkv glue ffn_fused staged_partial staged32 staged_packed gemm_e4m3 gemm_by_column
    prefer_tiled epilogue specialization gpu_report_network
    softmax_pack qkv_fusion scratch_arena graph frame_execution resident weights_c net_c image_c)
  nr_test(gpu_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/engine/test_${name}.py")
endforeach()

nr_test(gpu_weights_c_host "$<TARGET_FILE:test_weights_c>")
set_tests_properties(gpu_weights_c_host PROPERTIES LABELS "host")
nr_test(gpu_net_c_host "$<TARGET_FILE:test_net_c>")
set_tests_properties(gpu_net_c_host PROPERTIES LABELS "host")
nr_test(gpu_image_c_host "$<TARGET_FILE:test_image_c>")
set_tests_properties(gpu_image_c_host PROPERTIES LABELS "host")
nr_test(layer_daemon_c_host "$<TARGET_FILE:test_daemon_c>")
set_tests_properties(layer_daemon_c_host PROPERTIES LABELS "host")
nr_test(layer_daemon_c "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_daemon_c.py")
set_tests_properties(layer_daemon_c PROPERTIES
  REQUIRED_FILES "$<TARGET_FILE:nr_daemon>;$<TARGET_FILE:test_daemon_c>"
  DEPENDS layer_daemon_c_host)

if(NOT WIN32)
  nr_test(gpu_opencl_xe2 "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/engine/test_opencl_xe2.py")
  set_tests_properties(gpu_opencl_xe2 PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)
  nr_test(layer_gpu_rpc_linux "$<TARGET_FILE:test_gpu_rpc_linux>")
  set_tests_properties(layer_gpu_rpc_linux PROPERTIES LABELS "host")
  nr_test(gpu_fd_interop "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ipc/test_gpu_interop.py"
    --executable "$<TARGET_FILE:test_gpu_interop>")
  set_tests_properties(gpu_fd_interop PROPERTIES LABELS "gpu"
    REQUIRED_FILES "$<TARGET_FILE:test_gpu_interop>;$<TARGET_FILE:nr_daemon>;$<TARGET_FILE:xmx>")
endif()

foreach(name image_preprocess image_compose image_stats image_history)
  nr_test(gpu_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/engine/test_${name}.py")
  set_tests_properties(gpu_${name} PROPERTIES LABELS "gpu;image")
endforeach()
nr_test(gpu_image_pipeline "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/engine/test_image_pipeline.py" --full-model)
set_tests_properties(gpu_image_pipeline PROPERTIES LABELS "gpu;image")
nr_test(gpu_ffn_batch "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/engine/test_ffn_batch.py" --gpu)

foreach(name frame_cache native_image topology nr_model temporal_controls dump_raw dump_geometry)
  nr_test(ref_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ref/test_${name}.py")
endforeach()

nr_test(layer_spawn_exit "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_spawn_exit.py")
nr_test(layer_ui_resize "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/layer/test_ui_resize.py")
if(WIN32)
  nr_test(layer_alloc "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_alloc.py")
  nr_test(layer_pipe "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ipc/test_pipe.py")
  nr_test(layer_spawn_reasons "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/daemon/test_spawn_reasons.py")
  nr_test(layer_vulkan_proxy "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/layer/test_vulkan_proxy.py")
  foreach(name alloc pipe spawn_reasons vulkan_proxy)
    set_tests_properties(layer_${name} PROPERTIES SKIP_RETURN_CODE 77)
  endforeach()
endif()
