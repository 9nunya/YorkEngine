cmake_minimum_required(VERSION 3.15)
project(YorkEditor VERSION 0.1.0 LANGUAGES CXX)

# The editor is a host, not a second engine. It borrows Engine's World,
# simulation, renderer, and Luau runtime so authored and played state cannot
# diverge. Everything but main() lives in a library so tests can drive it.
file(GLOB_RECURSE EDITOR_SOURCE_FILES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx")
list(REMOVE_ITEM EDITOR_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cxx")

add_library(YorkEditorCore STATIC ${EDITOR_SOURCE_FILES})
target_compile_features(YorkEditorCore PUBLIC cxx_std_20)
target_include_directories(YorkEditorCore PUBLIC include)
# fastgltf supplies simdjson either as a system target or its bundled one.
if(TARGET simdjson::simdjson)
  set(YORK_EDITOR_SIMDJSON simdjson::simdjson)
else()
  set(YORK_EDITOR_SIMDJSON fastgltf::simdjson)
endif()
# Luau.Analysis is the same Luau revision the engine VM runs, so the script
# editor's diagnostics and completion match runtime behaviour exactly.
target_link_libraries(YorkEditorCore
  PUBLIC York::Engine York::UI
  PRIVATE ${YORK_EDITOR_SIMDJSON} Luau.Analysis Luau.Compiler nfd)
set(YORK_LUAU_DEFINITIONS_FILE "${CMAKE_SOURCE_DIR}/engine/types/YorkEngine.d.luau")
target_compile_definitions(YorkEditorCore PRIVATE
  YORK_DEV_LUAU_DEFINITIONS="${YORK_LUAU_DEFINITIONS_FILE}")

# D10 typefaces, shipped in the repository: IBM Plex Sans (UI) and Plex
# Mono (code and data surfaces), SIL Open Font License (fonts/OFL.txt).
set(YORK_FONT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fonts")
target_compile_definitions(YorkEditorCore PRIVATE YORK_DEV_FONT_DIR="${YORK_FONT_DIR}")

# ---- Release player runtime ---------------------------------------------
# Built games always ship a Release york-player, whatever this build is.
# In a non-Release build a second, player-only Release configure produces
# it; dependency sources are shared, never fetched twice, and the two
# builds keep separate binary trees.
get_property(YORK_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT YORK_MULTI_CONFIG AND CMAKE_BUILD_TYPE STREQUAL "Release")
  set(YORK_PLAYER_RUNTIME "$<TARGET_FILE:york-player>")
  set(YORK_PLAYER_DEPENDENCY york-player)
  set(YORK_PLAYER_RUNTIME_DIR "$<TARGET_FILE_DIR:york-player>")
else()
  # Debug editors (and every multi-config generator, e.g. Visual Studio)
  # ship a Release player built by a nested configure of this same tree.
  include(ExternalProject)
  set(YORK_PLAYER_SOURCE_ARGS "")
  foreach(dependency volk york_fastgltf york_meshoptimizer york_draco york_stb_image_source york_luau
                     york_miniaudio york_glfw york_glm vulkan_hpp shaderc york_monocypher york_lz4)
    FetchContent_GetProperties(${dependency})
    if(${dependency}_POPULATED)
      string(TOUPPER "${dependency}" upper)
      list(APPEND YORK_PLAYER_SOURCE_ARGS "-DFETCHCONTENT_SOURCE_DIR_${upper}=${${dependency}_SOURCE_DIR}")
    endif()
  endforeach()
  # The nested build must find the same packages (vcpkg, CMAKE_PREFIX_PATH).
  foreach(variable CMAKE_C_COMPILER CMAKE_TOOLCHAIN_FILE VCPKG_TARGET_TRIPLET CMAKE_PREFIX_PATH CMAKE_OSX_ARCHITECTURES
                   CMAKE_MSVC_RUNTIME_LIBRARY)
    if(DEFINED ${variable} AND NOT "${${variable}}" STREQUAL "")
      string(REPLACE ";" "$<SEMICOLON>" value "${${variable}}")
      list(APPEND YORK_PLAYER_SOURCE_ARGS "-D${variable}=${value}")
    endif()
  endforeach()
  set(YORK_PLAYER_BINARY_DIR "${CMAKE_BINARY_DIR}/player-release")
  set(YORK_PLAYER_RUNTIME "${YORK_PLAYER_BINARY_DIR}/game/york-player${CMAKE_EXECUTABLE_SUFFIX}")
  ExternalProject_Add(york_player_release
    SOURCE_DIR "${CMAKE_SOURCE_DIR}"
    BINARY_DIR "${YORK_PLAYER_BINARY_DIR}"
    CMAKE_ARGS
      -DCMAKE_BUILD_TYPE=Release
      -DYORK_PLAYER_ONLY=ON
      -DBUILD_TESTING=OFF
      -DFETCHCONTENT_FULLY_DISCONNECTED=ON
      "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      # One fixed folder for the player whatever the generator: multi-config
      # generators would otherwise put it under a per-configuration folder.
      "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${CMAKE_BINARY_DIR}/player-release/game"
      "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE=${CMAKE_BINARY_DIR}/player-release/game"
      ${YORK_PLAYER_SOURCE_ARGS}
    BUILD_COMMAND "${CMAKE_COMMAND}" --build "${YORK_PLAYER_BINARY_DIR}" --target york-player --config Release
    INSTALL_COMMAND ""
    # Declared so the runtime bundle below can depend on the file itself.
    BUILD_BYPRODUCTS "${YORK_PLAYER_RUNTIME}"
    BUILD_ALWAYS ON
    USES_TERMINAL_BUILD ON)
  set(YORK_PLAYER_DEPENDENCY york_player_release)
  get_filename_component(YORK_PLAYER_RUNTIME_DIR "${YORK_PLAYER_RUNTIME}" DIRECTORY)
endif()
set(YORK_SHADER_DIR "${CMAKE_SOURCE_DIR}/visual/shaders")
target_compile_definitions(YorkEditorCore PRIVATE YORK_DEV_SHADER_DIR="${YORK_SHADER_DIR}"
  YORK_VERSION="${CMAKE_PROJECT_VERSION}"
  YORK_RELEASES_URL="https://github.com/9nunya/YorkEngine/releases/download")
# Shaders are not sources of any target, so without this the editor would
# not relink when one changes and its post-build copy (which the packer
# prefers over the source tree) would keep stale shaders. The build-time
# glob also makes adding a shader relink the editor.
file(GLOB YORK_SHADER_FILES CONFIGURE_DEPENDS
  "${YORK_SHADER_DIR}/*.vert" "${YORK_SHADER_DIR}/*.frag" "${YORK_SHADER_DIR}/*.glsl"
  "${YORK_SHADER_DIR}/compute/*.comp" "${YORK_SHADER_DIR}/compute/*.glsl"
  "${YORK_SHADER_DIR}/stain/*.vert" "${YORK_SHADER_DIR}/stain/*.frag" "${YORK_SHADER_DIR}/stain/*.comp"
  "${YORK_SHADER_DIR}/stain/*.glsl"
  "${YORK_SHADER_DIR}/mpm/*.comp" "${YORK_SHADER_DIR}/mpm/*.glsl")

# ---- Embedded runtime ------------------------------------------------------
# york and york-editor carry the Release player, the engine shaders, the
# editor fonts and the Luau definitions inside themselves (one GamePack built
# by york-bundle, embedded by cmake/EmbedRuntime.cmake), so a lone `york` on
# PATH can still build games. Files beside the binary, when present, still win.
add_executable(york-bundle tools/york_bundle.cxx)
target_link_libraries(york-bundle PRIVATE York::Engine)
target_compile_features(york-bundle PRIVATE cxx_std_20)
file(GLOB YORK_FONT_FILES CONFIGURE_DEPENDS "${YORK_FONT_DIR}/*")
set(YORK_RUNTIME_BUNDLE "${CMAKE_BINARY_DIR}/york-runtime.ypak")
set(YORK_RUNTIME_ENTRIES
  "york-player${CMAKE_EXECUTABLE_SUFFIX}=${YORK_PLAYER_RUNTIME}"
  "shaders/=${YORK_SHADER_DIR}"
  "fonts/=${YORK_FONT_DIR}"
  "YorkEngine.d.luau=${YORK_LUAU_DEFINITIONS_FILE}")
if(YORK_MOLTENVK_LIBRARY)
  list(APPEND YORK_RUNTIME_ENTRIES "vulkan/libMoltenVK.dylib=${YORK_MOLTENVK_LIBRARY}")
endif()
if(WIN32)
  # DLLs a dynamically linked player needs (vcpkg dynamic triplets).
  list(APPEND YORK_RUNTIME_ENTRIES "*.dll=${YORK_PLAYER_RUNTIME_DIR}")
endif()
add_custom_command(OUTPUT "${YORK_RUNTIME_BUNDLE}"
  COMMAND york-bundle "${YORK_RUNTIME_BUNDLE}" ${YORK_RUNTIME_ENTRIES}
  DEPENDS york-bundle "${YORK_PLAYER_RUNTIME}" ${YORK_SHADER_FILES} ${YORK_FONT_FILES} "${YORK_LUAU_DEFINITIONS_FILE}"
  COMMENT "Bundling the york-player runtime"
  VERBATIM)
add_custom_target(york_runtime_bundle DEPENDS "${YORK_RUNTIME_BUNDLE}")
add_dependencies(york_runtime_bundle ${YORK_PLAYER_DEPENDENCY})
include(EmbedRuntime)

add_executable(york-editor src/main.cxx)
york_embed_runtime(york-editor "${YORK_RUNTIME_BUNDLE}")
add_dependencies(york-editor york_runtime_bundle)
add_dependencies(york-editor ${YORK_PLAYER_DEPENDENCY})
target_link_libraries(york-editor PRIVATE YorkEditorCore)
set_property(TARGET york-editor APPEND PROPERTY LINK_DEPENDS ${YORK_SHADER_FILES})
# A copy beside the binary keeps the editor working outside the checkout.
add_custom_command(TARGET york-editor POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different
          "${YORK_LUAU_DEFINITIONS_FILE}" "$<TARGET_FILE_DIR:york-editor>/YorkEngine.d.luau"
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${YORK_FONT_DIR}" "$<TARGET_FILE_DIR:york-editor>/fonts"
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${YORK_SHADER_DIR}" "$<TARGET_FILE_DIR:york-editor>/shaders"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${YORK_PLAYER_RUNTIME}"
          "$<TARGET_FILE_DIR:york-editor>/york-player${CMAKE_EXECUTABLE_SUFFIX}")
if(YORK_MOLTENVK_LIBRARY)
  # Beside the player, as in a release: the MoltenVK its games ship with.
  add_custom_command(TARGET york-editor POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:york-editor>/vulkan"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${YORK_MOLTENVK_LIBRARY}"
            "$<TARGET_FILE_DIR:york-editor>/vulkan/libMoltenVK.dylib")
endif()

# The york CLI lives with the editor (D5). It never opens a window, but it
# links the editor core so `york build` packs a real standalone game through
# the same GameBuilder the editor's Build uses (no source in the output). It
# carries york-player and the shaders inside itself (see Embedded runtime).
add_executable(york cli/york.cxx)
target_compile_features(york PRIVATE cxx_std_20)
york_embed_runtime(york "${YORK_RUNTIME_BUNDLE}")
add_dependencies(york york_runtime_bundle)
target_link_libraries(york PRIVATE YorkEditorCore)
# `york editor` launches the york-editor built beside it.
add_dependencies(york york-editor)

if(BUILD_TESTING)
  add_executable(LuauLanguageServiceTest tests/luau_language_service_test.cxx)
  target_link_libraries(LuauLanguageServiceTest PRIVATE YorkEditorCore)
  add_test(NAME LuauLanguageServiceTest COMMAND LuauLanguageServiceTest)
  add_executable(DocumentationTest tests/documentation_test.cxx)
  target_link_libraries(DocumentationTest PRIVATE YorkEditorCore)
  add_test(NAME DocumentationTest COMMAND DocumentationTest)
  # The whole editor on a hidden window; exits 77 (skipped) without a display.
  add_executable(EditorSmokeTest tests/editor_smoke_test.cxx)
  add_dependencies(EditorSmokeTest york-editor)
  target_link_libraries(EditorSmokeTest PRIVATE YorkEditorCore)
  target_compile_definitions(EditorSmokeTest PRIVATE YORK_TEST_ASSETS="${CMAKE_SOURCE_DIR}/visual/assets")
  # `york` copied alone into an empty folder, with an empty user cache, still
  # builds a working game from the runtime it carries inside itself.
  add_test(NAME YorkStandaloneBuild
           COMMAND ${CMAKE_COMMAND} -DYORK=$<TARGET_FILE:york>
                   "-DPROJECT_MANIFEST=${CMAKE_SOURCE_DIR}/game/projects/york_tests/project.yorkproj"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/standalone-build"
                   -P "${CMAKE_SOURCE_DIR}/cmake/YorkStandaloneBuild.cmake")
  set_tests_properties(YorkStandaloneBuild PROPERTIES TIMEOUT 600)
  add_test(NAME EditorSmokeTest COMMAND EditorSmokeTest)
  set_tests_properties(EditorSmokeTest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 LABELS gpu)
endif()

# ---- Install -----------------------------------------------------------------
# `cmake --install <build> --prefix <dir>` puts york and york-editor in
# <dir>/bin. Each carries the player, shaders, fonts and definitions inside
# itself, so nothing else is installed beside them. See install.sh / install.ps1.
include(GNUInstallDirs)
install(TARGETS york york-editor RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT York)
# For editors and language servers outside YorkEditor.
install(FILES "${YORK_LUAU_DEFINITIONS_FILE}" DESTINATION "${CMAKE_INSTALL_DATADIR}/york" COMPONENT York)
