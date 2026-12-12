# Shared CMake helper functions for dlss-nr-on-intel targets and tests.

# Every built artifact lands in work/, with gcc/clang warnings on; MSVC keeps default level.
function(nr_output target)
  set_target_properties(${target} PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${NR_WORK_DIR}/$<0:>"
    RUNTIME_OUTPUT_DIRECTORY "${NR_WORK_DIR}/$<0:>")
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()
endfunction()

# Shared libraries Python loads by name (work/lib<name>.so on Linux, work/lib<name>.dll on Windows).
# On MSVC, exports every non-static function matching PREFIX via a generated .def file.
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
        -P "${PROJECT_SOURCE_DIR}/cmake/msvc_exports.cmake"
      DEPENDS "${PROJECT_SOURCE_DIR}/${arg_SOURCE}" "${PROJECT_SOURCE_DIR}/cmake/msvc_exports.cmake"
      VERBATIM)
    target_sources(${target} PRIVATE "${def}")
  endif()
endfunction()

# Compile flags and include paths shared by the Vulkan layer, Windows overlay, and layer fixtures.
function(nr_layer_flags target)
  target_include_directories(${target} PRIVATE
    "${PROJECT_SOURCE_DIR}/third_party/imgui"
    "${PROJECT_SOURCE_DIR}/src/layer"
    "${PROJECT_SOURCE_DIR}/src/ipc"
    "${PROJECT_SOURCE_DIR}/src/overlay")
  if(MSVC)
    target_compile_options(${target} PRIVATE /utf-8 $<$<COMPILE_LANGUAGE:C>:/we4013>)
    target_compile_definitions(${target} PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:VK_NO_PROTOTYPES> $<$<COMPILE_LANGUAGE:CXX>:IMGUI_DEFINE_MATH_OPERATORS>)
  else()
    target_compile_options(${target} PRIVATE -O2 -DIMGUI_DEFINE_MATH_OPERATORS)
  endif()
endfunction()

# A C/C++ test fixture with asserts enabled (-UNDEBUG; MSVC C carries no NDEBUG).
function(nr_fixture target)
  add_executable(${target} ${ARGN})
  nr_output(${target})
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -O2 -UNDEBUG)
  endif()
endfunction()

# Fixtures that `#include "nr_layer.c"` directly carry the layer's symbols and support objects.
function(nr_layer_fixture target source)
  nr_fixture(${target} ${source} ${NR_LAYER_OBJECTS})
  nr_layer_flags(${target})
  target_link_libraries(${target} PRIVATE nr_vulkan)
  if(WIN32)
    target_link_libraries(${target} PRIVATE user32 gdi32)
  endif()
endfunction()

# Register a serial CTest check rooted at the repository top level.
function(nr_test name)
  add_test(NAME ${name} COMMAND ${ARGN})
  set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  if(WIN32)
    set_property(TEST ${name} APPEND PROPERTY ENVIRONMENT "PYTHONUTF8=1")
  endif()
endfunction()
