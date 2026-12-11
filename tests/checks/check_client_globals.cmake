# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# librr_client keeps no mutable global state, so that connections and consumers on different
# threads share nothing (CLAUDE.md, Concurrency). A variable at file scope or a static one inside
# a function must be const, and a pointer among them a const pointer. A static pointer to a
# function is not seen: its line has a parenthesis first, like a function.
file(GLOB files "${SRC_DIR}/src/client/*.c" "${SRC_DIR}/src/client/*.h")
set(bad "")

foreach(f IN LISTS files)
  get_filename_component(name "${f}" NAME)
  file(READ "${f}" text)
  # Brackets and semicolons would split or join the list of matches.
  string(REPLACE "[" "<" text "${text}")
  string(REPLACE "]" ">" text "${text}")
  string(REPLACE ";" "@" text "\n${text}")
  string(REGEX MATCHALL "\n[\t ]*static [^(\n]*[@=]" statics "${text}")
  string(REGEX MATCHALL "\n[A-Za-z_][^(\n]*[@=]" globals "${text}")

  foreach(hit IN LISTS statics globals)
    string(STRIP "${hit}" hit)

    if(hit MATCHES "^typedef " OR hit MATCHES "^(struct|union|enum) [A-Za-z0-9_]+@$")
      continue()
    endif()

    if(hit MATCHES "\\*")
      set(is_const "${hit}" MATCHES "\\*[ ]*const ")
    else()
      set(is_const "${hit}" MATCHES "^(static |extern )?const ")
    endif()

    if(NOT (${is_const}))
      string(REPLACE "@" ";" shown "${hit}")
      string(REPLACE "<" "[" shown "${shown}")
      string(REPLACE ">" "]" shown "${shown}")
      list(APPEND bad "src/client/${name}: ${shown}")
    endif()
  endforeach()
endforeach()

list(REMOVE_DUPLICATES bad)

if(bad)
  list(JOIN bad "\n  " lines)
  message(FATAL_ERROR "librr_client keeps no mutable global state (CLAUDE.md, Concurrency). "
    "Not const:\n  ${lines}")
endif()
