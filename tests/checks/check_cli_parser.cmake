# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# Every tool reads its options one way (CLAUDE.md, Command-line tools): C tools with cli_getopt,
# bash tools with rr_getopts, and every tool has a row in tools/test_cli_rules.sh.
set(bad "")

# C: getopt only inside cli_getopt, and no loop of its own over argv.
file(GLOB_RECURSE cfiles "${SRC_DIR}/src/*.c")

foreach(f IN LISTS cfiles)
  file(RELATIVE_PATH rel "${SRC_DIR}" "${f}")

  if(rel STREQUAL "src/cli/cli_args.c")
    continue()
  endif()

  file(READ "${f}" text)

  if(text MATCHES "(^|[^_A-Za-z0-9])getopt(_long|_long_only)? *\\(")
    list(APPEND bad "${rel}: calls getopt itself; parse options with cli_getopt")
  endif()

  if(text MATCHES "for \\([^;]*;[^;]*< *argc *;")
    list(APPEND bad "${rel}: walks argv itself; parse options with cli_getopt")
  endif()
endforeach()

# The tools: executables of the build and bash scripts in tools/.
set(tools rrd rr_bench)
file(READ "${SRC_DIR}/src/cli/CMakeLists.txt" cli_cmake)
string(REGEX MATCHALL "add_executable\\(rr_[a-z_]+" found "${cli_cmake}")

foreach(m IN LISTS found)
  string(REPLACE "add_executable(" "" name "${m}")
  string(REGEX REPLACE "_tool$" "" name "${name}")
  list(APPEND tools ${name})
endforeach()

file(GLOB scripts "${SRC_DIR}/tools/*.in")

foreach(f IN LISTS scripts)
  file(STRINGS "${f}" first LIMIT_COUNT 1)

  if(NOT first MATCHES "^#!.*bash")
    continue()
  endif()

  get_filename_component(name "${f}" NAME_WE)
  list(APPEND tools ${name})
  file(READ "${f}" text)

  if(NOT text MATCHES "\n@RR_CLI_SH@\n" OR NOT text MATCHES "rr_getopts ")
    list(APPEND bad "tools/${name}.in: does not paste @RR_CLI_SH@ or call rr_getopts")
  endif()

  if(text MATCHES "(^|[;&|( \t\n])getopts[ \t]" OR text MATCHES "(^|[;&|( \t\n])getopt[ \t]")
    list(APPEND bad "tools/${name}.in: calls getopts or getopt; parse options with rr_getopts")
  endif()

  if(text MATCHES "\n[ \t]*(-[A-Za-z]|--[a-z][-a-z]*)(=\\*)?[ \t]*(\\||\\))")
    list(APPEND bad "tools/${name}.in: matches an option in a case arm; parse options with rr_getopts")
  endif()
endforeach()

file(READ "${SRC_DIR}/tools/test_cli_rules.sh" rules)

foreach(name IN LISTS tools)
  if(NOT rules MATCHES "\nrow ${name} ")
    list(APPEND bad "${name}: no row in tools/test_cli_rules.sh")
  endif()
endforeach()

if(bad)
  list(JOIN bad "\n  " lines)
  message(FATAL_ERROR "Command-line rules (CLAUDE.md, Command-line tools):\n  ${lines}")
endif()
