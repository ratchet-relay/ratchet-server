add_library(rr_cli_common STATIC cli_common.c cli_parse.c)
target_link_libraries(rr_cli_common PUBLIC rr_client rr_flags)

add_executable(rr_topic rr_topic.c rr_topic_create.c rr_topic_list.c rr_topic_drop.c rr_topic_alter.c rr_topic_ext.c rr_topic_sample.c)
target_link_libraries(rr_topic PRIVATE rr_cli_common)

add_executable(rr_publish rr_publish.c)
target_link_libraries(rr_publish PRIVATE rr_cli_common)

add_executable(rr_acl rr_acl.c rr_acl_common.c rr_acl_create.c rr_acl_alter.c rr_acl_drop.c)
target_link_libraries(rr_acl PRIVATE rr_cli_common)

add_executable(rr_health rr_health.c)
target_link_libraries(rr_health PRIVATE rr_cli_common)

add_executable(rr_node rr_node.c)
target_link_libraries(rr_node PRIVATE rr_cli_common)

# An installed tool finds librr_client in the lib folder next to bin.
foreach(tool rr_topic rr_acl rr_publish rr_health rr_node)
	if(APPLE)
		set_target_properties(${tool} PROPERTIES INSTALL_RPATH "@loader_path/../${RR_INSTALL_LIBDIR}")
	else()
		set_target_properties(${tool} PROPERTIES INSTALL_RPATH "$ORIGIN/../${RR_INSTALL_LIBDIR}")
	endif()
endforeach()

install(TARGETS rr_topic rr_acl rr_publish rr_health rr_node RUNTIME DESTINATION ${RR_INSTALL_BINDIR})
