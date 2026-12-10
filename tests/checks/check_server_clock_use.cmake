# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# A server timer reads rr_srvclock_us, which a test can hold. These files read the real clock, this
# many times each, for real work, thread liveness, real I/O or a wait off the Raft thread.
set(allowed_server_checkpoint.c 2)
set(allowed_server_health.c 2)
set(allowed_server_member.c 2)
set(allowed_server_shutdown.c 1)
set(allowed_server_found.c 1)
set(allowed_server.c 1)
# The clock itself.
set(allowed_server_clock.c 2)
set(allowed_server_clock_internal.h 1)

file(GLOB files "${SRC_DIR}/src/server/*.c" "${SRC_DIR}/src/server/*.h")
set(bad "")

foreach(f IN LISTS files)
  get_filename_component(name "${f}" NAME)
  file(READ "${f}" text)
  string(REGEX MATCHALL "rr_clock_monotonic_us\\(" hits "${text}")
  list(LENGTH hits found)
  set(allowed 0)

  if(DEFINED allowed_${name})
    set(allowed ${allowed_${name}})
  endif()

  if(NOT found EQUAL allowed)
    list(APPEND bad "src/server/${name} calls rr_clock_monotonic_us ${found} times, allowed ${allowed}")
  endif()
endforeach()

if(bad)
  list(JOIN bad "\n  " lines)
  message(FATAL_ERROR "A server timer reads rr_srvclock_us (CLAUDE.md, Server timers). A real-clock "
    "read needs an entry in tests/checks/check_server_clock_use.cmake.\n  ${lines}")
endif()
