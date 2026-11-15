cmake_minimum_required(VERSION 3.19)
project(YorkLuauLsp LANGUAGES CXX)

include(FetchContent)

# luau-lsp brings its own pinned Luau revision. Keep this standalone build
# separate from the engine build so the two Luau versions never share targets.
FetchContent_Declare(luau_lsp
  GIT_REPOSITORY https://github.com/JohnnyMorganz/luau-lsp.git
  GIT_TAG 5f290c825ee73c710bc9101512787ae66931d3e2
  GIT_SUBMODULES luau
  GIT_SUBMODULES_RECURSE TRUE)
FetchContent_MakeAvailable(luau_lsp)

# Replace only the platform factory in a build-tree copy; the rest of the
# upstream server and its license remain unchanged. Fail on upstream drift.
set(platform_source "${luau_lsp_SOURCE_DIR}/src/platform/LSPPlatform.cpp")
file(READ "${platform_source}" platform_text)
set(factory_line "    if (config.types.roblox && config.platform.type == LSPPlatformConfig::Roblox)\n        return std::make_unique<RobloxPlatform>(fileResolver, workspaceFolder);\n\n    return std::make_unique<LSPPlatform>(fileResolver, workspaceFolder);")
string(FIND "${platform_text}" "${factory_line}" factory_pos)
if(factory_pos EQUAL -1)
  message(FATAL_ERROR "luau-lsp platform factory changed; update the York adapter")
endif()
string(REPLACE "${factory_line}"
  "    (void)config;\n    return makeYorkPlatform(fileResolver, workspaceFolder);"
  platform_text "${platform_text}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/YorkLSPPlatform.cpp"
  "#include \"YorkPlatform.hpp\"\n${platform_text}")
set_source_files_properties("${platform_source}" TARGET_DIRECTORY Luau.LanguageServer
  PROPERTIES HEADER_FILE_ONLY TRUE)
target_sources(Luau.LanguageServer PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/YorkLSPPlatform.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/YorkPlatform.cpp")
target_include_directories(Luau.LanguageServer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Keep the launcher's expected path stable across upstream build layouts.
set_target_properties(Luau.LanguageServer.CLI PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}")
