# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE users
  "${SRC_DIR}/src/*.c"
  "${SRC_DIR}/src/*.h"
  "${SRC_DIR}/include/*.h"
  "${SRC_DIR}/tests/*.c")
set(bad "")

foreach(f IN LISTS users)
  if(f MATCHES "/src/consensus/")
    continue()
  endif()

  file(STRINGS "${f}" hits REGEX "^#include [\"<]raft(_[a-z]+)?\\.h[\">]")

  if(hits)
    list(APPEND bad "${f}")
  endif()
endforeach()

if(bad)
  message(FATAL_ERROR "Only src/consensus may include the raft library headers. Files: ${bad}")
endif()
