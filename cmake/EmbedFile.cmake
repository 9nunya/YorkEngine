# york_embed_file(<target> <file> <namespace> <symbol>)
#
# Compiles <file>'s bytes into <target> as
#   namespace <namespace> { extern const unsigned char <symbol>[]; extern const std::size_t <symbol>Size; }
# The array is generated at configure time and regenerated whenever the file
# changes (it is a configure dependency), so editing the file and building is
# enough. Meant for small text resources (Luau modules); the array form avoids
# MSVC's string-literal length limits.
function(york_embed_file target file namespace symbol)
  get_filename_component(_name "${file}" NAME)
  set(_out "${CMAKE_CURRENT_BINARY_DIR}/embedded/${symbol}.cxx")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
  file(READ "${file}" _hex HEX)
  string(LENGTH "${_hex}" _hex_length)
  math(EXPR _size "${_hex_length} / 2")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
  # Break the initializer into lines of 32 bytes so the file stays readable to tools.
  string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){32})" "\\1\n    " _bytes "${_bytes}")
  set(_content "// Generated from ${_name} by cmake/EmbedFile.cmake. Do not edit.\n#include <cstddef>\n\nnamespace ${namespace} {\n    extern const unsigned char ${symbol}[];\n    extern const std::size_t ${symbol}Size;\n    const unsigned char ${symbol}[] = {\n    ${_bytes}0x00};\n    const std::size_t ${symbol}Size = ${_size};\n}\n")
  # Only touch the output when the bytes change, so an unrelated reconfigure
  # does not rebuild it.
  file(WRITE "${_out}.tmp" "${_content}")
  configure_file("${_out}.tmp" "${_out}" COPYONLY)
  target_sources(${target} PRIVATE "${_out}")
endfunction()
