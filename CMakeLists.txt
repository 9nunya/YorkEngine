# proj header

cmake_minimum_required(VERSION 3.15)

set(CMAKE_EXPORT_COMPILE_COMMANDS 1)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(YorkEngine
  VERSION 0.0.2
  LANGUAGES CXX)

# dep setup

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Release packages must run on machines other than the one that built them:
# nothing is taken from Homebrew, apt or a Vulkan SDK, and every library is
# built here for the target (its architectures, its oldest macOS) and linked
# statically. Slower to build; the `dist` preset turns it on.
option(YORK_BUNDLED_DEPS "Build every dependency from source, ignoring installed ones" OFF)
if(YORK_BUNDLED_DEPS)
  foreach(package glfw3 glm simdjson simdutf)
    set(CMAKE_DISABLE_FIND_PACKAGE_${package} ON)
  endforeach()
endif()

include(Platform)
include(Dependencies)

# GLFW and GLM: the machine's own packages when present (Homebrew, apt,
# vcpkg), otherwise built from source, so a fresh checkout configures on
# macOS, Windows and Linux without installing either first. The fetched GLFW
# is static, so a built game does not need a glfw DLL / .so beside it.
find_package(glfw3 3.3 QUIET)
if(NOT glfw3_FOUND)
  message(STATUS "YorkEngine: building GLFW 3.4 from source")
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
  set(GLFW_LIBRARY_TYPE STATIC CACHE STRING "" FORCE)
  FetchContent_Declare(york_glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG 3.4
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(york_glfw)
endif()

find_package(glm QUIET)
if(NOT glm_FOUND)
  message(STATUS "YorkEngine: fetching GLM 1.0.1")
  set(GLM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLM_BUILD_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(york_glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG 1.0.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(york_glm)
endif()

set(FASTGLTF_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(FASTGLTF_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(FASTGLTF_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(york_fastgltf
  GIT_REPOSITORY https://github.com/spnda/fastgltf.git
  GIT_TAG v1.0.0
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_fastgltf)

set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_GLTFPACK OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(MESHOPT_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(york_meshoptimizer
  GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
  GIT_TAG v0.25
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_meshoptimizer)

set(DRACO_TESTS OFF CACHE BOOL "" FORCE)
set(DRACO_INSTALL OFF CACHE BOOL "" FORCE)
set(DRACO_TRANSCODER_SUPPORTED OFF CACHE BOOL "" FORCE)
set(DRACO_GLTF_BITSTREAM ON CACHE BOOL "" FORCE)
FetchContent_Declare(york_draco
  GIT_REPOSITORY https://github.com/google/draco.git
  GIT_TAG 1.5.7
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_draco)
add_library(york_draco INTERFACE)
target_include_directories(york_draco INTERFACE
  "${york_draco_SOURCE_DIR}/src"
  "${CMAKE_BINARY_DIR}")
target_link_libraries(york_draco INTERFACE draco::draco)

if(NOT YORK_BUNDLED_DEPS)
  find_path(YORK_STB_INCLUDE_DIR
    NAMES stb_image.h
    HINTS
      "$ENV{VCPKG_ROOT}/installed/$ENV{VCPKG_TARGET_TRIPLET}/include"
      /opt/homebrew/include
      /usr/local/include
      /usr/include)
endif()

if(NOT YORK_STB_INCLUDE_DIR)
  FetchContent_Declare(york_stb_image_source
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 9600522de53973336fa033a289858a4354cbb04c)
  FetchContent_MakeAvailable(york_stb_image_source)
  set(YORK_STB_INCLUDE_DIR "${york_stb_image_source_SOURCE_DIR}")
endif()

add_library(york_stb_image INTERFACE)
target_include_directories(york_stb_image INTERFACE "${YORK_STB_INCLUDE_DIR}")

# Audio backend and decoders (wav, flac, mp3, ogg vorbis). miniaudio is one
# header plus extras/stb_vorbis.c; SOURCE_SUBDIR names a directory without a
# CMakeLists.txt so only the sources are fetched. The engine compiles the
# implementation once, in engine/src/audio/miniaudio_impl.cxx.
FetchContent_Declare(york_miniaudio
  GIT_REPOSITORY https://github.com/mackron/miniaudio.git
  GIT_TAG 0.11.26
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR york_sources_only)
FetchContent_MakeAvailable(york_miniaudio)
add_library(york_miniaudio INTERFACE)
target_include_directories(york_miniaudio INTERFACE "${york_miniaudio_SOURCE_DIR}")

# Configures only what the packaged game needs (engine + york-player). The
# editor uses it for a separate Release build of the player runtime.
option(YORK_PLAYER_ONLY "Build only the engine and the york-player runtime" OFF)

if(NOT YORK_PLAYER_ONLY)
# Dear ImGui (docking branch). Upstream ships no CMake project, so york-ui
# compiles the sources it needs straight out of the fetched tree.
FetchContent_Declare(york_imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.92.9b-docking
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_imgui)

# Transform gizmos for the editor viewport (D1). Upstream tags are years
# old, so a reviewed commit is pinned instead. Its own CMake project expects
# a separate ImGui target, so only the sources are fetched (SOURCE_SUBDIR
# names a directory without a CMakeLists.txt) and york-ui compiles them.
FetchContent_Declare(york_imguizmo
  GIT_REPOSITORY https://github.com/CedricGuillemet/ImGuizmo.git
  GIT_TAG 105e4fde45e4e74aae8973d98750820ef7aca7e2
  SOURCE_SUBDIR src)
FetchContent_MakeAvailable(york_imguizmo)

# Luau editor widget (D1). This fork tags releases against the matching
# Dear ImGui version.
FetchContent_Declare(york_imgui_text_edit
  GIT_REPOSITORY https://github.com/goossens/ImGuiColorTextEdit.git
  GIT_TAG v1.92.9
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_imgui_text_edit)

# Native open/save/folder dialogs for the editor (macOS NSOpenPanel,
# Windows IFileDialog, Linux xdg-desktop-portal).
set(NFD_PORTAL ON CACHE BOOL "" FORCE)
set(NFD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(NFD_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(york_nfd
  GIT_REPOSITORY https://github.com/btzy/nativefiledialog-extended.git
  GIT_TAG v1.4.1
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_nfd)
endif()

include(CTest)

add_subdirectory(visual)
add_subdirectory(engine)
add_subdirectory(game)
if(NOT YORK_PLAYER_ONLY)
  add_subdirectory(york-ui)
  add_subdirectory(editor)
endif()
