# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE internals "${SRC_DIR}/src/*_internal.h")
file(GLOB_RECURSE users
  "${SRC_DIR}/src/*.c"
  "${SRC_DIR}/src/*.h"
  "${SRC_DIR}/include/*.h"
  "${SRC_DIR}/tests/*.c")
set(bad "")

foreach(header IN LISTS internals)
  get_filename_component(name "${header}" NAME)
  get_filename_component(home "${header}" DIRECTORY)

  foreach(f IN LISTS users)
    get_filename_component(dir "${f}" DIRECTORY)

    if(dir STREQUAL home)
      continue()
    endif()

    file(STRINGS "${f}" hits REGEX "^#include \"([a-z_/]*/)?${name}\"")

    if(hits)
      list(APPEND bad "${f} includes the private header ${name}")
    endif()
  endforeach()
endforeach()

if(bad)
  string(REPLACE ";" "\n  " report "${bad}")
  message(FATAL_ERROR "Private header use outside its module:\n  ${report}")
endif()
