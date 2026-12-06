# SPDX-License-Identifier: AGPL-3.0-only

# Run by the build of an extension: cmake -DMODULE=<file> [-DNM=<nm>] -P rr_ext_symcheck.cmake
# Stops with an error when the module calls a raw system function that the host table replaces.

cmake_minimum_required(VERSION 3.20)

set(RR_EXT_DENIED
	malloc calloc realloc free strdup strndup posix_memalign aligned_alloc memalign valloc
	mmap munmap mprotect brk sbrk
	pthread_create pthread_join pthread_detach
	pthread_mutex_init pthread_mutex_destroy pthread_mutex_lock pthread_mutex_unlock
	pthread_mutex_trylock pthread_cond_init pthread_cond_destroy pthread_cond_wait
	pthread_cond_timedwait pthread_cond_signal pthread_cond_broadcast
	thrd_create thrd_join mtx_init mtx_lock mtx_unlock cnd_init cnd_wait cnd_signal
	fork vfork execv execve execvp system popen posix_spawn
	socket connect bind listen accept accept4 sendto recvfrom
	dlopen dlsym
	fopen open openat creat unlink rename mkdir rmdir remove
	exit _exit abort)

if(NOT MODULE OR NOT EXISTS "${MODULE}")
	message(FATAL_ERROR "rr_ext_symcheck: MODULE is not a file (MODULE = '${MODULE}')")
endif()

if(NOT NM)
	find_program(NM nm)
endif()

if(NOT NM)
	message(WARNING "rr_ext_symcheck: nm was not found, the symbols of ${MODULE} are not checked")
	return()
endif()

execute_process(COMMAND "${NM}" -u "${MODULE}" RESULT_VARIABLE rc OUTPUT_VARIABLE out
	ERROR_VARIABLE err)

if(NOT rc EQUAL 0)
	message(FATAL_ERROR "rr_ext_symcheck: nm failed (${rc}): ${err}")
endif()

string(REPLACE "\n" ";" lines "${out}")
set(found "")

foreach(line IN LISTS lines)
	string(STRIP "${line}" line)

	if(line STREQUAL "" OR line MATCHES ":$")
		continue()
	endif()

	string(REGEX REPLACE "^.*[ \t]" "" sym "${line}")
	string(REGEX REPLACE "@.*$" "" sym "${sym}")

	if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
		string(REGEX REPLACE "^_" "" sym "${sym}")
	endif()

	if(sym IN_LIST RR_EXT_DENIED)
		list(APPEND found "${sym}")
	endif()
endforeach()

if(found)
	list(REMOVE_DUPLICATES found)
	list(JOIN found ", " names)
	message(FATAL_ERROR
		"${MODULE} calls raw system functions: ${names}. Use the functions of the host table "
		"(alloc, group_*, thread_*, mutex_*, cond_*, file_*) instead. To build it anyway, set "
		"RR_EXT_ALLOW_RAW_SYMBOLS=ON or pass ALLOW_RAW_SYMBOLS to rr_add_extension.")
endif()
