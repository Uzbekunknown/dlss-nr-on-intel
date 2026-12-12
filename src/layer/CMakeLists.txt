# Vulkan implicit layer (64-bit & 32-bit) and Windows vulkan-1.dll proxy.

function(nr_layer_target target name)
  add_library(${target} SHARED nr_layer.c ${NR_LAYER_OBJECTS})
  nr_layer_flags(${target})
  nr_output(${target})
  if(MSVC)
    target_sources(${target} PRIVATE nr_layer.def)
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

function(nr_proxy_target target name)
  add_library(${target} SHARED nr_vulkan_proxy.c nr_vulkan_proxy.def)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(${target} PRIVATE nr_vulkan_headers)
  set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME ${name})
  nr_output(${target})
endfunction()

if(NR_LAYER_ONLY)
  nr_layer_target(nr_layer nr_layer32)
  nr_proxy_target(nr_vulkan_proxy nr_vulkan_proxy32)
  return()
endif()

if(MSVC OR NR_BUILD_LAYER)
  nr_layer_target(nr_layer nr_layer)
endif()

if(MSVC)
  nr_proxy_target(nr_vulkan_proxy nr_vulkan_proxy)
  add_custom_target(nr_setup ALL
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
      -File "${PROJECT_SOURCE_DIR}/packaging/windows/build_wizard.ps1" -Root "${PROJECT_SOURCE_DIR}"
    VERBATIM)
endif()

if(NR_BUILD_LAYER AND NOT WIN32)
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
    add_library(nr_layer32 SHARED nr_layer.c ${NR_LAYER_SUPPORT})
    target_include_directories(nr_layer32 PRIVATE
      "${NR_VULKAN_INCLUDE}"
      "${PROJECT_SOURCE_DIR}/third_party/imgui"
      "${PROJECT_SOURCE_DIR}/src/layer"
      "${PROJECT_SOURCE_DIR}/src/ipc"
      "${PROJECT_SOURCE_DIR}/src/overlay")
    target_compile_options(nr_layer32 PRIVATE -O2 -m32 -DIMGUI_DEFINE_MATH_OPERATORS)
    target_link_options(nr_layer32 PRIVATE -m32)
    target_link_libraries(nr_layer32 PRIVATE vulkan)
    nr_output(nr_layer32)
  endif()
endif()
