cmake_minimum_required(VERSION 3.15)
project(YorkEditor VERSION 0.1.0 LANGUAGES CXX)

# The editor is a host, not a second engine. It borrows Engine's World,
# simulation, renderer, and Luau runtime so authored and played state cannot
# diverge. Future viewport/panel UI belongs in this package.
add_executable(york-editor
  src/main.cxx
  src/editor_host.cxx)

target_compile_features(york-editor PRIVATE cxx_std_20)
target_include_directories(york-editor PRIVATE include)
target_link_libraries(york-editor PRIVATE York::Engine)
