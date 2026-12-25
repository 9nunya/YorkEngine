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
  # Symbols for crash reports and profiles, in .pdb files that do not ship. /Z7
  # keeps them in the objects, which ccache can store; /OPT undoes what /DEBUG
  # does to the linker's defaults, so the program itself stays the same.
  add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:/Z7>")
  add_link_options("$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF;/INCREMENTAL:NO>")
  # On its own MSVC leaves GLM's small operators as calls, thousands per physics tick.
  add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/Ob3>")
  add_compile_definitions("$<$<CONFIG:Release>:GLM_FORCE_INLINE>")
  # getenv, fopen and friends are standard; do not warn about them.
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
  # Dependencies with an old cmake_minimum_required obey
  # CMAKE_MSVC_RUNTIME_LIBRARY too.
  set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # By default GCC fuses multiply and add wherever it can after inlining, so on
  # ARM the same source line rounds differently from one call site to the next.
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-ffp-contract=off>")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Packaged games and tools find bundled shared libraries beside themselves.
  set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
  if(YORK_BUNDLED_DEPS)
    # The compiler's own runtime may be newer than the player's machine has.
    add_link_options(-static-libstdc++ -static-libgcc)
  endif()
endif()
