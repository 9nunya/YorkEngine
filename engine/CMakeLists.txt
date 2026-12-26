cmake_minimum_required(VERSION 3.15)
project(YorkEngineLayer VERSION 0.1.0 LANGUAGES C CXX)

# Keep the VM and compiler version in sync; bytecode is an engine build artifact.
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(york_luau
  GIT_REPOSITORY https://github.com/luau-lang/luau.git
  GIT_TAG 0.746
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(york_luau)

# Network crypto and compression: both are a couple of C files, built here
# directly (SOURCE_SUBDIR points at nothing, so their own build systems are
# not run). Monocypher: X25519 key exchange + XChaCha20-Poly1305 + BLAKE2b.
FetchContent_Declare(york_monocypher
  GIT_REPOSITORY https://github.com/LoupVaillant/Monocypher.git
  GIT_TAG 4.0.3
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR york_no_cmake)
FetchContent_MakeAvailable(york_monocypher)
FetchContent_Declare(york_lz4
  GIT_REPOSITORY https://github.com/lz4/lz4.git
  GIT_TAG v1.10.0
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR york_no_cmake)
FetchContent_MakeAvailable(york_lz4)
add_library(york_netlibs STATIC
  "${york_monocypher_SOURCE_DIR}/src/monocypher.c"
  "${york_lz4_SOURCE_DIR}/lib/lz4.c")
target_include_directories(york_netlibs PUBLIC
  "${york_monocypher_SOURCE_DIR}/src" "${york_lz4_SOURCE_DIR}/lib")
set_target_properties(york_netlibs PROPERTIES POSITION_INDEPENDENT_CODE ON)

file(GLOB_RECURSE ENGINE_SOURCE_FILES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx")

add_library(YorkEngineLayer STATIC ${ENGINE_SOURCE_FILES})
# Dev fallback for finding the downloaded PBR assets (tools/fetch_assets.py).
target_compile_definitions(YorkEngineLayer PRIVATE YORK_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets")
add_library(York::Engine ALIAS YorkEngineLayer)

# The york/test Luau module the test runner provides (engine/testing).
include(EmbedFile)
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/testing/york_test.luau"
                york::engine::testing::detail kYorkTestModule)

# Built-in plants are embedded so standalone players use the same assets.
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/meadow-grass.glb"
                york::engine::vegetation kMeadowGrass)
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/bermuda-grass.glb"
                york::engine::vegetation kBermudaGrass)
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/celandine.glb"
                york::engine::vegetation kCelandine)

york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/birch.glb"
                york::engine::vegetation kBirch)
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/small-tree.glb"
                york::engine::vegetation kSmallTree)
york_embed_file(YorkEngineLayer "${CMAKE_CURRENT_SOURCE_DIR}/assets/vegetation/tree-colliders.json"
                york::engine::vegetation kTreeColliders)

# `york-test <project.yorkproj> ...`: the Luau test runner on its own (the
# `york test` command runs the same code). Built in player-only trees too.
add_executable(york-test tools/york_test_main.cxx)
target_link_libraries(york-test PRIVATE YorkEngineLayer)
target_compile_features(york-test PRIVATE cxx_std_20)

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
target_link_libraries(YorkEngineLayer PUBLIC York::VisualEngine PRIVATE Threads::Threads Luau.VM Luau.Compiler Luau.CodeGen ${YORK_SIMDJSON_TARGET} york_miniaudio ${CMAKE_DL_LIBS} york_stb_image york_netlibs)
if(WIN32)
  # Sockets (udp_socket) and the OS random source (crypto) live in these.
  target_link_libraries(YorkEngineLayer PUBLIC ws2_32 bcrypt iphlpapi)
endif()

if(BUILD_TESTING)
  add_executable(ReplicationTest tests/replication_test.cxx)
  target_link_libraries(ReplicationTest PRIVATE YorkEngineLayer)
  add_test(NAME ReplicationTest COMMAND ReplicationTest)
  add_executable(NetLuauTest tests/net_luau_test.cxx)
  target_link_libraries(NetLuauTest PRIVATE YorkEngineLayer)
  add_test(NAME NetLuauTest COMMAND NetLuauTest)
  add_executable(NetJoinTest tests/net_join_test.cxx)
  target_link_libraries(NetJoinTest PRIVATE YorkEngineLayer)
  foreach(clients 1 2 4)
    add_test(NAME NetJoin1h${clients}c COMMAND NetJoinTest ${clients})
    # `gpu`: draws, and fails rather than skips without a Vulkan driver.
    set_tests_properties(NetJoin1h${clients}c PROPERTIES LABELS gpu)
  endforeach()
  add_executable(ShellUiTest tests/shell_ui_test.cxx)
  target_link_libraries(ShellUiTest PRIVATE YorkEngineLayer)
  add_test(NAME ShellUiTest COMMAND ShellUiTest)
  add_executable(NetTest tests/net_test.cxx)
  target_link_libraries(NetTest PRIVATE YorkEngineLayer)
  add_test(NAME NetTest COMMAND NetTest)
  add_executable(PhysicsTest tests/physics_test.cxx)
  target_link_libraries(PhysicsTest PRIVATE YorkEngineLayer)
  add_test(NAME PhysicsTest COMMAND PhysicsTest)
  add_executable(PhysicsParityTest tests/physics_parity_test.cxx)
  target_include_directories(PhysicsParityTest PRIVATE tests)
  target_link_libraries(PhysicsParityTest PRIVATE YorkEngineLayer)
  add_test(NAME PhysicsParityTest COMMAND PhysicsParityTest)

  add_executable(MusclesTest tests/muscles_test.cxx)
  target_link_libraries(MusclesTest PRIVATE YorkEngineLayer)
  add_test(NAME MusclesTest COMMAND MusclesTest)
  add_executable(ParticleTest tests/particle_test.cxx)
  target_link_libraries(ParticleTest PRIVATE YorkEngineLayer)
  add_test(NAME ParticleTest COMMAND ParticleTest)
  add_executable(ConstraintTest tests/constraint_test.cxx)
  target_link_libraries(ConstraintTest PRIVATE YorkEngineLayer)
  add_test(NAME ConstraintTest COMMAND ConstraintTest)
  add_executable(FluidTest tests/fluid_test.cxx)
  target_link_libraries(FluidTest PRIVATE YorkEngineLayer)
  add_test(NAME FluidTest COMMAND FluidTest)
  set_tests_properties(FluidTest PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(WaterTest tests/water_test.cxx)
  target_link_libraries(WaterTest PRIVATE YorkEngineLayer)
  add_test(NAME WaterTest COMMAND WaterTest)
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
  # Authoring helper: terrain heights and scene validation (see the file header).
  add_executable(SceneProbe tests/scene_probe.cxx)
  target_link_libraries(SceneProbe PRIVATE YorkEngineLayer)
  add_executable(PbrMaterialTest tests/pbr_material_test.cxx)
  target_link_libraries(PbrMaterialTest PRIVATE YorkEngineLayer)
  add_test(NAME PbrMaterialTest COMMAND PbrMaterialTest)
  add_executable(RagdollTest tests/ragdoll_test.cxx)
  target_link_libraries(RagdollTest PRIVATE YorkEngineLayer)
  target_compile_definitions(RagdollTest PRIVATE
    YORK_RAGDOLL_PROJECT="${CMAKE_SOURCE_DIR}/game/projects/ragdollshit/project.yorkproj")
  # Drives a game project that is not part of the engine repository.
  if(EXISTS "${CMAKE_SOURCE_DIR}/game/projects/ragdollshit/project.yorkproj")
    add_test(NAME RagdollTest COMMAND RagdollTest)
  endif()
  add_executable(LuauDebuggerTest tests/luau_debugger_test.cxx)
  target_link_libraries(LuauDebuggerTest PRIVATE YorkEngineLayer)
  add_test(NAME LuauDebuggerTest COMMAND LuauDebuggerTest)
  add_executable(GamePackTest tests/game_pack_test.cxx)
  target_link_libraries(GamePackTest PRIVATE YorkEngineLayer)
  add_test(NAME GamePackTest COMMAND GamePackTest)
  add_executable(SceneDocumentTest tests/scene_document_test.cxx)
  target_link_libraries(SceneDocumentTest PRIVATE YorkEngineLayer)
  add_test(NAME SceneDocumentTest COMMAND SceneDocumentTest)
  add_executable(RunContextTest tests/run_context_test.cxx)
  target_link_libraries(RunContextTest PRIVATE YorkEngineLayer)
  add_test(NAME RunContextTest COMMAND RunContextTest)
  add_executable(HeadlessEngineTest tests/headless_engine_test.cxx)
  target_link_libraries(HeadlessEngineTest PRIVATE YorkEngineLayer)
  add_test(NAME HeadlessEngineTest COMMAND HeadlessEngineTest)
  # The Luau test framework, end to end: the sample project's suite (every
  # scenario), the failure fixture (every way a test can fail is reported),
  # and bit-identical physics across runs and speeds.
  add_test(NAME YorkTestFramework
           COMMAND york-test "${CMAKE_SOURCE_DIR}/game/projects/york_tests"
                   --out "${CMAKE_CURRENT_BINARY_DIR}/york-test-out"
                   --junit "${CMAKE_CURRENT_BINARY_DIR}/york-test-out/junit.xml")
  add_test(NAME YorkTestFrameworkFailures
           COMMAND york-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/york_test_failures"
                   --out "${CMAKE_CURRENT_BINARY_DIR}/york-test-failures-out")
  set_tests_properties(YorkTestFrameworkFailures PROPERTIES
    PASS_REGULAR_EXPRESSION "9 tests: 0 passed, 9 failed, 0 skipped")
  add_test(NAME YorkTestDeterminism
           COMMAND ${CMAKE_COMMAND} -DYORK_TEST=$<TARGET_FILE:york-test>
                   "-DPROJECT_DIR=${CMAKE_SOURCE_DIR}/game/projects/york_tests"
                   "-DFILTER=lands the same way"
                   -P "${CMAKE_SOURCE_DIR}/cmake/YorkTestDeterminism.cmake")
  add_executable(CameraCaptureTest tests/camera_capture_test.cxx)
  target_link_libraries(CameraCaptureTest PRIVATE YorkEngineLayer)
  add_test(NAME CameraCaptureTest COMMAND CameraCaptureTest)
  set_tests_properties(YorkTestFramework YorkTestDeterminism CameraCaptureTest PROPERTIES LABELS gpu)
  add_executable(AudioTest tests/audio_test.cxx)
  target_link_libraries(AudioTest PRIVATE YorkEngineLayer)
  target_compile_definitions(AudioTest PRIVATE
    YORK_AUDIO_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/audio")
  add_test(NAME AudioTest COMMAND AudioTest)
  add_executable(AnimationTest tests/animation_test.cxx)
  target_link_libraries(AnimationTest PRIVATE YorkEngineLayer)
  target_compile_definitions(AnimationTest PRIVATE
    YORK_ANIMATION_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/animation")
  add_test(NAME AnimationTest COMMAND AnimationTest)
  add_executable(ModelTest tests/model_test.cxx)
  target_link_libraries(ModelTest PRIVATE YorkEngineLayer)
  add_test(NAME ModelTest COMMAND ModelTest)
  add_executable(EnvironmentTest tests/environment_test.cxx)
  target_link_libraries(EnvironmentTest PRIVATE YorkEngineLayer)
  add_test(NAME EnvironmentTest COMMAND EnvironmentTest)
  add_executable(LandscapeTest tests/landscape_test.cxx)
  target_link_libraries(LandscapeTest PRIVATE YorkEngineLayer)
  target_compile_definitions(LandscapeTest PRIVATE
    YORK_REALISM_ASSETS="${CMAKE_SOURCE_DIR}/game/projects/realism/assets/source")
  # Uses the realism project's models, which are not in the engine repository.
  if(EXISTS "${CMAKE_SOURCE_DIR}/game/projects/realism/assets/source")
    add_test(NAME LandscapeTest COMMAND LandscapeTest)
    set_tests_properties(LandscapeTest PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  add_executable(UiLuauTest tests/ui_luau_test.cxx)
  target_link_libraries(UiLuauTest PRIVATE YorkEngineLayer)
  add_test(NAME UiLuauTest COMMAND UiLuauTest)
  add_executable(PhysicsBenchmark tests/physics_benchmark.cxx)
  target_include_directories(PhysicsBenchmark PRIVATE tests)
  target_link_libraries(PhysicsBenchmark PRIVATE YorkEngineLayer)
endif()
