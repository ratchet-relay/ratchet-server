# SPDX-License-Identifier: AGPL-3.0-only

# librr_protobuf exports the functions of rr_protobuf.map and nothing else, and rr_protobuf.exp
# (the list for the macOS linker) names the same functions.
cmake_minimum_required(VERSION 3.20)

set(dir "${SRC_DIR}/src/extension/rr_protobuf")
file(STRINGS "${dir}/rr_protobuf.map" map_lines REGEX "^[ \t]+[A-Za-z0-9_]+;")
file(STRINGS "${dir}/rr_protobuf.exp" exp_lines REGEX "^_[A-Za-z0-9_]+$")
set(in_map "")
set(in_exp "")
set(in_lib "")

foreach(line IN LISTS map_lines)
  string(REGEX REPLACE "^[ \t]+([A-Za-z0-9_]+);.*" "\\1" name "${line}")
  list(APPEND in_map "${name}")
endforeach()

foreach(line IN LISTS exp_lines)
  string(REGEX REPLACE "^_" "" name "${line}")
  list(APPEND in_exp "${name}")
endforeach()

execute_process(COMMAND "${NM}" -g "${LIB}" OUTPUT_VARIABLE out RESULT_VARIABLE rc)

if(NOT rc EQUAL 0)
  message(FATAL_ERROR "cannot list the symbols of ${LIB}")
endif()

string(REGEX MATCHALL "[0-9a-fA-F]+ [TDBRS] [A-Za-z0-9_]+" defined "${out}")

foreach(line IN LISTS defined)
  string(REGEX REPLACE "^[0-9a-fA-F]+ [TDBRS] ([A-Za-z0-9_]+)$" "\\1" name "${line}")

  # Mach-O puts one underscore before every C name.
  if(LIB MATCHES "\\.dylib$")
    string(REGEX REPLACE "^_" "" name "${name}")
  endif()

  # A name that starts with an underscore is made by the linker (_edata, _end), not by our code.
  if(NOT name MATCHES "^_")
    list(APPEND in_lib "${name}")
  endif()
endforeach()

list(SORT in_map)
list(SORT in_exp)
list(SORT in_lib)

if(NOT in_map)
  message(FATAL_ERROR "rr_protobuf.map names no function")
endif()

if(NOT "${in_map}" STREQUAL "${in_exp}")
  message(FATAL_ERROR "rr_protobuf.map and rr_protobuf.exp differ:\n  ${in_map}\n  ${in_exp}")
endif()

if(NOT "${in_map}" STREQUAL "${in_lib}")
  message(FATAL_ERROR "librr_protobuf does not export what rr_protobuf.map names:\n"
    "  map: ${in_map}\n  library: ${in_lib}")
endif()
