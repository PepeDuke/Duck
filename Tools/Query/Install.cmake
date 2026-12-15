# Copies a built duckq to a folder on PATH:
#   cmake -DCONFIG=Release -DFROM=<duckq> -DTO=<folder>/<duckq> -P Install.cmake
# Windows can't overwrite a running program, and a `duckq serve` may run from
# there for hours, but it can be renamed. The old one is deleted by a later
# install, once it has ended; until then newer duckqs do without that server.
if(NOT CONFIG STREQUAL "Release")
  return()
endif()
execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files ${FROM} ${TO} RESULT_VARIABLE different OUTPUT_QUIET ERROR_QUIET)
file(GLOB replaced "${TO}.old-*")
foreach(old IN LISTS replaced)
  execute_process(COMMAND ${CMAKE_COMMAND} -E rm -f ${old} OUTPUT_QUIET ERROR_QUIET)
endforeach()
if(NOT different)
  return()
endif()
if(EXISTS ${TO})
  string(TIMESTAMP now "%Y%m%d%H%M%S")
  file(RENAME ${TO} "${TO}.old-${now}")
  execute_process(COMMAND ${CMAKE_COMMAND} -E rm -f "${TO}.old-${now}" OUTPUT_QUIET ERROR_QUIET)
endif()
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${FROM} ${TO} RESULT_VARIABLE failed)
if(failed)
  message(FATAL_ERROR "could not copy duckq to ${TO}")
endif()
