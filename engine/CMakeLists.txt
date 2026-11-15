cmake_minimum_required(VERSION 3.15)
project(YorkEngineLayer VERSION 0.1.0 LANGUAGES CXX)

# Keep the VM and compiler version in sync; bytecode is an engine build artifact.
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(york_luau
  GIT_REPOSITORY https://github.com/luau-lang/luau.git
  GIT_TAG 0.746
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_luau)

file(GLOB_RECURSE ENGINE_SOURCE_FILES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx")

add_library(YorkEngineLayer STATIC ${ENGINE_SOURCE_FILES})
add_library(York::Engine ALIAS YorkEngineLayer)

target_include_directories(YorkEngineLayer
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_features(YorkEngineLayer PUBLIC cxx_std_20)
target_compile_definitions(YorkEngineLayer PUBLIC GLM_ENABLE_EXPERIMENTAL)
option(YORK_PHYSICS_SIMD "Enable available SIMD physics kernels" ON)
if(YORK_PHYSICS_SIMD)
  target_compile_definitions(YorkEngineLayer PRIVATE YORK_PHYSICS_SIMD)
endif()
find_package(Threads REQUIRED)
# fastgltf already supplies simdjson, either as a system target or its bundled target.
if(TARGET simdjson::simdjson)
  set(YORK_SIMDJSON_TARGET simdjson::simdjson)
else()
  set(YORK_SIMDJSON_TARGET fastgltf::simdjson)
endif()
target_link_libraries(YorkEngineLayer PUBLIC York::VisualEngine PRIVATE Threads::Threads Luau.VM Luau.Compiler ${YORK_SIMDJSON_TARGET})

if(BUILD_TESTING)
  add_executable(PhysicsTest tests/physics_test.cxx)
  target_link_libraries(PhysicsTest PRIVATE YorkEngineLayer)
  add_test(NAME PhysicsTest COMMAND PhysicsTest)
  add_executable(ConstraintTest tests/constraint_test.cxx)
  target_link_libraries(ConstraintTest PRIVATE YorkEngineLayer)
  add_test(NAME ConstraintTest COMMAND ConstraintTest)
  add_executable(LuauRuntimeTest tests/luau_runtime_test.cxx)
  target_link_libraries(LuauRuntimeTest PRIVATE YorkEngineLayer)
  add_test(NAME LuauRuntimeTest COMMAND LuauRuntimeTest)
  add_executable(ProjectTest tests/project_test.cxx)
  target_link_libraries(ProjectTest PRIVATE YorkEngineLayer)
  target_compile_definitions(ProjectTest PRIVATE
    YORK_PLAYGROUND_PROJECT="${CMAKE_SOURCE_DIR}/game/projects/physics_playground/project.yorkproj"
    YORK_TEST_IMAGE="${CMAKE_SOURCE_DIR}/visual/assets/checker.png")
  add_test(NAME ProjectTest COMMAND ProjectTest)
  add_executable(LuauDefinitionsTest tests/luau_definitions_test.cxx)
  target_link_libraries(LuauDefinitionsTest PRIVATE Luau.Analysis)
  target_compile_features(LuauDefinitionsTest PRIVATE cxx_std_20)
  target_compile_definitions(LuauDefinitionsTest PRIVATE YORK_LUAU_DEFINITIONS="${CMAKE_CURRENT_SOURCE_DIR}/types/YorkEngine.d.luau")
  add_test(NAME LuauDefinitionsTest COMMAND LuauDefinitionsTest)
  add_executable(RagdollTest tests/ragdoll_test.cxx)
  target_link_libraries(RagdollTest PRIVATE YorkEngineLayer)
  target_compile_definitions(RagdollTest PRIVATE
    YORK_RAGDOLL_PROJECT="${CMAKE_SOURCE_DIR}/game/projects/ragdollshit/project.yorkproj")
  add_test(NAME RagdollTest COMMAND RagdollTest)
  add_executable(PhysicsBenchmark tests/physics_benchmark.cxx)
  target_link_libraries(PhysicsBenchmark PRIVATE YorkEngineLayer)
endif()
