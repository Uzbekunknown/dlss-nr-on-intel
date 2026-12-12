# In-game Dear ImGui settings overlay (Windows only).
# On Linux, nr_menu_layer.h provides no-op hooks so nr_layer builds pure C without ImGui/libstdc++.

set(NR_LAYER_SUPPORT
  "${PROJECT_SOURCE_DIR}/src/layer/nr_file.c"
  "${PROJECT_SOURCE_DIR}/src/layer/nr_focus.c"
  "${PROJECT_SOURCE_DIR}/src/layer/nr_layer_async.c")

if(WIN32)
  add_library(nr_menu_objects OBJECT
    nr_menu_layer.c nr_menu.c nr_menu_font.c
    nr_menu_strings.c nr_menu_strings_lookup.c nr_menu_bridge.c
    nr_raw_mouse.c nr_panel.c nr_menu_floor.c nr_input_guard.c
    ${NR_LAYER_SUPPORT}
    "${PROJECT_SOURCE_DIR}/third_party/imgui/imgui.cpp"
    "${PROJECT_SOURCE_DIR}/third_party/imgui/imgui_draw.cpp"
    "${PROJECT_SOURCE_DIR}/third_party/imgui/imgui_tables.cpp"
    "${PROJECT_SOURCE_DIR}/third_party/imgui/imgui_widgets.cpp"
    "${PROJECT_SOURCE_DIR}/third_party/imgui/imgui_impl_vulkan.cpp"
    nr_menu_ui.cpp nr_menu_ui_vk.cpp)
  target_link_libraries(nr_menu_objects PRIVATE nr_vulkan_headers)
  nr_layer_flags(nr_menu_objects)
  if(NOT MSVC)
    target_compile_options(nr_menu_objects PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()
  add_library(nr_menu STATIC $<TARGET_OBJECTS:nr_menu_objects>)
  set(NR_LAYER_OBJECTS $<TARGET_OBJECTS:nr_menu_objects> PARENT_SCOPE)
else()
  set(NR_LAYER_OBJECTS ${NR_LAYER_SUPPORT} PARENT_SCOPE)
endif()
set(NR_LAYER_SUPPORT ${NR_LAYER_SUPPORT} PARENT_SCOPE)
