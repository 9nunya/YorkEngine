# cmake -DBUILD=<build tree> -DPLATFORM=<os-arch> -DOUT=<folder> -P package.cmake
#
# Writes the two files a release has for each platform:
#   york-<version>-<platform>         york, york-editor and the Luau definitions
#                                     (.zip on Windows, .tar.gz elsewhere, which keeps the executable bit)
#   york-player-<version>-<platform>.ypak  the runtime `york build` wraps games in
cmake_minimum_required(VERSION 3.25)
foreach(variable BUILD PLATFORM OUT)
  if(NOT ${variable})
    message(FATAL_ERROR "package.cmake: -D${variable}= is missing")
  endif()
endforeach()
get_filename_component(BUILD "${BUILD}" ABSOLUTE)
get_filename_component(OUT "${OUT}" ABSOLUTE)

load_cache("${BUILD}" READ_WITH_PREFIX york_ CMAKE_PROJECT_VERSION)
set(version "${york_CMAKE_PROJECT_VERSION}")
if(NOT version)
  message(FATAL_ERROR "no project version in ${BUILD}/CMakeCache.txt")
endif()

set(suffix "")
set(format gnutar)
set(extension tar.gz)
set(compression COMPRESSION GZip)
if(PLATFORM MATCHES "^windows")
  set(suffix .exe)
  set(format zip)
  set(extension zip)
  set(compression "")
endif()

function(archive name)
  file(ARCHIVE_CREATE OUTPUT "${OUT}/${name}.${extension}" PATHS "${name}"
       FORMAT ${format} ${compression} WORKING_DIRECTORY "${stage}")
  message(STATUS "${OUT}/${name}.${extension}")
endfunction()

# A package must run on a machine with none of the build's libraries: fail if
# a program needs a shared library its operating system does not come with.
function(check_portable program)
  if(PLATFORM MATCHES "^macos")
    execute_process(COMMAND otool -L "${program}" OUTPUT_VARIABLE needed COMMAND_ERROR_IS_FATAL ANY)
    string(REGEX MATCHALL "\n[ \t]+[^ \n]+" needed "${needed}")
    set(allowed "^(/usr/lib/|/System/)")
  elseif(PLATFORM MATCHES "^linux")
    execute_process(COMMAND readelf -d "${program}" OUTPUT_VARIABLE needed COMMAND_ERROR_IS_FATAL ANY)
    # An unmatched [ would keep CMake from splitting the list.
    string(REPLACE "[" "<" needed "${needed}")
    string(REGEX MATCHALL "Shared library: <[^]]+" needed "${needed}")
    list(TRANSFORM needed REPLACE "^Shared library: <" "")
    # The editor's file dialogs use D-Bus and Wayland, which every desktop
    # with a Vulkan driver has.
    set(allowed "^(ld-linux.*|lib(c|m|dl|rt|pthread|dbus-1|wayland-client))\\.so")
  else()
    execute_process(COMMAND dumpbin /nologo /dependents "${program}" OUTPUT_VARIABLE needed COMMAND_ERROR_IS_FATAL ANY)
    string(REGEX MATCHALL "\n +[^ \n]+\\.[dD][lL][lL]" needed "${needed}")
    # What the Visual C++ redistributable or a package manager would add.
    set(forbidden "^(vcruntime|msvcp|concrt|vcomp|glfw|shaderc)")
  endif()
  if(NOT needed)
    message(FATAL_ERROR "could not read what ${program} links")
  endif()
  foreach(library IN LISTS needed)
    string(STRIP "${library}" library)
    string(TOLOWER "${library}" lower)
    if((DEFINED allowed AND NOT library MATCHES "${allowed}") OR (DEFINED forbidden AND lower MATCHES "${forbidden}"))
      message(FATAL_ERROR "${program} needs ${library}, which other machines do not have")
    endif()
  endforeach()
endfunction()

# The licenses of what is linked in or carried along, one folder a library.
function(licenses destination)
  file(GLOB sources "${BUILD}/_deps/*-src")
  foreach(source IN LISTS sources)
    get_filename_component(library "${source}" NAME)
    string(REGEX REPLACE "^york_|-src$" "" library "${library}")
    file(GLOB texts "${source}/LICENSE*" "${source}/LICENCE*" "${source}/COPYING*" "${source}/copying*"
         "${source}/lib/LICENSE*")
    if(NOT texts)
      message(FATAL_ERROR "no license found in ${source}")
    endif()
    file(COPY ${texts} DESTINATION "${destination}/licenses/${library}")
  endforeach()
  # shaderc links these in from its own third_party folder.
  foreach(library glslang spirv-tools spirv-headers abseil_cpp)
    file(GLOB texts "${BUILD}/_deps/shaderc-src/third_party/${library}/LICENSE*")
    if(texts)
      file(COPY ${texts} DESTINATION "${destination}/licenses/${library}")
    endif()
  endforeach()
  # fastgltf downloads these two as bare sources, without their license.
  foreach(library simdjson simdutf)
    file(COPY "${CMAKE_CURRENT_LIST_DIR}/licenses/${library}.txt" DESTINATION "${destination}/licenses/${library}")
  endforeach()
  file(COPY "${CMAKE_CURRENT_LIST_DIR}/../../editor/fonts/OFL.txt" DESTINATION "${destination}/licenses/ibm-plex")
endfunction()

set(stage "${BUILD}/package")
file(REMOVE_RECURSE "${stage}")
file(MAKE_DIRECTORY "${OUT}")

set(tools "york-${version}-${PLATFORM}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD}" --prefix "${stage}/${tools}" --component York
  COMMAND_ERROR_IS_FATAL ANY)
check_portable("${stage}/${tools}/bin/york${suffix}")
check_portable("${stage}/${tools}/bin/york-editor${suffix}")
licenses("${stage}/${tools}")
archive("${tools}")

set(player "york-player-${version}-${PLATFORM}")
file(COPY "${BUILD}/game/york-player${suffix}" DESTINATION "${stage}/${player}")
if(PLATFORM MATCHES "^macos")
  file(COPY "${BUILD}/_deps/york_moltenvk-src/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib"
       DESTINATION "${stage}/${player}/vulkan")
endif()
check_portable("${stage}/${player}/york-player${suffix}")
licenses("${stage}/${player}")
# The same as one pack, which is what `york build --target` downloads.
string(REPLACE "macos-universal" "macos" target "${PLATFORM}")
set(entries "york-player${suffix}=${stage}/${player}/york-player${suffix}" "licenses/=${stage}/${player}/licenses")
if(PLATFORM MATCHES "^macos")
  list(APPEND entries "vulkan/libMoltenVK.dylib=${stage}/${player}/vulkan/libMoltenVK.dylib")
endif()
execute_process(COMMAND "${BUILD}/editor/york-bundle${suffix}" "${OUT}/york-player-${version}-${target}.ypak" ${entries}
                COMMAND_ERROR_IS_FATAL ANY)
