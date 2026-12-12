# The build: every library, layer, shader and fixture this tree makes, on Linux and on Windows,
# and the checks CTest runs. It is the only build description. The Makefile is the short way
# into it on Linux (`make`, `make test`); `tools\build_win.bat` drives it with MSVC on Windows,
# which is how a release is built; MinGW's gcc builds it there too. `src/tools/build_check.py`
# holds it to the shaders the runtime loads and to the flags the host passes' bytes rest on.
#
# Adapted from andyvand/dlss-nr-on-vulkan, commit
# 1519a7a9035a94bc40f2d45d52caafe5a2ad9800 (Apache-2.0; see NOTICE). The fork's portable GEMM
# and C frame library have not been imported.
cmake_minimum_required(VERSION 3.21)
# **CXX is required, not optional.** The in-game menu's backend is `nr_menu_ui.cpp` and the
# vendored ImGui is C++ throughout, both of which the layer links on Windows. With `LANGUAGES C`
# alone, CMake does not merely complain about a `.cpp` in a target's source list - it **silently
# never compiles it**, configures cleanly, and leaves the link to fail with LNK2019 or an
# undefined reference.
# Release unless asked otherwise, set before project(): with MSVC the platform's own default
# would be Debug (/Od /RTC1), and a value already in the cache is one it leaves alone.
if(NOT DEFINED CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
project(dlss_nr_on_intel LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT WIN32)
  message(FATAL_ERROR "This source tree builds on Linux and on Windows.")
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "Use an out-of-source build: cmake -S . -B work/cmake")
endif()
if(MSVC)
  # What tools\build_win.bat compiled with before it drove this file. The static C runtime, cl's
  # own default (/MT), so neither a game nor the daemon needs an MSVC runtime DLL of ours. C with
  # cl's default warnings and without NDEBUG, so the C fixtures' asserts hold; C++ - ImGui, the
  # panel and its fixtures - with NDEBUG. `/std:c11` only where it is needed (libxmx's
  # _Static_assert, the probe): it brings the conforming preprocessor with it, which the layer
  # was never built under.
  set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
  set(CMAKE_C_FLAGS_RELEASE "/O2")
  set(CMAKE_CXX_FLAGS_RELEASE "/O2 /DNDEBUG")
else()
  set(CMAKE_C_STANDARD 11)
  set(CMAKE_C_STANDARD_REQUIRED ON)
  set(CMAKE_C_EXTENSIONS ON)
endif()

# Windows' 32-bit layer is a second configure of this file with the x86 tools (build_win.bat's
# x86 step): NR_LAYER_ONLY builds the layer and its Vulkan proxy alone, as nr_layer32.dll and
# nr_vulkan_proxy32.dll. Linux builds its 32-bit layer beside the 64-bit one, with -m32.
option(NR_LAYER_ONLY "Only the layer and its Vulkan proxy, named ...32 (Windows' x86 build)" OFF)
if(NR_LAYER_ONLY AND NOT MSVC)
  message(FATAL_ERROR "NR_LAYER_ONLY is Windows' 32-bit build, with MSVC's x86 tools.")
endif()
# The layer and its harness - the fixtures that #include nr_layer.c and the Python checks that
# present through it - on Linux by default. On Windows the layer itself is MSVC's, built
# regardless (it is the release's); NR_BUILD_LAYER there adds its harness, which is Linux's by
# construction (Unix sockets), and MinGW's layer, both off by default as they always were.
if(WIN32)
  set(NR_LAYER_DEFAULT OFF)
else()
  set(NR_LAYER_DEFAULT ON)
endif()
option(NR_BUILD_LAYER "Build the Vulkan game layer and its harness" ${NR_LAYER_DEFAULT})
if(NR_LAYER_ONLY)
  set(NR_BUILD_TESTS OFF)
endif()
option(NR_BUILD_TESTS "Build the fixtures and register the checks with CTest" ON)
option(NR_ENABLE_GPU_SMOKE_TESTS
  "Register manual Win32 GPU interop/present tests (run outside the sandbox with an exclusive GPU slot)" OFF)
# The host passes' CPU floor for gcc and clang: x86-64-v3, every CPU since Haswell and Zen 1. F16C
# makes each `_Float16` conversion one instruction; without it each is a call into libgcc, and a
# frame was 5-13 % slower. On Lunar Lake v3 is as fast as -march=native and byte-identical. A
# release copies the library to other machines, so never -march=native there (build_check.py).
set(NR_IMAGE_ARCH "-march=x86-64-v3" CACHE STRING "the host passes' CPU floor (gcc and clang)")

# Python and the launchers find every artifact in source/work. Keep that contract explicit: do
# not expose an output-directory knob they cannot follow.
set(NR_WORK_DIR "${PROJECT_SOURCE_DIR}/work")
file(MAKE_DIRECTORY "${NR_WORK_DIR}")
find_package(Vulkan QUIET)
find_path(NR_VULKAN_INCLUDE vulkan/vulkan.h
  HINTS ${Vulkan_INCLUDE_DIRS} "${NR_WORK_DIR}/vulkan-headers/include"
        "$ENV{VULKAN_SDK}/include" "$ENV{VULKAN_SDK}/Include" REQUIRED)
add_library(nr_vulkan_headers INTERFACE)
target_include_directories(nr_vulkan_headers INTERFACE "${NR_VULKAN_INCLUDE}")
if(NOT NR_LAYER_ONLY)
  find_library(NR_VULKAN_LOADER NAMES vulkan vulkan-1
    HINTS "$ENV{VULKAN_SDK}/lib" "$ENV{VULKAN_SDK}/Lib" REQUIRED)
  find_program(NR_GLSLANG NAMES glslangValidator
    HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin" REQUIRED)
  add_library(nr_vulkan INTERFACE)
  target_link_libraries(nr_vulkan INTERFACE nr_vulkan_headers "${NR_VULKAN_LOADER}")
endif()
find_package(Threads REQUIRED)

# Every artifact lands in work/, with gcc's and clang's warnings on; MSVC keeps cl's default
# level, at which a build is clean.
function(nr_output target)
  set_target_properties(${target} PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${NR_WORK_DIR}/$<0:>"
    RUNTIME_OUTPUT_DIRECTORY "${NR_WORK_DIR}/$<0:>")
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()
endfunction()
# The libraries Python loads by name: work/lib<name>.so, and work/lib<name>.dll on Windows
# (src/gpu/xmx.py, native_library). MSVC exports nothing from a DLL unless told: with a PREFIX,
# every non-static function of SOURCE whose name starts with it, by its plain name, from a
# module-definition file written from the source at each build (tools/msvc_exports.cmake), so a
# function added later cannot go missing - which Python reports only as "function 'xmx_...' not
# found". gcc exports them by default.
function(nr_python_library target)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "SOURCE;PREFIX" "")
  nr_output(${target})
  if(WIN32)
    set_target_properties(${target} PROPERTIES PREFIX "lib" SUFFIX ".dll")
  endif()
  if(MSVC AND arg_PREFIX)
    set(def "${CMAKE_CURRENT_BINARY_DIR}/lib${target}.def")
    add_custom_command(OUTPUT "${def}"
      COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${PROJECT_SOURCE_DIR}/${arg_SOURCE}"
        "-DPREFIX=${arg_PREFIX}" "-DLIBRARY=lib${target}" "-DOUTPUT=${def}"
        -P "${PROJECT_SOURCE_DIR}/tools/msvc_exports.cmake"
      DEPENDS "${PROJECT_SOURCE_DIR}/${arg_SOURCE}" "${PROJECT_SOURCE_DIR}/tools/msvc_exports.cmake"
      VERBATIM)
    target_sources(${target} PRIVATE "${def}")
  endif()
endfunction()
# The flags of the layer's sources and of the fixtures built with them. With MSVC: /utf-8,
# because the menu's strings are Chinese, Russian and Spanish as well as English and cl
# otherwise reads the source in the system codepage (on a GBK machine "newline in constant" at
# compile time, mojibake at run time); /we4013, an implicit declaration as an error, as gcc 14
# has it, after one let a 64-bit pointer come back through an `int` twice; and for the C++,
# ImGui's maths operators and no Vulkan prototypes, since its calls go through the layer's own
# function pointers.
function(nr_layer_flags target)
  target_include_directories(${target} PRIVATE third_party/imgui src/layer)
  if(MSVC)
    target_compile_options(${target} PRIVATE /utf-8 $<$<COMPILE_LANGUAGE:C>:/we4013>)
    target_compile_definitions(${target} PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:VK_NO_PROTOTYPES> $<$<COMPILE_LANGUAGE:CXX>:IMGUI_DEFINE_MATH_OPERATORS>)
  else()
    target_compile_options(${target} PRIVATE -O2 -DIMGUI_DEFINE_MATH_OPERATORS)
  endif()
endfunction()

# The in-game menu: Windows only, by construction - the ImGui panel needs a font from the Windows
# font directory, keys read through `GetAsyncKeyState`, and the STORAGE usage its blend pass
# writes through. Its glue lives in `nr_menu_layer.c`, and `nr_menu_layer.h` gives the layer empty
# hooks where it does not exist, so on Linux `nr_layer.c` compiles with none of this: C only, no
# ImGui, no `libstdc++`. `NR_LAYER_SUPPORT` is NOT menu code: `nr_file.c` is the atomic write the
# settings and the log share, `nr_focus.c` answers "is the game in front" with a no-op arm off
# Windows. The layer uses both on every platform.
set(NR_LAYER_SUPPORT src/layer/nr_file.c src/layer/nr_focus.c)
if(WIN32)
  # Compiled once: every object goes into the layer and into the fixtures that include it, as
  # they always linked them, and a fixture of the menu's own takes from the static library only
  # the objects it calls.
  add_library(nr_menu_objects OBJECT
    src/layer/nr_menu_layer.c src/layer/nr_menu.c src/layer/nr_menu_font.c
    src/layer/nr_menu_strings.c src/layer/nr_menu_strings_lookup.c src/layer/nr_menu_bridge.c
    src/layer/nr_raw_mouse.c src/layer/nr_panel.c src/layer/nr_menu_floor.c
    src/layer/nr_input_guard.c ${NR_LAYER_SUPPORT}
    third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/imgui_impl_vulkan.cpp src/layer/nr_menu_ui.cpp src/layer/nr_menu_ui_vk.cpp)
  target_link_libraries(nr_menu_objects PRIVATE nr_vulkan_headers)
  nr_layer_flags(nr_menu_objects)
  if(NOT MSVC)
    target_compile_options(nr_menu_objects PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()
  add_library(nr_menu STATIC $<TARGET_OBJECTS:nr_menu_objects>)
  set(NR_LAYER_OBJECTS $<TARGET_OBJECTS:nr_menu_objects>)
else()
  set(NR_LAYER_OBJECTS ${NR_LAYER_SUPPORT})
endif()

# The Vulkan layer that puts the pass inside a running game. With MSVC it calls no Vulkan
# function by name: the loader hands it every pointer, so it links no vulkan-1.lib, whose own
# vkGetInstanceProcAddr would otherwise be exported in place of the layer's, and its exports are
# its own functions (nr_layer.def). On Windows its name is the manifest's: nr_layer.dll.
function(nr_layer_target target name)
  add_library(${target} SHARED src/layer/nr_layer.c ${NR_LAYER_OBJECTS})
  nr_layer_flags(${target})
  nr_output(${target})
  if(MSVC)
    target_sources(${target} PRIVATE src/layer/nr_layer.def)
    target_link_libraries(${target} PRIVATE nr_vulkan_headers user32 gdi32)
  else()
    target_link_libraries(${target} PRIVATE nr_vulkan Threads::Threads)
    if(WIN32)
      target_link_libraries(${target} PRIVATE user32 gdi32)
    endif()
  endif()
  if(WIN32)
    set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME ${name})
  endif()
endfunction()
# What setup puts beside a game as vulkan-1.dll: it sets the layer's environment in the game's own
# process, so NR is there however the game is started (nr_vulkan_proxy.c). MSVC's.
function(nr_proxy_target target name)
  add_library(${target} SHARED src/layer/nr_vulkan_proxy.c src/layer/nr_vulkan_proxy.def)
  target_include_directories(${target} PRIVATE src/layer)
  target_link_libraries(${target} PRIVATE nr_vulkan_headers)
  set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME ${name})
  nr_output(${target})
endfunction()

if(NR_LAYER_ONLY)
  # A 32-bit game - Dead or Alive 5, through DXVK's 32-bit d3d9.dll - loads a 32-bit layer; the
  # daemon it talks to stays 64-bit, on the same pipe.
  nr_layer_target(nr_layer nr_layer32)
  nr_proxy_target(nr_vulkan_proxy nr_vulkan_proxy32)
  message(STATUS "Windows x86 build: nr_layer32.dll and nr_vulkan_proxy32.dll into ${NR_WORK_DIR}")
  return()
endif()

# Every shader the runtime loads; `src/tools/build_check.py` fails the tests if one it names is
# missing here. Every shader depends on every shared GLSL include: a superset, so an edit to one
# rebuilds a few shaders too many, never too few. Nothing is defined per driver: libxmx chooses
# half_round's spelling when it builds each pipeline (publish.glsl's constant 1).
set(NR_SPV)
set(NR_GLSL_INCLUDES publish specialize residual_epilogue cosine_tree qkv_epilogue history_sample
  image_mask)
list(TRANSFORM NR_GLSL_INCLUDES PREPEND "${PROJECT_SOURCE_DIR}/src/gpu/")
list(TRANSFORM NR_GLSL_INCLUDES APPEND ".glsl")
function(nr_shader_env env output source)
  set(out "${NR_WORK_DIR}/${output}")
  add_custom_command(OUTPUT "${out}"
    COMMAND "${NR_GLSLANG}" --target-env ${env}
      "-I${PROJECT_SOURCE_DIR}/src/gpu" ${ARGN} -o "${out}" "${PROJECT_SOURCE_DIR}/${source}"
    DEPENDS "${PROJECT_SOURCE_DIR}/${source}" ${NR_GLSL_INCLUDES}
    VERBATIM)
  set(NR_SPV ${NR_SPV} "${out}" PARENT_SCOPE)
endfunction()
macro(nr_shader output source)
  nr_shader_env(vulkan1.3 ${output} ${source} ${ARGN})
endmacro()
nr_shader(gemm_resident.spv src/gpu/gemm_resident.comp)
# the same source, with a 16x32 block of the output held in one subgroup's registers
nr_shader(gemm_tiled.spv src/gpu/gemm_resident.comp -DRM=2 -DRN=2)
nr_shader(gemm_staged.spv src/gpu/gemm_staged.comp)
# 32-row blocks for a bottleneck of 32 tokens or fewer, with a 32- and a 64-deep K step
nr_shader(gemm_staged32.spv src/gpu/gemm_staged.comp -DSTAGED_BM=32)
nr_shader(gemm_staged32_deep.spv src/gpu/gemm_staged.comp -DSTAGED_BM=32 -DSTAGED_BK=64)
nr_shader(gemm_staged_wide.spv src/gpu/gemm_staged.comp -DSTAGED_BM=128 -DSTAGED_BN=64 -DSTAGED_WARPS=8 -DSTAGED_WARPS_N=2)
# the whole-row softmax on 256 lanes (attention.comp, softmax_rows)
nr_shader(attention_rows.spv src/gpu/attention.comp -DROW_LANES=256)
nr_shader(resident.spv src/gpu/resident.comp)
nr_shader(attention.spv src/gpu/attention.comp)
nr_shader(history.spv src/gpu/history.comp)
nr_shader(gemm_coopmat.spv src/gpu/gemm_coopmat.comp)
nr_shader(gemm_batched.spv src/gpu/gemm_coopmat_batched.comp)
nr_shader(gemm_f16acc.spv src/gpu/gemm_coopmat_f16acc.comp)
# Window attention's QK^T, softmax and PV in one pass (ProjectsCodex's phase42).
nr_shader(window_attention.spv src/gpu/window_attention.comp)
# A 32-channel window block's QKV projection, attention and output projection in one pass, its
# 16-bit build, and the probe libxmx runs before handing its matrix steps on in registers.
nr_shader(window_block.spv src/gpu/window_block.comp)
nr_shader(window_block_b16.spv src/gpu/window_block.comp -DBITS16=1)
nr_shader(window_block64.spv src/gpu/window_block_wide.comp -DHEADS=2u)
nr_shader(window_block64_b16.spv src/gpu/window_block_wide.comp -DHEADS=2u -DBITS16=1)
nr_shader(window_block128.spv src/gpu/window_block_wide.comp -DHEADS=4u)
nr_shader(window_block128_b16.spv src/gpu/window_block_wide.comp -DHEADS=4u -DBITS16=1)
nr_shader(window_layout_probe.spv src/gpu/window_layout_probe.comp)
nr_shader(global_attention.spv src/gpu/global_attention.comp)
# A 32-channel block's feed-forward in one pass, the hidden layer kept on chip.
nr_shader(ffn_fused.spv src/gpu/ffn_fused.comp)
nr_shader(image_preprocess.spv src/gpu/image_preprocess.comp)
nr_shader(image_compose.spv src/gpu/image_compose.comp)
nr_shader(image_stats.spv src/gpu/image_stats.comp)
nr_shader(image_history.spv src/gpu/image_history.comp)
# the same three with their division through double, which libxmx picks where the driver does
# not keep the float correction exact (Mesa; xmx_image_divide_f64)
nr_shader(image_preprocess_f64.spv src/gpu/image_preprocess.comp -DNR_DIVIDE_F64)
nr_shader(image_compose_f64.spv src/gpu/image_compose.comp -DNR_DIVIDE_F64)
nr_shader(image_history_f64.spv src/gpu/image_history.comp -DNR_DIVIDE_F64)
# The daemon's start-up probe (check_device), a bench tool's source: the daemon refuses to run
# the graph where the driver's float16 conversion is not what the build compiled in.
nr_shader(half_probe.spv src/bench/half_probe.comp)
# The GPU report's two matrix shapes, which coopmat_probe reads beside itself.
nr_shader(coopmat_bench8.spv src/probe/coopmat_bench.comp -DBN=8)
nr_shader(coopmat_bench16.spv src/probe/coopmat_bench.comp -DBN=16)
if(WIN32)
  # The panel, twice: a storage image's declared format has to match the image's, so the HDR
  # surface Aperture Desk Job presents (A2B10G10R10) cannot be written with the rgba8 build;
  # `nr_menu_create` picks by the swapchain's format. **At vulkan1.0, and that is a requirement,
  # not a preference.** The panel uses only storage images, storage buffers and a push constant,
  # and building it at 1.3 stamps SPIR-V 1.6 on the module, which is then INVALID for any game
  # that declares less than 1.3 (VUID-VkShaderModuleCreateInfo-pCode-08737). Intel's driver runs
  # such a module anyway; that does not make it valid, and `menu_device_reason` no longer checks.
  nr_shader_env(vulkan1.0 menu.spv src/gpu/menu.comp)
  nr_shader_env(vulkan1.0 menu_rgb10a2.spv src/gpu/menu.comp -DNR_MENU_TARGET_RGB10A2)
endif()
if(NR_BUILD_TESTS)
  # A test-only build whose specialization bit selects the softmax's other arm (softmax_pack.py).
  nr_shader(attention_ab.spv src/gpu/attention.comp -DSOFTMAX_AB)
endif()
add_custom_target(shaders ALL DEPENDS ${NR_SPV})

# The resident Vulkan runtime the daemon drives. libxmx keeps the Vulkan context alive across
# calls, so a block records as one command buffer.
add_library(xmx SHARED src/gpu/libxmx.c)
target_link_libraries(xmx PRIVATE nr_vulkan)
if(MSVC)
  set_target_properties(xmx PROPERTIES C_STANDARD 11)   # _Static_assert
else()
  target_compile_options(xmx PRIVATE -O2)
endif()
nr_python_library(xmx SOURCE src/gpu/libxmx.c PREFIX xmx_)
# C runtime components that replace the Python daemon's weight loading and graph setup.
add_library(nr_runtime_c STATIC src/gpu/nr_safetensors.c src/gpu/nr_weights_c.c src/gpu/nr_net_c.c src/gpu/nr_image_c.c)
target_include_directories(nr_runtime_c PUBLIC "${PROJECT_SOURCE_DIR}/src/gpu")
target_link_libraries(nr_runtime_c PUBLIC xmx)
if(MSVC)
  set_target_properties(nr_runtime_c PROPERTIES C_STANDARD 11)
else()
  # The tables from src/ref/nr_detmath.h are the same bits as libnr_image's only without a fused
  # multiply-add or fast maths, the contract nr_image keeps below. `-fno-math-errno` as there.
  target_compile_options(nr_runtime_c PRIVATE -O2 -ffp-contract=off -fno-fast-math -fno-math-errno
    -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(nr_runtime_c PUBLIC m)
endif()

add_library(nr_daemon_core STATIC src/layer/nr_daemon_core.c)
target_include_directories(nr_daemon_core PUBLIC "${PROJECT_SOURCE_DIR}/src/layer" "${PROJECT_SOURCE_DIR}/src/gpu")
target_link_libraries(nr_daemon_core PUBLIC nr_runtime_c)
set_target_properties(nr_daemon_core PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(nr_daemon_core PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(nr_daemon src/layer/nr_daemon.c)
target_include_directories(nr_daemon PRIVATE "${PROJECT_SOURCE_DIR}/src/layer" "${PROJECT_SOURCE_DIR}/src/gpu")
target_link_libraries(nr_daemon PRIVATE nr_daemon_core nr_runtime_c xmx Threads::Threads)
add_dependencies(nr_daemon xmx shaders)
nr_output(nr_daemon)
set_target_properties(nr_daemon PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(nr_daemon PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(nr_daemon PRIVATE m)
  # libxmx.so found beside it ($ORIGIN), where a Linux release keeps both, and not at this
  # checkout's absolute path, which the build writes otherwise (work/ is outside the build tree,
  # so BUILD_RPATH_USE_ORIGIN does not reach it).
  set_target_properties(nr_daemon PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
endif()
# The GPU report a release ships as nr_gpu_probe.exe (src/probe/coopmat_probe.c): the matrix
# shapes a GPU offers, checked and timed, for Arc A-series owners to send in. It reads its two
# shaders beside itself, and the Vulkan loader is all it needs.
add_executable(coopmat_probe src/probe/coopmat_probe.c)
target_link_libraries(coopmat_probe PRIVATE nr_vulkan)
if(MSVC)
  set_target_properties(coopmat_probe PROPERTIES C_STANDARD 11)
  target_compile_options(coopmat_probe PRIVATE /utf-8)
else()
  target_compile_options(coopmat_probe PRIVATE -O2)
endif()
nr_output(coopmat_probe)

# The host passes around the network, in C. The FP16 casts and the separate multiply and add
# are the contract: fused multiply-add or fast maths would change the last bit, and the output
# must be byte-identical to the NumPy it replaces (src/ref/test_native_image.py). OpenMP splits
# each pass by rows; no row reads another's result, so the bytes do not depend on it.
add_library(nr_image SHARED src/ref/nr_image.c)
nr_python_library(nr_image SOURCE src/ref/nr_image.c PREFIX nr_)
if(MSVC)
  # MSVC has no _Float16: with NR_F16C each half converts with F16C's one instruction, the same
  # bits for every float - the features pass 1.0-2.9 ms -> 0.4-0.8 at 720p and 1080p. MSVC's
  # /openmp rejects `#pragma omp parallel for` in C (C3015) and takes it in C++, so this file
  # goes through the C++ front end; without OpenMP every pass runs on one core. Not /arch:AVX2:
  # MSVC takes the intrinsics without it, and under it the composition, which MSVC does not
  # vectorise either way, was 0.1-0.4 ms slower.
  set_source_files_properties(src/ref/nr_image.c PROPERTIES LANGUAGE CXX)
  find_package(OpenMP REQUIRED COMPONENTS CXX)
  target_compile_options(nr_image PRIVATE /fp:precise)
  target_compile_definitions(nr_image PRIVATE NR_F16C _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(nr_image PRIVATE OpenMP::OpenMP_CXX)
else()
  # `-fno-trapping-math` changes no value - only whether a comparison may raise a floating-point
  # flag nobody reads - and it is what lets gcc turn the clamps into selects and vectorise the
  # fused composition's pixels (`compose_encode_row`).
  # `-fno-math-errno` changes none either: nr_detmath.h's sqrtf becomes the square-root
  # instruction, correctly rounded as glibc's is, rather than a call that sets errno below zero.
  # glibc 2.43 gave sqrtf a new symbol version, so the call made a library built on 2.43 or later
  # need it to load (2026-12-12); the instruction needs nothing.
  find_package(OpenMP REQUIRED COMPONENTS C)
  target_compile_options(nr_image PRIVATE -O3 -ffp-contract=off -fno-fast-math
    -fno-trapping-math -fno-math-errno)
  target_link_libraries(nr_image PRIVATE OpenMP::OpenMP_C)
  if(UNIX)
    target_link_libraries(nr_image PRIVATE m)
  endif()
  include(CheckCCompilerFlag)
  unset(NR_IMAGE_ARCH_OK CACHE)
  check_c_compiler_flag("${NR_IMAGE_ARCH}" NR_IMAGE_ARCH_OK)
  if(NR_IMAGE_ARCH_OK)
    separate_arguments(NR_IMAGE_ARCH_FLAGS UNIX_COMMAND "${NR_IMAGE_ARCH}")
    target_compile_options(nr_image PRIVATE ${NR_IMAGE_ARCH_FLAGS})
  else()
    message(WARNING "the compiler takes no ${NR_IMAGE_ARCH}: the host passes will convert "
                    "every half through libgcc, several times slower")
  endif()
endif()

if(WIN32)
  # The daemon's NumPy allocator on Windows, whose heap returns a frame's large blocks to the
  # system for the next frame to fault in again (src/layer/nr_alloc.py).
  add_library(nr_alloc SHARED src/layer/nr_alloc.c)
  if(NOT MSVC)
    target_compile_options(nr_alloc PRIVATE -O2)
  endif()
  nr_python_library(nr_alloc)   # its four functions say __declspec(dllexport) themselves
endif()

if(MSVC OR NR_BUILD_LAYER)
  nr_layer_target(nr_layer nr_layer)
endif()
if(MSVC)
  nr_proxy_target(nr_vulkan_proxy nr_vulkan_proxy)
  # The Windows setup window, a small native host that opens the WPF window without a console.
  add_custom_target(nr_setup ALL
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
      -File "${PROJECT_SOURCE_DIR}/tools/build_wizard.ps1" -Root "${PROJECT_SOURCE_DIR}"
    VERBATIM)
endif()
if(NR_BUILD_LAYER AND NOT WIN32)
  # The 32-bit layer, for 32-bit games under Proton (Dead or Alive 5 is one), wherever a 32-bit
  # compiler and a 32-bit Vulkan loader are installed; NR_BUILD_LAYER32 overrides. The same
  # sources as the 64-bit layer, and the layer a 32-bit game actually loads.
  include(CheckCSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS -m32)
  set(CMAKE_REQUIRED_LINK_OPTIONS -m32)
  set(CMAKE_REQUIRED_LIBRARIES vulkan)
  check_c_source_compiles("int main(void) { return 0; }" NR_HAVE_VULKAN32)
  unset(CMAKE_REQUIRED_FLAGS)
  unset(CMAKE_REQUIRED_LINK_OPTIONS)
  unset(CMAKE_REQUIRED_LIBRARIES)
  option(NR_BUILD_LAYER32 "Build the 32-bit layer too, for 32-bit games under Proton"
         ${NR_HAVE_VULKAN32})
  if(NR_BUILD_LAYER32)
    add_library(nr_layer32 SHARED src/layer/nr_layer.c ${NR_LAYER_SUPPORT})
    target_include_directories(nr_layer32 PRIVATE "${NR_VULKAN_INCLUDE}" third_party/imgui src/layer)
    target_compile_options(nr_layer32 PRIVATE -O2 -m32 -DIMGUI_DEFINE_MATH_OPERATORS)
    target_link_options(nr_layer32 PRIVATE -m32)
    target_link_libraries(nr_layer32 PRIVATE vulkan)
    nr_output(nr_layer32)
  endif()
endif()

if(NOT NR_BUILD_TESTS)
  message(STATUS "${CMAKE_SYSTEM_NAME}/XMX build; artifacts: ${NR_WORK_DIR}; no tests")
  return()
endif()

# ---- the fixtures ----
# A C fixture with its asserts on (-UNDEBUG; MSVC's C carries no NDEBUG).
function(nr_fixture target)
  add_executable(${target} ${ARGN})
  nr_output(${target})
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -O2 -UNDEBUG)
  endif()
endfunction()
# The fixtures that `#include "nr_layer.c"` rather than link the library carry the layer's every
# symbol - the menu's included, on Windows - so they link the menu's objects themselves.
function(nr_layer_fixture target source)
  nr_fixture(${target} ${source} ${NR_LAYER_OBJECTS})
  nr_layer_flags(${target})
  target_link_libraries(${target} PRIVATE nr_vulkan)
  if(WIN32)
    target_link_libraries(${target} PRIVATE user32 gdi32)
  endif()
endfunction()

# The layer's own exchange() as a fixture, which `#include "nr_layer.c"`: the masked case of
# src/layer/test_daemon.py exists nowhere else. MSVC's build has always had it.
if(NR_BUILD_LAYER OR MSVC)
  nr_layer_fixture(test_exchange src/layer/test_exchange.c)
  target_link_libraries(test_exchange PRIVATE Threads::Threads)
endif()
# The surface policy's decisions, with mocked dispatch: useful even where the layer is not built.
nr_fixture(test_surface_policy src/layer/test_surface_policy.c)
target_link_libraries(test_surface_policy PRIVATE nr_vulkan Threads::Threads)
nr_fixture(test_weights_c src/gpu/test_weights_c.c)
target_link_libraries(test_weights_c PRIVATE nr_runtime_c xmx)
add_dependencies(test_weights_c xmx shaders)
if(MSVC)
  set_target_properties(test_weights_c PROPERTIES C_STANDARD 11)
endif()
nr_fixture(test_net_c src/gpu/test_net_c.c)
target_link_libraries(test_net_c PRIVATE nr_runtime_c xmx)
add_dependencies(test_net_c xmx shaders)
if(MSVC)
  set_target_properties(test_net_c PROPERTIES C_STANDARD 11)
endif()
nr_fixture(test_image_c src/gpu/test_image_c.c)
target_link_libraries(test_image_c PRIVATE nr_runtime_c xmx)
add_dependencies(test_image_c xmx shaders)
if(MSVC)
  set_target_properties(test_image_c PROPERTIES C_STANDARD 11)
  # These three run their host checks with no arguments (run_tests.py's cpu kind), and those call
  # nothing in libxmx: loaded at its first call, it is not needed there, so a machine with no
  # Vulkan loader (GitHub's) runs them too.
  foreach(t test_weights_c test_net_c test_image_c)
    target_link_options(${t} PRIVATE "/DELAYLOAD:$<TARGET_FILE_NAME:xmx>")
    target_link_libraries(${t} PRIVATE delayimp)
  endforeach()
endif()
nr_fixture(test_daemon_c src/layer/test_daemon_c.c)
target_include_directories(test_daemon_c PRIVATE "${PROJECT_SOURCE_DIR}/src/layer" "${PROJECT_SOURCE_DIR}/src/gpu")
target_link_libraries(test_daemon_c PRIVATE nr_daemon_core nr_runtime_c)
set_target_properties(test_daemon_c PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(test_daemon_c PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(test_daemon_c PRIVATE m)
endif()
if(NR_BUILD_LAYER)
  foreach(test test_layer_loader test_present)
    nr_fixture(${test} src/layer/${test}.c)
    target_link_libraries(${test} PRIVATE nr_vulkan Threads::Threads)
  endforeach()
  # A frame settled, and its transfer resources' lives: each `#include "nr_layer.c"`.
  foreach(test test_settled test_transfer_resources)
    nr_layer_fixture(${test} src/layer/${test}.c)
  endforeach()
  target_link_libraries(test_settled PRIVATE Threads::Threads)
  if(NOT WIN32 AND NR_BUILD_LAYER32)
    # The loader's view of the 32-bit layer, for `make test-proton`.
    add_executable(test_layer_loader32 src/layer/test_layer_loader.c)
    target_compile_options(test_layer_loader32 PRIVATE -O2 -m32 -UNDEBUG)
    target_include_directories(test_layer_loader32 PRIVATE "${NR_VULKAN_INCLUDE}")
    target_link_options(test_layer_loader32 PRIVATE -m32)
    target_link_libraries(test_layer_loader32 PRIVATE vulkan)
    nr_output(test_layer_loader32)
  endif()
endif()
if(WIN32)
  # The shared-resource bridge of protocols 2 and 3, the RPC framing and the native handles,
  # with mocked devices.
  foreach(test test_gpu_bridge test_gpu_rpc test_gpu_rpc_native)
    nr_fixture(${test} src/layer/${test}.c)
    target_link_libraries(${test} PRIVATE nr_vulkan)
  endforeach()
  # A device lost and torn down, and the GPU-only path: both `#include "nr_layer.c"`.
  foreach(test test_device_teardown test_gpu_only)
    nr_layer_fixture(${test} src/layer/${test}.c)
  endforeach()
  # Owned diagnostic fixtures, never installed games. Building one builds its runtime
  # prerequisites, but does not run it.
  nr_fixture(test_gpu_interop src/layer/test_gpu_interop.c)
  target_link_libraries(test_gpu_interop PRIVATE nr_vulkan user32)
  add_dependencies(test_gpu_interop xmx shaders)
  # The D3D12 client of protocol 3, as the XeSS proxy is: no Vulkan in it.
  nr_fixture(test_gpu_d3d12 src/layer/test_gpu_d3d12.c)
  target_link_libraries(test_gpu_d3d12 PRIVATE d3d12 dxgi)
  add_dependencies(test_gpu_d3d12 xmx shaders)
  # A hidden Win32 window presenting through the real layer.
  if(TARGET nr_layer)
    nr_fixture(test_gpu_present src/layer/test_gpu_present.c)
    target_link_libraries(test_gpu_present PRIVATE nr_vulkan user32 gdi32)
    add_dependencies(test_gpu_present nr_layer xmx nr_image nr_alloc shaders)
  endif()
  if(MSVC)
    target_compile_options(test_gpu_interop PRIVATE /utf-8)
    target_compile_options(test_gpu_present PRIVATE /utf-8)
    # The panel's own fixtures, headless: no Vulkan device, so they run on any machine this file
    # builds on. The C++ ones drive ImGui and take its flags; each links only the menu's objects
    # it calls.
    #   test_menu_panel     the panel's own reporting
    #   test_menu_side      the menu's C side against the same panel
    #   test_menu_keys      the hotkeys, by structure (it reads the sources, from the repository)
    #   test_menu_language  the language select matches the rows
    #   test_menu_actions   Reset, Revert and the effect checkbox
    #   test_menu_pacing    async, the GPU path and the cadence, and the proxy's environment file
    #   test_menu_choices   a choice list is only as long as its count
    #   test_menu_persist   the settings file under the menu, outside edits included (C)
    foreach(test test_menu_panel test_menu_side test_menu_keys test_menu_language
        test_menu_actions test_menu_pacing test_menu_choices)
      add_executable(${test} src/layer/${test}.cpp)
      nr_layer_flags(${test})
      target_link_libraries(${test} PRIVATE nr_menu nr_vulkan_headers user32 gdi32)
      nr_output(${test})
    endforeach()
    nr_fixture(test_menu_persist src/layer/test_menu_persist.c)
    nr_layer_flags(test_menu_persist)
    target_link_libraries(test_menu_persist PRIVATE nr_menu nr_vulkan_headers user32 gdi32)
    # Which window in front means "the user is here", the rule the panel's input gating rests
    # on; the game's own raw-input registration surviving ours; the panel's keys and clicks kept
    # from the game's window while it is open. Each with the one source it covers.
    nr_fixture(test_focus_gate src/layer/test_focus_gate.c src/layer/nr_focus.c)
    nr_fixture(test_raw_mouse src/layer/test_raw_mouse.c src/layer/nr_raw_mouse.c)
    nr_fixture(test_input_guard src/layer/test_input_guard.c src/layer/nr_input_guard.c)
    foreach(test test_focus_gate test_raw_mouse test_input_guard)
      target_include_directories(${test} PRIVATE src/layer)
      target_link_libraries(${test} PRIVATE nr_vulkan_headers user32)
    endforeach()
  endif()
else()
  # The same export and import between two processes on one device on Linux, by file descriptors
  # over a socket (2026-12-12): src/layer/test_gpu_interop.py runs it.
  nr_fixture(test_gpu_interop src/layer/test_gpu_interop.c)
  target_link_libraries(test_gpu_interop PRIVATE nr_vulkan)
  add_dependencies(test_gpu_interop xmx shaders)
endif()

# ---- the checks ----
enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
function(nr_test name)
  add_test(NAME ${name} COMMAND ${ARGN})
  # GPU tests share one device; concurrent processes distort timing and can exhaust
  # the iGPU's memory. Several layer tests also drive temporary daemon processes.
  set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  if(WIN32)
    # Windows' Python opens text in the ANSI code page, and the notes and the README the
    # checks read are UTF-8.
    set_property(TEST ${name} APPEND PROPERTY ENVIRONMENT "PYTHONUTF8=1")
  endif()
endfunction()
nr_test(layer_surface_policy "$<TARGET_FILE:test_surface_policy>")
set_tests_properties(layer_surface_policy PROPERTIES LABELS "host")
if(NR_BUILD_LAYER)
  nr_test(layer_transfer_resources "$<TARGET_FILE:test_transfer_resources>")
  set_tests_properties(layer_transfer_resources PROPERTIES LABELS "host")
endif()
nr_test(layer_daemon_owner "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_daemon_owner.py")
nr_test(layer_gpu_transport "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_transport.py")
nr_test(layer_gpu_only_daemon "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_only.py")
set_tests_properties(layer_daemon_owner layer_gpu_transport layer_gpu_only_daemon PROPERTIES LABELS "host")
if(WIN32)
  foreach(name gpu_bridge gpu_rpc gpu_rpc_native device_teardown gpu_only)
    nr_test(layer_${name} "$<TARGET_FILE:test_${name}>")
    set_tests_properties(layer_${name} PROPERTIES LABELS "host")
  endforeach()
  if(NR_ENABLE_GPU_SMOKE_TESTS)
    # Opt-in inventory only: an ordinary unfiltered CTest run must not open Win32 WSI or contend
    # with another GPU process. REQUIRED_FILES also keeps the Python harness from launching
    # before the prerequisites exist.
    get_filename_component(NR_COMPILER_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
    nr_test(gpu_win32_interop "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_interop.py"
      --executable "$<TARGET_FILE:test_gpu_interop>")
    set_tests_properties(gpu_win32_interop PROPERTIES LABELS "gpu;manual;win32"
      TIMEOUT 90
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_interop>;$<TARGET_FILE:xmx>;${NR_SPV}")
    set_property(TEST gpu_win32_interop APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")
    nr_test(gpu_win32_d3d12 "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_d3d12.py"
      --executable "$<TARGET_FILE:test_gpu_d3d12>")
    set_tests_properties(gpu_win32_d3d12 PROPERTIES LABELS "gpu;manual;win32"
      TIMEOUT 90
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_d3d12>;$<TARGET_FILE:xmx>;${NR_SPV}")
    set_property(TEST gpu_win32_d3d12 APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")
    nr_test(gpu_win32_d3d12_network "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_d3d12.py" --network
      --executable "$<TARGET_FILE:test_gpu_d3d12>")
    set_tests_properties(gpu_win32_d3d12_network PROPERTIES LABELS "gpu;manual;win32"
      TIMEOUT 600
      REQUIRED_FILES "$<TARGET_FILE:test_gpu_d3d12>;$<TARGET_FILE:xmx>;$<TARGET_FILE:nr_image>;$<TARGET_FILE:nr_alloc>;${NR_SPV};${NR_WORK_DIR}/mlxw/dlssnr-logical.safetensors")
    set_property(TEST gpu_win32_d3d12_network APPEND PROPERTY ENVIRONMENT
      "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")
    if(TARGET test_gpu_present)
      nr_test(gpu_win32_present "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_present.py" --run --sync-validation --exercise-controls
        --fixture "$<TARGET_FILE:test_gpu_present>" --layer "$<TARGET_FILE:nr_layer>")
      set_tests_properties(gpu_win32_present PROPERTIES LABELS "gpu;manual;win32"
        TIMEOUT 180
        REQUIRED_FILES "$<TARGET_FILE:test_gpu_present>;$<TARGET_FILE:nr_layer>;$<TARGET_FILE:xmx>;$<TARGET_FILE:nr_image>;$<TARGET_FILE:nr_alloc>;${NR_SPV};${NR_WORK_DIR}/mlxw/dlssnr-logical.safetensors")
      set_property(TEST gpu_win32_present APPEND PROPERTY ENVIRONMENT
        "NR_ROOT=${PROJECT_SOURCE_DIR}" "NR_DLL_PATH=${NR_COMPILER_BIN}")
    endif()
  endif()
endif()
if(NR_BUILD_LAYER)
  nr_test(settled "$<TARGET_FILE:test_settled>")
  foreach(name daemon ui_mask present temporal toggle panel)
    nr_test(layer_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_${name}.py")
  endforeach()
  nr_test(layer_present_negative "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/src/layer/test_present.py" --negative-control)
  set_tests_properties(layer_present_negative PROPERTIES SKIP_RETURN_CODE 77)
  if(WIN32)
    # The panel's own fixtures, its focus rule, the game's raw input and the input guard:
    # Windows-only by construction - ImGui, GetAsyncKeyState, user32 - and MSVC's. REQUIRED_FILES
    # keeps another compiler's CTest from running them before they exist.
    nr_test(layer_menu_ui_fixtures "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/src/layer/test_menu_ui_fixtures.py")
    set_tests_properties(layer_menu_ui_fixtures PROPERTIES
      REQUIRED_FILES "${NR_WORK_DIR}/test_menu_panel.exe;${NR_WORK_DIR}/test_menu_side.exe;${NR_WORK_DIR}/test_menu_keys.exe;${NR_WORK_DIR}/test_menu_language.exe;${NR_WORK_DIR}/test_menu_actions.exe;${NR_WORK_DIR}/test_menu_pacing.exe;${NR_WORK_DIR}/test_menu_choices.exe")
    foreach(name focus_gate raw_mouse input_guard)
      nr_test(layer_${name} "${NR_WORK_DIR}/test_${name}.exe")
      set_tests_properties(layer_${name} PROPERTIES REQUIRED_FILES "${NR_WORK_DIR}/test_${name}.exe")
    endforeach()
  endif()
  nr_test(layer_settings_live "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_settings_live.py")
  # `test_menu_rows.py` reads the C table by COMPILING a probe with the Visual Studio compiler
  # and running it: Windows only.
  if(WIN32)
    nr_test(layer_menu_rows "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_menu_rows.py")
  endif()
endif()
foreach(name publish_check claims_check build_check)
  nr_test(${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/tools/${name}.py")
endforeach()
nr_test(release "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/tools/test_release.py")
nr_test(setup_proxy "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/tools/test_setup_proxy.py")
nr_test(player_reports "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/tools/test_player_reports.py")
# The Windows setup's own suites, which skip what needs Windows.
foreach(name windows_wizard windows_launch windows_controls windows_setup windows_wizard_bridge
    nr_weights game_library)
  nr_test(tools_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/tools/test_${name}.py")
endforeach()
nr_test(profile_tables "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/bench/frame_profile.py" --tables)
foreach(name device_pick gemm_contract denorm input_fp16 compact_head
    window_block global_attention gemm_residual window_residual window_attention
    gemm_qkv glue ffn_fused staged_partial staged32 staged_packed gemm_e4m3 gemm_by_column
    prefer_tiled epilogue specialization gpu_report_network
    softmax_pack qkv_fusion scratch_arena graph frame_execution resident weights_c net_c image_c)
  nr_test(gpu_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/gpu/test_${name}.py")
endforeach()
nr_test(gpu_weights_c_host "$<TARGET_FILE:test_weights_c>")
set_tests_properties(gpu_weights_c_host PROPERTIES LABELS "host")
nr_test(gpu_net_c_host "$<TARGET_FILE:test_net_c>")
set_tests_properties(gpu_net_c_host PROPERTIES LABELS "host")
nr_test(gpu_image_c_host "$<TARGET_FILE:test_image_c>")
set_tests_properties(gpu_image_c_host PROPERTIES LABELS "host")
nr_test(layer_daemon_c_host "$<TARGET_FILE:test_daemon_c>")
set_tests_properties(layer_daemon_c_host PROPERTIES LABELS "host")
nr_test(layer_daemon_c "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_daemon_c.py")
set_tests_properties(layer_daemon_c PROPERTIES
  REQUIRED_FILES "$<TARGET_FILE:nr_daemon>;$<TARGET_FILE:test_daemon_c>"
  DEPENDS layer_daemon_c_host)
if(NOT WIN32)
  # The GPU transport between two processes by file descriptors, and both daemons' answers through
  # it the same bytes as through their sockets (2026-12-12). Windows' runs as gpu_win32_interop.
  nr_test(gpu_fd_interop "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_gpu_interop.py"
    --executable "$<TARGET_FILE:test_gpu_interop>")
  set_tests_properties(gpu_fd_interop PROPERTIES LABELS "gpu"
    REQUIRED_FILES "$<TARGET_FILE:test_gpu_interop>;$<TARGET_FILE:nr_daemon>;$<TARGET_FILE:xmx>")
endif()
foreach(name image_preprocess image_compose image_stats image_history)
  nr_test(gpu_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/gpu/test_${name}.py")
  set_tests_properties(gpu_${name} PROPERTIES LABELS "gpu;image")
endforeach()
nr_test(gpu_image_pipeline "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/gpu/test_image_pipeline.py" --full-model)
set_tests_properties(gpu_image_pipeline PROPERTIES LABELS "gpu;image")
# No host-only entries for these: each script's host checks are the first half of its gpu_image_
# entry above. Without a device, the scripts take the flag themselves; `make test-image-host`
# runs all five that way.
nr_test(gpu_ffn_batch "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/gpu/test_ffn_batch.py" --gpu)
foreach(name frame_cache native_image topology nr_model temporal_controls dump_raw dump_geometry)
  nr_test(ref_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/ref/test_${name}.py")
endforeach()
# The daemon ends with its game on both systems: a process handle there, a pidfd here.
nr_test(layer_spawn_exit "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_spawn_exit.py")
# The panel's image follows the swapchain's extent. It reads the sources only, so it runs here
# too, although the panel is Windows-only.
nr_test(layer_ui_resize "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_ui_resize.py")
if(WIN32)
  foreach(name alloc pipe spawn_reasons vulkan_proxy)
    nr_test(layer_${name} "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/src/layer/test_${name}.py")
    set_tests_properties(layer_${name} PROPERTIES SKIP_RETURN_CODE 77)
  endforeach()
endif()
message(STATUS "${CMAKE_SYSTEM_NAME}/XMX build; artifacts: ${NR_WORK_DIR}; layer harness: ${NR_BUILD_LAYER}")
