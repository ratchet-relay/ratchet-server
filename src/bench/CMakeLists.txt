add_executable(rr_bench rr_bench.c)
target_include_directories(rr_bench PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(rr_bench PRIVATE rr_cli_common)

# An installed tool finds librr_client in the lib folder next to bin.
if(APPLE)
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "@loader_path/../${RR_INSTALL_LIBDIR}")
else()
	set_target_properties(rr_bench PROPERTIES INSTALL_RPATH "$ORIGIN/../${RR_INSTALL_LIBDIR}")
endif()

install(TARGETS rr_bench RUNTIME DESTINATION ${RR_INSTALL_BINDIR})
