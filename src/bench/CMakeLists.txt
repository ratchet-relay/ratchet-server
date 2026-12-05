add_library(rr_bench_fixture STATIC
	rr_bench_apply.c
	rr_bench_commit.c
	rr_bench_data.c
	rr_bench_fixture.c
	rr_bench_manifest.c
	rr_bench_report.c
	rr_bench_util.c)
target_include_directories(rr_bench_fixture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_bench_fixture PUBLIC rr_server)

add_executable(rr_bench rr_bench.c rr_bench_cli.c rr_bench_make_fixture.c)
target_include_directories(rr_bench PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(rr_bench PRIVATE rr_bench_fixture rr_cli_common)

# An installed tool finds librr_client in the lib folder next to bin.
if(APPLE)
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "@loader_path/../${RR_INSTALL_LIBDIR}")
else()
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "$ORIGIN/../${RR_INSTALL_LIBDIR}")
endif()

install(TARGETS rr_bench RUNTIME DESTINATION ${RR_INSTALL_BINDIR})
