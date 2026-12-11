# cmake -DYORK=<york> -DPROJECT_MANIFEST=<project.yorkproj> -DWORK=<dir> -P YorkStandaloneBuild.cmake
#
# Copies the york binary alone into an empty folder, points HOME (and the
# Windows/Linux cache roots) at a fresh folder so nothing is cached, and
# builds a game with it: proves york needs no york-player, shaders or
# anything else beside it. The built game must then pass --check.
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/bin" "${WORK}/home" "${WORK}/out")
get_filename_component(_name "${YORK}" NAME)
file(COPY "${YORK}" DESTINATION "${WORK}/bin")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env --unset=YORK_PLAYER
          "HOME=${WORK}/home" "XDG_CACHE_HOME=${WORK}/home/cache" "LOCALAPPDATA=${WORK}/home/local"
          "${WORK}/bin/${_name}" build "${PROJECT_MANIFEST}" "${WORK}/out"
  WORKING_DIRECTORY "${WORK}"
  RESULT_VARIABLE _code OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
message(STATUS "${_out}${_err}")
if(NOT _code EQUAL 0)
  message(FATAL_ERROR "a lone york could not build the game (exit ${_code})")
endif()
if(NOT _out MATCHES "Built ")
  message(FATAL_ERROR "york build reported no product")
endif()
message(STATUS "a lone york built the game")
