# SPDX-License-Identifier: Apache-2.0

# The frame codecs of the server are compiled in, so the library links nothing else of it.
add_library(rr_client SHARED
	client_acl.c
	client_connect.c
	client_consumer.c
	client_error.c
	client_ext.c
	client_found.c
	client_found_join.c
	client_found_wait.c
	client_group.c
	client_leader.c
	client_health.c
	client_member.c
	client_node.c
	client_link.c
	client_publish.c
	client_request.c
	client_sample.c
	client_topic.c
	client_txn.c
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

# Tests read the memory the library holds. A production build does not have the function.
if(RR_TEST_HOOKS)
	target_sources(rr_client PRIVATE client_test.c)
endif()

target_link_libraries(rr_client PRIVATE rr_core rr_platform rr_crypto rr_format
	OpenSSL::SSL OpenSSL::Crypto)

set_target_properties(rr_client PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 0)

# Only the rrc_ functions leave the library. The static modules inside it stay private.
if(APPLE)
	target_link_options(rr_client PRIVATE
		-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/rr_client.exp)
else()
	target_link_options(rr_client PRIVATE
		-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rr_client.map)
endif()
