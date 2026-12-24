cmake_minimum_required(VERSION 3.15)
project(YorkGame VERSION 0.1.0 LANGUAGES CXX)

# The runtime every built game ships. Built in Release for packaging (see
# editor/CMakeLists.txt); it finds its project inside the app bundle.
add_executable(york-player src/player.cxx)
target_compile_features(york-player PRIVATE cxx_std_20)
target_link_libraries(york-player PRIVATE York::Engine)

if(APPLE AND YORK_BUNDLED_DEPS)
  # `york build` signs games itself, on any platform, by replacing this
  # signature; the spare room is for the game's longer one.
  add_custom_command(TARGET york-player POST_BUILD
    COMMAND codesign --force --sign - --signature-size 16384 --identifier york-player "$<TARGET_FILE:york-player>"
    VERBATIM)
endif()

if(YORK_PLAYER_ONLY)
  return()
endif()

# The project `game` runs: the one in development where it exists, else the
# sample every checkout has.
set(YORK_GAME_PROJECT ragdollshit)
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/projects/${YORK_GAME_PROJECT}/project.yorkproj")
  set(YORK_GAME_PROJECT physics_playground)
endif()

add_executable(game src/main.cxx)
target_compile_features(game PRIVATE cxx_std_20)
target_link_libraries(game PRIVATE York::Engine)
target_compile_definitions(game PRIVATE
  YORK_DEFAULT_PROJECT="${CMAKE_SOURCE_DIR}/game/projects/${YORK_GAME_PROJECT}/project.yorkproj")

# The player is a thin host: the project builder stages the authored Luau and
# manifest beside the executable, and the same directory is what a packaged
# build would ship. This keeps the CMake build free of per-project rules.
add_dependencies(game york)

add_custom_target(GameAssetsAlwaysRun)
add_dependencies(game GameAssetsAlwaysRun)

# Only Ninja and Makefile generators write compile_commands.json (Visual
# Studio and Xcode do not), so the copy exists only where the file does.
if(CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
  add_custom_command(
    TARGET game
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
    COMMENT "Copying compile_commands.json to the source tree"
    VERBATIM)
endif()

add_custom_command(
  TARGET game
  POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_directory
          "${CMAKE_SOURCE_DIR}/visual/shaders"
          "$<TARGET_FILE_DIR:game>/shaders"
  COMMENT "Copying visual shaders beside the game executable"
  VERBATIM)

add_custom_command(
  TARGET game
  POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_directory
          "${CMAKE_SOURCE_DIR}/visual/assets"
          "$<TARGET_FILE_DIR:game>/assets"
  COMMENT "Copying visual assets beside the game executable"
  VERBATIM)

add_custom_command(
  TARGET game
  POST_BUILD
  COMMAND "$<TARGET_FILE:york>" build
          "${CMAKE_SOURCE_DIR}/game/projects/${YORK_GAME_PROJECT}/project.yorkproj"
          "$<TARGET_FILE_DIR:game>/projects/${YORK_GAME_PROJECT}"
  COMMENT "Staging the ${YORK_GAME_PROJECT} project beside the game executable"
  VERBATIM)

add_custom_target(run-game
  COMMAND "$<TARGET_FILE:game>"
  DEPENDS game
  COMMENT "Running ${YORK_GAME_PROJECT}"
  USES_TERMINAL)

if(APPLE)
  find_library(YORK_VULKAN_LOADER_LIBRARY
    NAMES vulkan vulkan.1 vulkan.1.4
    HINTS /opt/homebrew/lib /usr/local/lib)
  if(YORK_VULKAN_LOADER_LIBRARY)
    get_filename_component(YORK_VULKAN_LOADER_DIR
      "${YORK_VULKAN_LOADER_LIBRARY}" DIRECTORY)
    set_property(TARGET game APPEND PROPERTY BUILD_RPATH "${YORK_VULKAN_LOADER_DIR}")
    message(STATUS "YorkGame: Vulkan loader in ${YORK_VULKAN_LOADER_DIR}")
  endif()
endif()
