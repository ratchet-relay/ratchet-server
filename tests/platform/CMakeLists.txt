add_executable(test_file test_file.c)
target_link_libraries(test_file PRIVATE rr_platform)
add_test(NAME file COMMAND test_file)

add_executable(test_thread test_thread.c)
target_link_libraries(test_thread PRIVATE rr_platform)
add_test(NAME thread COMMAND test_thread)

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
