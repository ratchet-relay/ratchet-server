add_library(rr_cli_common STATIC cli_common.c cli_parse.c)
target_link_libraries(rr_cli_common PUBLIC rr_client rr_flags)

add_executable(rr_topics rr_topics.c rr_topics_create.c)
target_link_libraries(rr_topics PRIVATE rr_cli_common)

# An installed tool finds librr_client in the lib folder next to bin.
foreach(tool rr_topics)
	if(APPLE)
		set_target_properties(${tool} PROPERTIES INSTALL_RPATH "@loader_path/../${RR_INSTALL_LIBDIR}")
	else()
		set_target_properties(${tool} PROPERTIES INSTALL_RPATH "$ORIGIN/../${RR_INSTALL_LIBDIR}")
	endif()
endforeach()

install(TARGETS rr_topics RUNTIME DESTINATION ${RR_INSTALL_BINDIR})
