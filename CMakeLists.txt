# proj header

cmake_minimum_required(VERSION 3.15)

set(CMAKE_EXPORT_COMPILE_COMMANDS 1)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(YorkEngine
  VERSION 0.0.1
  LANGUAGES CXX)

# dep setup

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Dependencies)

find_package(glfw3 REQUIRED)
find_package(glm REQUIRED)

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

find_path(YORK_STB_INCLUDE_DIR
  NAMES stb_image.h
  HINTS
    "$ENV{VCPKG_ROOT}/installed/$ENV{VCPKG_TARGET_TRIPLET}/include"
    /opt/homebrew/include
    /usr/local/include
    /usr/include)

if(NOT YORK_STB_INCLUDE_DIR)
  FetchContent_Declare(york_stb_image_source
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 9600522de53973336fa033a289858a4354cbb04c)
  FetchContent_MakeAvailable(york_stb_image_source)
  set(YORK_STB_INCLUDE_DIR "${york_stb_image_source_SOURCE_DIR}")
endif()

add_library(york_stb_image INTERFACE)
target_include_directories(york_stb_image INTERFACE "${YORK_STB_INCLUDE_DIR}")

include(CTest)

add_subdirectory(visual)
add_subdirectory(engine)
add_subdirectory(game)
add_subdirectory(editor)
