# SPDX-License-Identifier: Apache-2.0

add_library(rr_platform STATIC
	clock.c
	cond.c
	dir.c
	dl.c
	fd_limit.c
	file_io.c
	file_link.c
	file_lock.c
	file_open.c
	file_prealloc.c
	file_rename.c
	file_sync.c
	logfile.c
	memory.c
	mutex.c
	region.c
	socket_connect.c
	socket_ctl.c
	signal.c
	socket_listen.c
	sysinfo.c
	thread.c
	wakeup.c)

target_link_libraries(rr_platform PUBLIC rr_core Threads::Threads ${CMAKE_DL_LIBS})

if(RR_BENCH)
	target_sources(rr_platform PRIVATE io_stats.c proc_stats.c)
endif()

if(APPLE)
	target_compile_definitions(rr_platform PRIVATE _DARWIN_C_SOURCE)
else()
	set_source_files_properties(region.c PROPERTIES COMPILE_DEFINITIONS _DEFAULT_SOURCE)
endif()
