# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(allow_core core)
set(allow_platform core platform)
set(allow_crypto core platform crypto)
set(allow_format core platform crypto format)
set(allow_config core platform config)
set(allow_storage core platform crypto format storage)
set(allow_consensus core format consensus)
set(allow_txn core platform format storage txn abi)
set(allow_net core platform crypto format consensus abi net)
set(allow_abi core platform crypto config abi)
set(allow_client core platform format net client)
set(allow_cli client cli)
set(allow_bench core platform crypto format config storage txn net client server bench)
set(allow_extension abi extension)
set(allow_server core platform crypto format config storage txn consensus net abi server)

file(GLOB modules RELATIVE "${SRC_DIR}/src" "${SRC_DIR}/src/*")
set(bad "")

foreach(mod IN LISTS modules)
  if(NOT IS_DIRECTORY "${SRC_DIR}/src/${mod}")
    continue()
  endif()

  if(NOT DEFINED allow_${mod})
    list(APPEND bad "src/${mod}: module has no layering rule")
    continue()
  endif()

  file(GLOB_RECURSE files
    "${SRC_DIR}/src/${mod}/*.c"
    "${SRC_DIR}/src/${mod}/*.h"
    "${SRC_DIR}/include/ratchet/${mod}/*.h")

  foreach(f IN LISTS files)
    file(STRINGS "${f}" lines REGEX "^#include \"ratchet/[a-z_]+/")

    foreach(line IN LISTS lines)
      string(REGEX REPLACE "^#include \"ratchet/([a-z_]+)/.*$" "\\1" dep "${line}")

      if(NOT dep IN_LIST allow_${mod})
        list(APPEND bad "${f}: module ${mod} may not include module ${dep}")
      endif()
    endforeach()
  endforeach()
endforeach()

if(bad)
  string(REPLACE ";" "\n  " report "${bad}")
  message(FATAL_ERROR "Layering violations:\n  ${report}")
endif()
