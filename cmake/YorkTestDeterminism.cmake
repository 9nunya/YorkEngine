# cmake -DYORK_TEST=<york-test> -DPROJECT_DIR=<dir> -DFILTER=<name> -P YorkTestDeterminism.cmake
#
# Runs one Luau test three times (asap, asap, realtime) and requires the
# "landing x y z" line it prints to be identical: the simulation is
# bit-reproducible run to run, and the speed setting changes only how long
# the run takes, never what the game computes.
set(_landings)
foreach(_speed asap asap realtime)
  execute_process(
    COMMAND "${YORK_TEST}" "${PROJECT_DIR}" "${FILTER}" --speed ${_speed} --verbose
    RESULT_VARIABLE _code OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _code EQUAL 0)
    message(FATAL_ERROR "york-test (${_speed}) failed with ${_code}:\n${_out}\n${_err}")
  endif()
  string(REGEX MATCH "landing [-0-9.]+ [-0-9.]+ [-0-9.]+" _landing "${_out}")
  if(NOT _landing)
    message(FATAL_ERROR "no landing line in the ${_speed} run:\n${_out}")
  endif()
  message(STATUS "${_speed}: ${_landing}")
  list(APPEND _landings "${_landing}")
endforeach()
list(REMOVE_DUPLICATES _landings)
list(LENGTH _landings _distinct)
if(NOT _distinct EQUAL 1)
  message(FATAL_ERROR "the runs disagree: ${_landings}")
endif()
message(STATUS "all runs identical")
