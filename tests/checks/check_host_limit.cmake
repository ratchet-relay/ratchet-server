# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE users
  "${SRC_DIR}/src/*.c"
  "${SRC_DIR}/src/*.h"
  "${SRC_DIR}/include/*.h"
  "${SRC_DIR}/tests/*.c"
  "${SRC_DIR}/tests/*.h")
set(allowed
  "include/ratchet/core/limits.h:RR_NODE_HOST_MAX"
  "include/ratchet/net/protocol.h:RR_NET_HOST_MAX"
  "include/ratchet/client/rr_client.h:RRC_NODE_HOST_MAX")
set(bad "")

foreach(f IN LISTS users)
  file(STRINGS "${f}" hits REGEX "^#[ \t]*define[ \t]+[A-Za-z0-9_]*HOST_MAX[ \t]")
  file(RELATIVE_PATH rel "${SRC_DIR}" "${f}")

  foreach(hit IN LISTS hits)
    string(REGEX REPLACE "^#[ \t]*define[ \t]+([A-Za-z0-9_]+).*" "\\1" name "${hit}")

    if(NOT "${rel}:${name}" IN_LIST allowed)
      list(APPEND bad "${rel}: ${name}")
    endif()
  endforeach()
endforeach()

file(GLOB tools "${SRC_DIR}/tools/*")

foreach(f IN LISTS tools)
  if(IS_DIRECTORY "${f}")
    continue()
  endif()

  file(STRINGS "${f}" hits REGEX "HOST_MAX=")
  file(RELATIVE_PATH rel "${SRC_DIR}" "${f}")

  foreach(hit IN LISTS hits)
    if(NOT hit MATCHES "^HOST_MAX=@RR_NODE_HOST_MAX@$")
      list(APPEND bad "${rel}: ${hit} (a script takes @RR_NODE_HOST_MAX@ from CMake)")
    endif()
  endforeach()
endforeach()

if(bad)
  message(FATAL_ERROR "A node host limit is RR_NODE_HOST_MAX in core/limits.h, with one wire copy "
    "(RR_NET_HOST_MAX) and one client copy (RRC_NODE_HOST_MAX) tied to it by _Static_assert. "
    "Other definitions: ${bad}")
endif()
