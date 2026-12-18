# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_cli_args STATIC cli_args.c)
target_include_directories(rr_cli_args PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_cli_args PUBLIC rr_flags)
# The version text of rrc_version_string(), which every build writes again (cmake/rr_version.cmake).
target_include_directories(rr_cli_args PRIVATE ${RR_VERSION_STRING_DIR})
add_dependencies(rr_cli_args rr_version_string)

# Each program names its client: the tools the shared library, rr_bench its static copy.
add_library(rr_cli_common STATIC cli_common.c cli_parse.c cli_profile.c)
target_link_libraries(rr_cli_common PUBLIC rr_cli_args rr_flags)

add_executable(rr_topic rr_topic.c rr_topic_create.c rr_topic_list.c rr_topic_drop.c rr_topic_alter.c rr_topic_ext.c rr_topic_sample.c)
target_link_libraries(rr_topic PRIVATE rr_cli_common rr_client)

add_executable(rr_publish rr_publish.c)
target_link_libraries(rr_publish PRIVATE rr_cli_common rr_client)

add_executable(rr_acl rr_acl.c rr_acl_common.c rr_acl_create.c rr_acl_alter.c rr_acl_drop.c)
target_link_libraries(rr_acl PRIVATE rr_cli_common rr_client)

add_executable(rr_health rr_health.c)
target_link_libraries(rr_health PRIVATE rr_cli_common rr_client)

add_executable(rr_cluster rr_cluster.c rr_cluster_groups.c rr_cluster_help.c rr_cluster_leader.c
	rr_cluster_txn.c)
target_link_libraries(rr_cluster PRIVATE rr_cli_common rr_client)

add_executable(rr_protobuf_tool rr_protobuf.c rr_protobuf_change.c rr_protobuf_list.c rr_protobuf_register.c rr_protobuf_show.c)
target_link_libraries(rr_protobuf_tool PRIVATE rr_cli_common rr_client)
set_target_properties(rr_protobuf_tool PROPERTIES OUTPUT_NAME rr_protobuf)

# An installed tool finds librr_client in the lib folder next to bin. A package puts it on the
# loader's own path.
if(NOT RR_PACKAGE)
	foreach(tool rr_topic rr_acl rr_publish rr_health rr_cluster rr_protobuf_tool)
		if(APPLE)
			set_target_properties(${tool} PROPERTIES INSTALL_RPATH
				"@loader_path/../${RR_INSTALL_LIBDIR}")
		else()
			set_target_properties(${tool} PROPERTIES INSTALL_RPATH
				"$ORIGIN/../${RR_INSTALL_LIBDIR}")
		endif()
	endforeach()
endif()

rr_install_tools(rr_topic rr_acl rr_publish rr_health rr_cluster rr_protobuf_tool)
