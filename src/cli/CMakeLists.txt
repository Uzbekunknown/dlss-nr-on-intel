# Shipped GPU hardware probe (`coopmat_probe` / `nr_gpu_probe.exe`).

add_executable(coopmat_probe coopmat_probe.c)
target_link_libraries(coopmat_probe PRIVATE nr_vulkan)
if(MSVC)
  set_target_properties(coopmat_probe PROPERTIES C_STANDARD 11)
  target_compile_options(coopmat_probe PRIVATE /utf-8)
else()
  target_compile_options(coopmat_probe PRIVATE -O2)
endif()
nr_output(coopmat_probe)
