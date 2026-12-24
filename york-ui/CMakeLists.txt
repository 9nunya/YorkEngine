cmake_minimum_required(VERSION 3.15)
project(YorkUI VERSION 0.1.0 LANGUAGES CXX)

# Reusable UI runtime (D2): Dear ImGui, its
# GLFW + Vulkan backends, theme tokens and docking. No Engine, no projects;
# the editor and any other tool sit on top of it.
set(YORK_IMGUI_DIR "${york_imgui_SOURCE_DIR}")
set(YORK_IMGUIZMO_DIR "${york_imguizmo_SOURCE_DIR}/src")
set(YORK_TEXT_EDIT_DIR "${york_imgui_text_edit_SOURCE_DIR}")

add_library(YorkUI STATIC
  src/ui_context.cxx
  src/theme.cxx
  src/widgets.cxx
  src/luau_language.cxx
  "${YORK_IMGUIZMO_DIR}/ImGuizmo.cpp"
  "${YORK_TEXT_EDIT_DIR}/TextEditor.cpp"
  "${YORK_IMGUI_DIR}/imgui.cpp"
  "${YORK_IMGUI_DIR}/imgui_draw.cpp"
  "${YORK_IMGUI_DIR}/imgui_tables.cpp"
  "${YORK_IMGUI_DIR}/imgui_widgets.cpp"
  "${YORK_IMGUI_DIR}/backends/imgui_impl_glfw.cpp"
  "${YORK_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp")
add_library(York::UI ALIAS YorkUI)

target_include_directories(YorkUI
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "${YORK_IMGUI_DIR}"
    "${YORK_IMGUI_DIR}/backends"
    "${YORK_IMGUIZMO_DIR}"
    "${YORK_TEXT_EDIT_DIR}")
target_compile_features(YorkUI PUBLIC cxx_std_20)
target_compile_definitions(YorkUI
  PUBLIC
    # The program carries no Vulkan prototypes (volk); the backend loads its
    # functions through ImGui_ImplVulkan_LoadFunctions instead.
    IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(YorkUI PUBLIC York::VisualEngine)

if(BUILD_TESTING)
  # Needs a GPU; exits 77 (skipped) when there is no display or Vulkan driver.
  add_executable(UiContextTest tests/ui_context_test.cxx)
  target_link_libraries(UiContextTest PRIVATE YorkUI)
  add_test(NAME UiContextTest COMMAND UiContextTest)
  set_tests_properties(UiContextTest PROPERTIES LABELS gpu)
  set_tests_properties(UiContextTest PROPERTIES SKIP_RETURN_CODE 77)
endif()
