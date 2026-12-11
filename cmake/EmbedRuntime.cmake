# york_embed_runtime(<target> <bundle>)
#
# Builds <bundle> (a GamePack made by york-bundle) into <target>'s own image
# and compiles editor/embed/embedded_runtime.cxx into it, which hands the
# bytes to york::editor::RuntimeBundle at startup:
#   macOS    a Mach-O section (-sectcreate __DATA __york_runtime): part of the
#            signed image, unlike data appended after it
#   Windows  an RCDATA resource named YORK_RUNTIME
#   Linux    .incbin into .rodata between two symbols
# The target relinks whenever the bundle changes.
function(york_embed_runtime target bundle)
  set(_source "${CMAKE_SOURCE_DIR}/editor/embed/embedded_runtime.cxx")
  target_sources(${target} PRIVATE "${_source}")
  if(APPLE)
    target_link_options(${target} PRIVATE "LINKER:-sectcreate,__DATA,__york_runtime,${bundle}")
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${bundle}")
  elseif(WIN32)
    set(_rc "${CMAKE_CURRENT_BINARY_DIR}/${target}_runtime.rc")
    file(TO_CMAKE_PATH "${bundle}" _bundle_path)
    file(WRITE "${_rc}.tmp" "YORK_RUNTIME RCDATA \"${_bundle_path}\"\n")
    configure_file("${_rc}.tmp" "${_rc}" COPYONLY)
    target_sources(${target} PRIVATE "${_rc}")
    set_source_files_properties("${_rc}" PROPERTIES OBJECT_DEPENDS "${bundle}")
  else()
    target_compile_definitions(${target} PRIVATE YORK_RUNTIME_BUNDLE_PATH="${bundle}")
    set_source_files_properties("${_source}" PROPERTIES OBJECT_DEPENDS "${bundle}")
  endif()
endfunction()
