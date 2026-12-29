# Native C inference daemon (`nr_daemon`) and Windows NumPy allocator (`libnr_alloc.dll`).

add_library(nr_daemon_core STATIC nr_daemon_core.c)
target_include_directories(nr_daemon_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${PROJECT_SOURCE_DIR}/src/ipc"
  "${PROJECT_SOURCE_DIR}/src/engine")
target_link_libraries(nr_daemon_core PUBLIC nr_runtime_c)
set_target_properties(nr_daemon_core PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(nr_daemon_core PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(nr_daemon nr_daemon.c)
target_include_directories(nr_daemon PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${PROJECT_SOURCE_DIR}/src/ipc"
  "${PROJECT_SOURCE_DIR}/src/engine")
target_link_libraries(nr_daemon PRIVATE nr_daemon_core nr_runtime_c xmx Threads::Threads)
add_dependencies(nr_daemon xmx shaders)
nr_output(nr_daemon)
set_target_properties(nr_daemon PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(nr_daemon PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(nr_daemon PRIVATE m)
  set_target_properties(nr_daemon PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN")
endif()

if(WIN32)
  add_library(nr_inproc SHARED nr_inproc.c)
  target_compile_definitions(nr_inproc PRIVATE NR_INPROC_EXPORTS)
  target_include_directories(nr_inproc PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src/ipc"
    "${PROJECT_SOURCE_DIR}/src/engine")
  target_link_libraries(nr_inproc PRIVATE nr_daemon_core nr_runtime_c xmx Threads::Threads)
  add_dependencies(nr_inproc xmx shaders)
  nr_output(nr_inproc)
  set_target_properties(nr_inproc PROPERTIES C_STANDARD 11)

  add_library(nr_alloc SHARED nr_alloc.c)
  if(NOT MSVC)
    target_compile_options(nr_alloc PRIVATE -O2)
  endif()
  nr_python_library(nr_alloc)   # exports declared via __declspec(dllexport)
endif()
