cmake_minimum_required(VERSION 3.15)
project(YorkVisualEngine VERSION 0.1.0 LANGUAGES CXX)

file(GLOB_RECURSE VISUAL_SOURCE_FILES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx")

list(REMOVE_ITEM VISUAL_SOURCE_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/src/lab/matrix_lab.cxx")

add_library(YorkVisualEngine STATIC ${VISUAL_SOURCE_FILES})
add_library(York::VisualEngine ALIAS YorkVisualEngine)

target_include_directories(YorkVisualEngine
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_features(YorkVisualEngine PUBLIC cxx_std_20)
target_compile_definitions(YorkVisualEngine
  PUBLIC
    VK_NO_PROTOTYPES
    VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1
    VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0
    VULKAN_HPP_NO_CONSTRUCTORS
    GLFW_INCLUDE_VULKAN
    # Vulkan only: without this glfw3.h also pulls in <GL/gl.h>, an extra
    # development package on Linux that nothing here uses.
    GLFW_INCLUDE_NONE
    VK_ENABLE_BETA_EXTENSIONS
    # Windows: keep <windows.h> from defining min/max macros over std::min/max.
    $<$<PLATFORM_ID:Windows>:NOMINMAX>
  PRIVATE
    YORK_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(YorkVisualEngine
  PUBLIC
    Vulkan::Headers
    volk::volk
    shaderc::shaderc_combined
    glfw
    glm::glm
  PRIVATE
    fastgltf::fastgltf
    $<IF:$<TARGET_EXISTS:simdjson::simdjson>,simdjson::simdjson,fastgltf::simdjson>
    meshoptimizer
    york_draco
    york_stb_image)

if(APPLE)
  target_link_libraries(YorkVisualEngine PUBLIC
    "-framework Cocoa"
    "-framework QuartzCore"
    "-framework Foundation"
    "-framework IOKit")
endif()

add_executable(MatrixLab src/lab/matrix_lab.cxx)
target_link_libraries(MatrixLab PRIVATE glm::glm)

if(BUILD_TESTING)
  add_executable(GltfImporterTest tests/gltf_importer_test.cxx)
  target_link_libraries(GltfImporterTest PRIVATE YorkVisualEngine meshoptimizer york_draco)
  add_test(NAME GltfImporterTest
    COMMAND GltfImporterTest mesh "${CMAKE_CURRENT_SOURCE_DIR}/assets/triangle.gltf")
  add_test(NAME GltfCameraImporterTest
    COMMAND GltfImporterTest camera "${CMAKE_CURRENT_SOURCE_DIR}/assets/camera.gltf")
  add_test(NAME GltfTexturedImporterTest
    COMMAND GltfImporterTest textured "${CMAKE_CURRENT_SOURCE_DIR}/assets/textured.gltf")
  add_test(NAME GltfFeatureCompatibilityTest
    COMMAND GltfImporterTest features "${CMAKE_CURRENT_SOURCE_DIR}/assets/camera.gltf")

  add_executable(MeshLodTest tests/mesh_lod_test.cxx src/types/mesh_lod.cxx)
  target_include_directories(MeshLodTest PRIVATE include)
  target_link_libraries(MeshLodTest PRIVATE glm::glm meshoptimizer)
  add_test(NAME MeshLodTest COMMAND MeshLodTest)

  add_executable(ObjImporterTest tests/obj_importer_test.cxx)
  target_link_libraries(ObjImporterTest PRIVATE YorkVisualEngine)
  add_test(NAME ObjImporterTest
    COMMAND ObjImporterTest "${CMAKE_CURRENT_SOURCE_DIR}/assets/obj_importer_test.obj")

  # Needs a GPU; exits 77 (skipped) when there is no display or Vulkan driver.
  add_executable(ViewportTargetTest tests/viewport_target_test.cxx)
  target_link_libraries(ViewportTargetTest PRIVATE YorkVisualEngine)
  add_test(NAME ViewportTargetTest COMMAND ViewportTargetTest)
  set_tests_properties(ViewportTargetTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # The fluid renderer's liquid surface on a GPU; 77 (skipped) without one.
  add_executable(FluidRenderTest tests/fluid_render_test.cxx)
  target_link_libraries(FluidRenderTest PRIVATE YorkVisualEngine)
  add_test(NAME FluidRenderTest COMMAND FluidRenderTest)
  add_test(NAME FluidFilmShadowTest COMMAND ${CMAKE_COMMAND} -E env YORK_FILM_SHADOW_TEST=1 $<TARGET_FILE:FluidRenderTest>)
  set_tests_properties(FluidFilmShadowTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
  set_tests_properties(FluidRenderTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
  # Its anisotropy pre-pass (drop ellipsoids, GPU time) on a headless device.
  add_executable(FluidAnisotropyTest tests/fluid_anisotropy_test.cxx)
  target_link_libraries(FluidAnisotropyTest PRIVATE YorkVisualEngine)
  add_test(NAME FluidAnisotropyTest COMMAND FluidAnisotropyTest)
  set_tests_properties(FluidAnisotropyTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  add_executable(AtmosphereTest tests/atmosphere_test.cxx)
  target_link_libraries(AtmosphereTest PRIVATE YorkVisualEngine)
  add_test(NAME AtmosphereTest COMMAND AtmosphereTest)
  set_tests_properties(AtmosphereTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # Parts blur along their own motion; spot lights cast shadows.
  add_executable(MotionLampTest tests/motion_lamp_test.cxx)
  target_link_libraries(MotionLampTest PRIVATE YorkVisualEngine)
  add_test(NAME MotionLampTest COMMAND MotionLampTest)
  set_tests_properties(MotionLampTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  add_executable(SceneVisibilityTest tests/scene_visibility_test.cxx)
  target_link_libraries(SceneVisibilityTest PRIVATE YorkVisualEngine)
  add_test(NAME SceneVisibilityTest COMMAND SceneVisibilityTest)
  set_tests_properties(SceneVisibilityTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # YorkCompute on a headless device; 77 (skipped) without a Vulkan driver.
  add_executable(ComputeTest tests/compute_test.cxx)
  target_link_libraries(ComputeTest PRIVATE YorkVisualEngine)
  add_test(NAME ComputeTest COMMAND ComputeTest)
  set_tests_properties(ComputeTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # Stain atlases on a headless device; 77 (skipped) without a Vulkan driver.
  add_executable(StainAtlasTest tests/stain_atlas_test.cxx)
  target_link_libraries(StainAtlasTest PRIVATE YorkVisualEngine)
  add_test(NAME StainAtlasTest COMMAND StainAtlasTest)
  set_tests_properties(StainAtlasTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # The MLS-MPM liquid solver on a headless device; 77 (skipped) without one.
  add_executable(MpmTest tests/mpm_test.cxx)
  target_link_libraries(MpmTest PRIVATE YorkVisualEngine)
  add_test(NAME MpmTest COMMAND MpmTest)
  set_tests_properties(MpmTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  add_executable(SprayTest tests/spray_test.cxx)
  target_link_libraries(SprayTest PRIVATE YorkVisualEngine)
  add_test(NAME SprayTest COMMAND SprayTest)
  set_tests_properties(SprayTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  # The surface liquid layer (pools, films, flow) on a headless device.
  add_executable(SurfaceTest tests/surface_test.cxx)
  target_link_libraries(SurfaceTest PRIVATE YorkVisualEngine)
  add_test(NAME SurfaceTest COMMAND SurfaceTest)
  set_tests_properties(SurfaceTest PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)

  add_executable(ShaderCompileTest tests/shader_compile_test.cxx)
  target_link_libraries(ShaderCompileTest PRIVATE YorkVisualEngine)
  add_test(NAME ShaderCompileTest
    COMMAND ShaderCompileTest "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
