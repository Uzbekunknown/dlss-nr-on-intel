# Core Vulkan cooperative-matrix GPU inference engine (`libxmx` + C runtime library).

add_library(xmx SHARED libxmx.c)
target_link_libraries(xmx PRIVATE nr_vulkan)
if(MSVC)
  set_target_properties(xmx PROPERTIES C_STANDARD 11)   # _Static_assert
else()
  target_compile_options(xmx PRIVATE -O2)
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
