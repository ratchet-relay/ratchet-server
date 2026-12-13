# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_bench_fixture STATIC
	rr_bench_apply.c
	rr_bench_budget.c
	rr_bench_cluster.c
	rr_bench_commit.c
	rr_bench_compare.c
	rr_bench_connect.c
	rr_bench_data.c
	rr_bench_fixture.c
	rr_bench_fraction.c
	rr_bench_hist.c
	rr_bench_manifest.c
	rr_bench_merge.c
	rr_bench_profile.c
	rr_bench_record.c
	rr_bench_record_load.c
	rr_bench_replicate.c
	rr_bench_report.c
	rr_bench_util.c)
target_include_directories(rr_bench_fixture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_bench_fixture PUBLIC rr_server rr_client)

# The facts of this build for the run record. The git hash is read when CMake configures.
find_package(Git QUIET)
set(RR_BENCH_GIT "unknown")
set(RR_BENCH_GIT_DIRTY 0)

if(GIT_FOUND)
	execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
		WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} OUTPUT_VARIABLE RR_BENCH_GIT_OUT
		OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE RR_BENCH_GIT_RC ERROR_QUIET)
	execute_process(COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
		WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} OUTPUT_VARIABLE RR_BENCH_GIT_STATUS ERROR_QUIET)

	if(RR_BENCH_GIT_RC EQUAL 0)
		set(RR_BENCH_GIT "${RR_BENCH_GIT_OUT}")
	endif()

	if(NOT RR_BENCH_GIT_STATUS STREQUAL "")
		set(RR_BENCH_GIT_DIRTY 1)
	endif()
endif()

set(RR_BENCH_SANITIZERS 0)

if(RR_SANITIZE OR CMAKE_C_FLAGS MATCHES "-fsanitize")
	set(RR_BENCH_SANITIZERS 1)
endif()

set_source_files_properties(rr_bench_record.c PROPERTIES COMPILE_DEFINITIONS
	"RR_BENCH_VERSION=\"${PROJECT_VERSION}\";RR_BENCH_GIT=\"${RR_BENCH_GIT}\";RR_BENCH_GIT_DIRTY=${RR_BENCH_GIT_DIRTY};RR_BENCH_COMPILER=\"${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}\";RR_BENCH_BUILD_TYPE=\"${CMAKE_BUILD_TYPE}\";RR_BENCH_SANITIZERS=${RR_BENCH_SANITIZERS}")

add_executable(rr_bench rr_bench.c rr_bench_cli.c)
target_include_directories(rr_bench PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(rr_bench PRIVATE rr_bench_fixture rr_cli_common)

# An installed tool finds librr_client in the lib folder next to bin.
if(APPLE)
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "@loader_path/../${RR_INSTALL_LIBDIR}")
else()
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "$ORIGIN/../${RR_INSTALL_LIBDIR}")
endif()

rr_install_tools(rr_bench)
