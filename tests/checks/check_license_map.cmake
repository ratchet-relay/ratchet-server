# SPDX-License-Identifier: AGPL-3.0-only

# Every source file names its license in its first lines (LICENSING.md). Everything compiled into
# rr_client is Apache-2.0, so is the rr_protobuf extension, and an Apache-2.0 file includes only
# Apache-2.0 files.
cmake_minimum_required(VERSION 3.20)

set(apache_modules core platform crypto format client)

file(GLOB_RECURSE sources
  "${SRC_DIR}/src/*.c" "${SRC_DIR}/src/*.h" "${SRC_DIR}/src/*.py" "${SRC_DIR}/src/*.cmake"
  "${SRC_DIR}/src/*CMakeLists.txt"
  "${SRC_DIR}/include/*.h"
  "${SRC_DIR}/tests/*.c" "${SRC_DIR}/tests/*.h" "${SRC_DIR}/tests/*.cmake"
  "${SRC_DIR}/tests/*CMakeLists.txt"
  "${SRC_DIR}/tools/*.sh" "${SRC_DIR}/tools/*.in" "${SRC_DIR}/tools/*.cmake"
  "${SRC_DIR}/tools/*CMakeLists.txt"
  "${SRC_DIR}/cmake/*.cmake" "${SRC_DIR}/cmake/*.in"
  "${SRC_DIR}/man/*.1" "${SRC_DIR}/man/*.8" "${SRC_DIR}/man/CMakeLists.txt")
list(APPEND sources "${SRC_DIR}/CMakeLists.txt")
set(bad "")

function(license_of path out)
  file(STRINGS "${path}" head LIMIT_COUNT 3 REGEX "SPDX-License-Identifier: ")
  set(found "")

  if(head MATCHES "SPDX-License-Identifier: (Apache-2\\.0|AGPL-3\\.0-only)")
    set(found "${CMAKE_MATCH_1}")
  endif()

  set(${out} "${found}" PARENT_SCOPE)
endfunction()

foreach(f IN LISTS sources)
  license_of("${f}" lic)

  if(lic STREQUAL "")
    list(APPEND bad "${f}: no SPDX-License-Identifier of Apache-2.0 or AGPL-3.0-only")
  endif()
endforeach()

foreach(m IN LISTS apache_modules)
  file(GLOB_RECURSE files "${SRC_DIR}/src/${m}/*" "${SRC_DIR}/include/ratchet/${m}/*")

  foreach(f IN LISTS files)
    if(f MATCHES "\\.(c|h)$" OR f MATCHES "CMakeLists\\.txt$")
      license_of("${f}" lic)

      if(NOT lic STREQUAL "Apache-2.0")
        list(APPEND bad "${f}: module ${m} goes into rr_client, so it must be Apache-2.0")
      endif()
    endif()
  endforeach()
endforeach()

# The bash option parser is pasted into ratchetize, an Apache-2.0 file.
license_of("${SRC_DIR}/tools/cli_common.sh" lic)

if(NOT lic STREQUAL "Apache-2.0")
  list(APPEND bad "tools/cli_common.sh: it is pasted into ratchetize, so it must be Apache-2.0")
endif()

file(GLOB_RECURSE files "${SRC_DIR}/src/extension/rr_protobuf/*")

foreach(f IN LISTS files)
  if(NOT f MATCHES "\\.(c|h|py)$" AND NOT f MATCHES "CMakeLists\\.txt$")
    continue()
  endif()

  license_of("${f}" lic)

  if(NOT lic STREQUAL "Apache-2.0")
    list(APPEND bad "${f}: the rr_protobuf extension must be Apache-2.0")
  endif()
endforeach()

file(READ "${SRC_DIR}/src/client/CMakeLists.txt" client_cmake)
string(REGEX MATCH "add_library\\(rr_client SHARED([^)]*)\\)" lib "${client_cmake}")
string(REGEX MATCHALL "[A-Za-z0-9_./]+\\.c" client_sources "${CMAKE_MATCH_1}")

if(NOT client_sources)
  list(APPEND bad "src/client/CMakeLists.txt: the rr_client source list was not found")
endif()

foreach(rel IN LISTS client_sources)
  get_filename_component(f "${SRC_DIR}/src/client/${rel}" ABSOLUTE)
  license_of("${f}" lic)

  if(NOT lic STREQUAL "Apache-2.0")
    list(APPEND bad "${f}: compiled into rr_client, so it must be Apache-2.0")
  endif()
endforeach()

foreach(f IN LISTS sources)
  if(NOT f MATCHES "\\.(c|h)$")
    continue()
  endif()

  license_of("${f}" lic)

  if(NOT lic STREQUAL "Apache-2.0")
    continue()
  endif()

  get_filename_component(dir "${f}" DIRECTORY)
  file(STRINGS "${f}" includes REGEX "^#include \"[^\"]+\"")

  foreach(line IN LISTS includes)
    string(REGEX REPLACE "^#include \"([^\"]+)\".*" "\\1" name "${line}")

    if(name MATCHES "^ratchet/")
      set(target "${SRC_DIR}/include/${name}")
    else()
      set(target "${dir}/${name}")
    endif()

    if(NOT EXISTS "${target}")
      continue()
    endif()

    license_of("${target}" tlic)

    if(NOT tlic STREQUAL "Apache-2.0")
      list(APPEND bad "${f}: an Apache-2.0 file includes ${name}, which is not Apache-2.0")
    endif()
  endforeach()
endforeach()

if(bad)
  string(REPLACE ";" "\n  " report "${bad}")
  message(FATAL_ERROR "License map broken (see LICENSING.md):\n  ${report}")
endif()
