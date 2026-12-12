# Root build definition for dlss-nr-on-intel (Linux & Windows).
# Makefile (Linux) and packaging/windows/build_win.bat (Windows) both drive this tree.
# `tests/checks/build_check.py` enforces shader, test, and compiler-flag invariants.
#
# Adapted from andyvand/dlss-nr-on-vulkan, commit
# 1519a7a9035a94bc40f2d45d52caafe5a2ad9800 (Apache-2.0; see NOTICE).
cmake_minimum_required(VERSION 3.21)

if(NOT DEFINED CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
# CXX is required for Dear ImGui and the Windows overlay panel backend.
project(dlss_nr_on_intel LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT WIN32)
  message(FATAL_ERROR "This source tree builds on Linux and on Windows.")
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "Use an out-of-source build: cmake -S . -B work/cmake")
endif()

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
  set(CMAKE_C_FLAGS_RELEASE "/O2")
  set(CMAKE_CXX_FLAGS_RELEASE "/O2 /DNDEBUG")
else()
  set(CMAKE_C_STANDARD 11)
  set(CMAKE_C_STANDARD_REQUIRED ON)
  set(CMAKE_C_EXTENSIONS ON)
endif()

option(NR_LAYER_ONLY "Only the layer and its Vulkan proxy, named ...32 (Windows' x86 build)" OFF)
if(NR_LAYER_ONLY AND NOT MSVC)
  message(FATAL_ERROR "NR_LAYER_ONLY is Windows' 32-bit build, with MSVC's x86 tools.")
endif()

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
# Fixed CPU floor for release portability (never -march=native; verified by build_check.py).
set(NR_IMAGE_ARCH "-march=x86-64-v3" CACHE STRING "the host passes' CPU floor (gcc and clang)")

# All runtime artifacts land in work/ so launchers and Python bindings find them uniformly.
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

include(cmake/helpers.cmake)

add_subdirectory(src/overlay)
add_subdirectory(src/layer)
if(NR_LAYER_ONLY)
  message(STATUS "Windows x86 build: nr_layer32.dll and nr_vulkan_proxy32.dll into ${NR_WORK_DIR}")
  return()
endif()

include(cmake/shaders.cmake)
add_subdirectory(src/engine)
add_subdirectory(src/daemon)
add_subdirectory(src/cli)
add_subdirectory(src/ref)

if(NOT NR_BUILD_TESTS)
  message(STATUS "${CMAKE_SYSTEM_NAME}/XMX build; artifacts: ${NR_WORK_DIR}; no tests")
  return()
endif()

enable_testing()
add_subdirectory(tests)
message(STATUS "${CMAKE_SYSTEM_NAME}/XMX build; artifacts: ${NR_WORK_DIR}; layer harness: ${NR_BUILD_LAYER}")
