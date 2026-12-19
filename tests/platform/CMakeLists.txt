# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_file test_file.c)
target_link_libraries(test_file PRIVATE rr_platform)
add_test(NAME file COMMAND test_file)

add_executable(test_thread test_thread.c)
target_link_libraries(test_thread PRIVATE rr_platform)
add_test(NAME thread COMMAND test_thread)
# glibc sizes a default thread stack by RLIMIT_STACK: 128 KB here is musl's default.
add_test(NAME thread_small_stack COMMAND sh -c "ulimit -s 128 && exec \"$0\"" $<TARGET_FILE:test_thread>)

add_executable(test_socket test_socket.c)
target_link_libraries(test_socket PRIVATE rr_platform rr_core)
add_test(NAME socket COMMAND test_socket)

add_executable(test_evloop test_evloop.c)
target_link_libraries(test_evloop PRIVATE rr_platform rr_core)
add_test(NAME evloop COMMAND test_evloop)

add_executable(test_region test_region.c)
target_link_libraries(test_region PRIVATE rr_platform)
add_test(NAME region COMMAND test_region)

add_executable(test_sysinfo test_sysinfo.c)
target_link_libraries(test_sysinfo PRIVATE rr_platform)
add_test(NAME sysinfo COMMAND test_sysinfo)

add_executable(test_memory test_memory.c)
target_link_libraries(test_memory PRIVATE rr_platform)
add_test(NAME memory COMMAND test_memory)

if(RR_BENCH)
	add_executable(test_io_stats test_io_stats.c)
	target_link_libraries(test_io_stats PRIVATE rr_platform)
	add_test(NAME io_stats COMMAND test_io_stats)
endif()

# Linux only: TSan on macOS does not report this race (Apple clang 21, Homebrew LLVM).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_FLAGS MATCHES "-fsanitize=thread")
	add_executable(test_tsan_canary test_tsan_canary.c)
	target_link_libraries(test_tsan_canary PRIVATE rr_platform rr_core)
	add_test(NAME tsan_canary COMMAND test_tsan_canary)
	set_tests_properties(tsan_canary PROPERTIES PASS_REGULAR_EXPRESSION
		"ThreadSanitizer: data race")
endif()

rr_apply_quarantine()
