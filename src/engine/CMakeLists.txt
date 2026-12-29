# Core Vulkan cooperative-matrix GPU inference engine (`libxmx` + C runtime library).

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32)
  set(NR_OPENCL_XE2_SRC_H "${CMAKE_CURRENT_BINARY_DIR}/nr_opencl_xe2_src.h")
  set(NR_OPENCL_XE2_FAST_SRC_H "${CMAKE_CURRENT_BINARY_DIR}/nr_opencl_xe2_fast_src.h")
  set(NR_OPENCL_XE2_XVE_SRC_H "${CMAKE_CURRENT_BINARY_DIR}/nr_opencl_xe2_xve_src.h")
  set(NR_OPENCL_XE2_IMAGE_SRC_H "${CMAKE_CURRENT_BINARY_DIR}/nr_opencl_xe2_image_src.h")
  add_custom_command(
    OUTPUT "${NR_OPENCL_XE2_SRC_H}"
    COMMAND "${CMAKE_COMMAND}"
      "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_kernels.cl"
      "-DOUT=${NR_OPENCL_XE2_SRC_H}"
      "-DSYM=NR_OPENCL_XE2_SRC"
      -P "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_kernels.cl"
            "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    COMMENT "Embedding opencl/xe2_kernels.cl")
  add_custom_command(
    OUTPUT "${NR_OPENCL_XE2_FAST_SRC_H}"
    COMMAND "${CMAKE_COMMAND}"
      "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_fast_int8.cl"
      "-DOUT=${NR_OPENCL_XE2_FAST_SRC_H}"
      "-DSYM=NR_OPENCL_XE2_FAST_SRC"
      -P "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_fast_int8.cl"
            "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    COMMENT "Embedding opencl/xe2_fast_int8.cl")
  add_custom_command(
    OUTPUT "${NR_OPENCL_XE2_XVE_SRC_H}"
    COMMAND "${CMAKE_COMMAND}"
      "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_fast_xve.cl"
      "-DOUT=${NR_OPENCL_XE2_XVE_SRC_H}"
      "-DSYM=NR_OPENCL_XE2_XVE_SRC"
      -P "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_fast_xve.cl"
            "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    COMMENT "Embedding opencl/xe2_fast_xve.cl")
  add_custom_command(
    OUTPUT "${NR_OPENCL_XE2_IMAGE_SRC_H}"
    COMMAND "${CMAKE_COMMAND}"
      "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_image.cl"
      "-DOUT=${NR_OPENCL_XE2_IMAGE_SRC_H}"
      "-DSYM=NR_OPENCL_XE2_IMAGE_SRC"
      -P "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/opencl/xe2_image.cl"
            "${PROJECT_SOURCE_DIR}/cmake/embed_text.cmake"
    COMMENT "Embedding opencl/xe2_image.cl")
  add_library(xmx SHARED libxmx.c nr_opencl_xe2.c "${NR_OPENCL_XE2_SRC_H}" "${NR_OPENCL_XE2_FAST_SRC_H}"
    "${NR_OPENCL_XE2_XVE_SRC_H}" "${NR_OPENCL_XE2_IMAGE_SRC_H}")
  target_include_directories(xmx PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
else()
  add_library(xmx SHARED libxmx.c)
endif()
target_link_libraries(xmx PRIVATE nr_vulkan)
if(MSVC)
  set_target_properties(xmx PROPERTIES C_STANDARD 11)   # _Static_assert
else()
  target_compile_options(xmx PRIVATE -O2)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(xmx PRIVATE ${CMAKE_DL_LIBS})
  endif()
endif()
nr_python_library(xmx SOURCE src/engine/libxmx.c PREFIX xmx_)

add_library(nr_runtime_c STATIC
  nr_safetensors.c nr_weights_c.c nr_net_c.c nr_image_c.c)
target_include_directories(nr_runtime_c PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(nr_runtime_c PUBLIC xmx)
if(MSVC)
  set_target_properties(nr_runtime_c PROPERTIES C_STANDARD 11)
else()
  # Exact deterministic math tables matching libnr_image (no FMA, no fast-math, no glibc 2.43 sqrtf).
  target_compile_options(nr_runtime_c PRIVATE
    -O2 -ffp-contract=off -fno-fast-math -fno-math-errno
    -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(nr_runtime_c PUBLIC m)
endif()
