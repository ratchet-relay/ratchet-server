# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE sources "${SRC_DIR}/src/*.c" "${SRC_DIR}/include/*.h")
list(FILTER sources EXCLUDE REGEX "/src/core/mem\\.c$")
set(bad "")
foreach(f IN LISTS sources)
  file(STRINGS "${f}" hits REGEX "(^|[^_a-zA-Z0-9])(malloc|calloc|realloc|free|strdup)[ ]*\\(")
  if(hits)
    list(APPEND bad "${f}")
  endif()
endforeach()
if(bad)
  message(FATAL_ERROR "Raw allocation calls found. Use rr_alloc and rr_free. Files: ${bad}")
endif()
