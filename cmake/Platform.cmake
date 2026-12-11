# Compiler and platform settings shared by every target in the tree.
#
# The code is standard C++20 and builds with Apple Clang (macOS), MSVC or
# clang-cl (Windows) and GCC or Clang (Linux). What differs per toolchain
# lives here, not scattered through target files.

if(MSVC)
  # Sources and string literals are UTF-8 (UI text, glyphs such as the
  # middle dot); without /utf-8 MSVC reads them in the system code page.
  # /bigobj: the scripting bridges and Vulkan-Hpp instantiate more sections
  # than the default object format allows. /Zc:__cplusplus reports the real
  # language level to headers that check it.
  add_compile_options(
    "$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>"
    "$<$<COMPILE_LANGUAGE:CXX>:/bigobj>"
    "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
  # getenv, fopen and friends are standard; do not warn about them.
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Packaged games and tools find bundled shared libraries beside themselves.
  set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
endif()
