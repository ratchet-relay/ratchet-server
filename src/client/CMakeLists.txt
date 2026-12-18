# SPDX-License-Identifier: Apache-2.0

# The client code once, for the shared library and for rr_bench, which links it statically.
add_library(rr_client_objs OBJECT
	client_acl.c
	client_acl_batch.c
	client_connect.c
	client_consumer.c
	client_consumer_options.c
	client_error.c
	client_ext.c
	client_found.c
	client_found_join.c
	client_found_settings.c
	client_found_wait.c
	client_group.c
	client_leader.c
	client_health.c
	client_member.c
	client_node.c
	client_node_addrs.c
	client_options.c
	client_link.c
	client_list.c
	client_message.c
	client_publish.c
	client_publish_async.c
	client_request.c
	client_sample.c
	client_topic.c
	client_topic_options.c
	client_txn.c
	client_version.c)
set_target_properties(rr_client_objs PROPERTIES POSITION_INDEPENDENT_CODE ON)
# client_version_string.h, which every build writes again (cmake/rr_version.cmake).
add_dependencies(rr_client_objs rr_version_string)
target_include_directories(rr_client_objs PRIVATE ${PROJECT_BINARY_DIR}/src/client)
target_link_libraries(rr_client_objs PRIVATE rr_core rr_platform rr_crypto rr_format
	OpenSSL::SSL OpenSSL::Crypto)

# Tests read the memory the library holds. A production build does not have the function.
if(RR_TEST_HOOKS)
	target_sources(rr_client_objs PRIVATE client_test.c)
endif()

# The frame codecs of the server are compiled in, so the library links nothing else of it.
add_library(rr_client SHARED
	$<TARGET_OBJECTS:rr_client_objs>
	../net/client_alter_frame.c
	../net/client_consume_frame.c
	../net/client_frame.c
	../net/client_health_frame.c
	../net/client_leader_frame.c
	../net/client_list_frame.c
	../net/client_member_frame.c
	../net/client_sample_frame.c
	../net/client_drop_frame.c
	../net/client_ext_frame.c
	../net/client_found_frame.c
	../net/client_group_frame.c
	../net/client_settings_frame.c
	../net/client_txn_frame.c
	../net/frame.c)

target_link_libraries(rr_client PRIVATE rr_core rr_platform rr_crypto rr_format
	OpenSSL::SSL OpenSSL::Crypto)

set_target_properties(rr_client PROPERTIES VERSION ${PROJECT_VERSION}
	SOVERSION ${RR_CLIENT_SOVERSION})

# Only the rrc_ functions leave the library. The static modules inside it stay private.
if(APPLE)
	target_link_options(rr_client PRIVATE
		-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/rr_client.exp)
else()
	target_link_options(rr_client PRIVATE
		-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rr_client.map)
endif()

# rr_bench only: the client with the frame calls of rr_client_frames.h. The frame codecs come from
# rr_net, which rr_bench links through rr_server.
if(RR_BENCH)
	add_library(rr_client_frames STATIC client_frames.c $<TARGET_OBJECTS:rr_client_objs>)
	target_link_libraries(rr_client_frames PUBLIC rr_net rr_core rr_platform rr_crypto rr_format
		OpenSSL::SSL OpenSSL::Crypto)
endif()
