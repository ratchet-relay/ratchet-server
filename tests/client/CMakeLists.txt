# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_testcluster STATIC testcluster.c ../net/testpki.c ../net/testfound.c)
target_include_directories(rr_testcluster PUBLIC ../net ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_testcluster PUBLIC rr_server rr_client rr_testcommon)

add_executable(test_client test_client.c)
target_compile_definitions(test_client PRIVATE EXT_COMMANDS="$<TARGET_FILE:ext_test_commands>"
	EXT_VALIDATE="$<TARGET_FILE:ext_test_validate>")
target_link_libraries(test_client PRIVATE rr_testcluster rr_client)
add_dependencies(test_client ext_test_commands ext_test_validate)
add_test(NAME client COMMAND test_client)
set_tests_properties(client PROPERTIES TIMEOUT 120)

# glibc sizes a default thread stack by RLIMIT_STACK: 128 KB here is musl's default.
add_test(NAME client_small_stack COMMAND sh -c "ulimit -s 128 && exec \"$0\"" $<TARGET_FILE:test_client>)
set_tests_properties(client_small_stack PROPERTIES TIMEOUT 120 RESOURCE_LOCK test_client)
set_tests_properties(client PROPERTIES RESOURCE_LOCK test_client)

add_executable(test_consumer test_consumer.c fakeserver.c)
target_link_libraries(test_consumer PRIVATE rr_testcluster rr_client OpenSSL::SSL OpenSSL::Crypto)
rr_add_case_tests(consumer test_consumer ${CMAKE_CURRENT_SOURCE_DIR}/test_consumer.c)
# Each cluster case runs a 3-node cluster: PROCESSORS makes ctest -j count it as three.
set_tests_properties(${consumer_CASE_TESTS} PROPERTIES TIMEOUT 180 PROCESSORS 3)

if(RR_TEST_HOOKS)
	add_executable(test_acl_groups test_acl_groups.c)
	target_link_libraries(test_acl_groups PRIVATE rr_testcluster rr_client)
	add_test(NAME acl_groups COMMAND test_acl_groups)
	set_tests_properties(acl_groups PROPERTIES TIMEOUT 180)
endif()

add_executable(test_cli_args test_cli_args.c)
target_include_directories(test_cli_args PRIVATE ${CMAKE_SOURCE_DIR}/src/cli)
target_link_libraries(test_cli_args PRIVATE rr_cli_common rr_client)
add_test(NAME cli_args COMMAND test_cli_args)

add_executable(pty_type pty_type.c)
target_link_libraries(pty_type PRIVATE rr_flags)

add_executable(test_rr_topic test_rr_topic.c ../net/testclient.c)
target_compile_definitions(test_rr_topic PRIVATE RR_TOPIC_PATH="$<TARGET_FILE:rr_topic>"
	PTY_TYPE_PATH="$<TARGET_FILE:pty_type>")
target_link_libraries(test_rr_topic PRIVATE rr_testcluster rr_client)
add_dependencies(test_rr_topic rr_topic pty_type)
add_test(NAME rr_topic COMMAND test_rr_topic)
set_tests_properties(rr_topic PROPERTIES TIMEOUT 180)

add_executable(test_rr_acl test_rr_acl.c)
target_compile_definitions(test_rr_acl PRIVATE RR_ACL_PATH="$<TARGET_FILE:rr_acl>")
target_link_libraries(test_rr_acl PRIVATE rr_testcluster)
add_dependencies(test_rr_acl rr_acl)
add_test(NAME rr_acl COMMAND test_rr_acl)
set_tests_properties(rr_acl PROPERTIES TIMEOUT 180)

add_executable(test_rr_publish test_rr_publish.c)
target_compile_definitions(test_rr_publish PRIVATE RR_PUBLISH_PATH="$<TARGET_FILE:rr_publish>")
target_link_libraries(test_rr_publish PRIVATE rr_testcluster rr_client)
add_dependencies(test_rr_publish rr_publish)
add_test(NAME rr_publish COMMAND test_rr_publish)
set_tests_properties(rr_publish PROPERTIES TIMEOUT 180)

add_executable(test_rr_health test_rr_health.c fakeserver.c)
target_compile_definitions(test_rr_health PRIVATE RR_HEALTH_PATH="$<TARGET_FILE:rr_health>")
target_link_libraries(test_rr_health PRIVATE rr_testcluster rr_client OpenSSL::SSL OpenSSL::Crypto)
add_dependencies(test_rr_health rr_health)
add_test(NAME rr_health COMMAND test_rr_health)
set_tests_properties(rr_health PROPERTIES TIMEOUT 180)

add_executable(test_request_retry test_request_retry.c fakeserver.c)
target_link_libraries(test_request_retry PRIVATE rr_testcluster rr_client OpenSSL::SSL
	OpenSSL::Crypto)
add_test(NAME request_retry COMMAND test_request_retry)
set_tests_properties(request_retry PROPERTIES TIMEOUT 60)

add_executable(test_client_hello test_client_hello.c fakeserver.c)
target_link_libraries(test_client_hello PRIVATE rr_testcluster rr_client OpenSSL::SSL
	OpenSSL::Crypto)
add_test(NAME client_hello COMMAND test_client_hello)
set_tests_properties(client_hello PROPERTIES TIMEOUT 60)

add_executable(test_publish_async test_publish_async.c fakeserver.c)
target_link_libraries(test_publish_async PRIVATE rr_testcluster rr_client OpenSSL::SSL
	OpenSSL::Crypto)
add_test(NAME publish_async COMMAND test_publish_async)
set_tests_properties(publish_async PROPERTIES TIMEOUT 60)

add_executable(test_client_version test_client_version.c)
target_compile_definitions(test_client_version PRIVATE RR_CLIENT_LIB="$<TARGET_FILE:rr_client>")
target_link_libraries(test_client_version PRIVATE rr_client rr_platform)
add_test(NAME client_version COMMAND test_client_version)

add_test(NAME client_version_string COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${PROJECT_SOURCE_DIR}
	-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/client_version_string
	-P ${CMAKE_CURRENT_SOURCE_DIR}/check_version_string.cmake)

add_test(NAME client_soversion COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${PROJECT_SOURCE_DIR}
	-P ${CMAKE_CURRENT_SOURCE_DIR}/check_soversion.cmake)

# client_abi: on a release branch every public struct of rr_client.h keeps its size and members
# (RELEASING.md). client_abi_sizes prints each sizeof; the cut writes rr_client.abi beside this file
# with the client_abi_baseline target. Main has no rr_client.abi, and the test is skipped.
include(${PROJECT_SOURCE_DIR}/cmake/rr_client_abi.cmake)
set(rr_client_h ${PROJECT_SOURCE_DIR}/include/ratchet/client/rr_client.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${rr_client_h})
rr_client_abi_read(${rr_client_h} abi_names abi)
set(abi_src "/* Written by tests/client/CMakeLists.txt from rr_client.h: do not edit. */\n")
string(APPEND abi_src "#include <stdio.h>\n\n#include \"ratchet/client/rr_client.h\"\n\n")
string(APPEND abi_src "int main(void)\n{\n\tprintf(\"pointer %zu\\n\", sizeof(void *));\n")

foreach(name IN LISTS abi_names)
	string(APPEND abi_src "\tprintf(\"${name} %zu\\n\", sizeof(${name}));\n")
endforeach()

string(APPEND abi_src "\treturn 0;\n}\n")
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/client_abi_sizes.c CONTENT "${abi_src}")
add_executable(client_abi_sizes ${CMAKE_CURRENT_BINARY_DIR}/client_abi_sizes.c)
target_link_libraries(client_abi_sizes PRIVATE rr_flags)
set(abi_args -DSRC_DIR=${PROJECT_SOURCE_DIR} -DSIZES=$<TARGET_FILE:client_abi_sizes>
	-DHEADER=${rr_client_h} -DBASELINE=${CMAKE_CURRENT_SOURCE_DIR}/rr_client.abi
	-DVERSION=${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
add_test(NAME client_abi COMMAND ${CMAKE_COMMAND} ${abi_args} -DMODE=check
	-P ${CMAKE_CURRENT_SOURCE_DIR}/check_client_abi.cmake)
set_tests_properties(client_abi PROPERTIES SKIP_REGULAR_EXPRESSION "client_abi: skipped")
add_test(NAME client_abi_self COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${PROJECT_SOURCE_DIR}
	-DSIZES=$<TARGET_FILE:client_abi_sizes> -DHEADER=${rr_client_h}
	-DVERSION=${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
	-DWORK=${CMAKE_CURRENT_BINARY_DIR}/client_abi_self
	-P ${CMAKE_CURRENT_SOURCE_DIR}/check_client_abi_self.cmake)
add_custom_target(client_abi_baseline
	COMMAND ${CMAKE_COMMAND} ${abi_args} -DMODE=write
	-P ${CMAKE_CURRENT_SOURCE_DIR}/check_client_abi.cmake
	DEPENDS client_abi_sizes
	COMMENT "Writing tests/client/rr_client.abi for the release branch"
	VERBATIM)

add_executable(test_cli_retry test_cli_retry.c fakeserver.c)
target_compile_definitions(test_cli_retry PRIVATE RR_TOPIC_PATH="$<TARGET_FILE:rr_topic>"
	RR_HEALTH_PATH="$<TARGET_FILE:rr_health>")
target_link_libraries(test_cli_retry PRIVATE rr_testcluster rr_client OpenSSL::SSL OpenSSL::Crypto)
add_dependencies(test_cli_retry rr_topic rr_health)
add_test(NAME cli_retry COMMAND test_cli_retry)
set_tests_properties(cli_retry PROPERTIES TIMEOUT 120)

add_executable(test_rr_cluster test_rr_cluster.c ../net/testclient.c)
target_compile_definitions(test_rr_cluster PRIVATE RR_CLUSTER_PATH="$<TARGET_FILE:rr_cluster>")
target_link_libraries(test_rr_cluster PRIVATE rr_testcluster rr_client)
add_dependencies(test_rr_cluster rr_cluster)
add_test(NAME rr_cluster COMMAND test_rr_cluster)
set_tests_properties(rr_cluster PROPERTIES TIMEOUT 300 LABELS slow)

add_executable(test_rr_cluster_found test_rr_cluster_found.c fakeserver.c)
target_compile_definitions(test_rr_cluster_found PRIVATE RR_CLUSTER_PATH="$<TARGET_FILE:rr_cluster>")
target_link_libraries(test_rr_cluster_found PRIVATE rr_testcluster rr_client
	OpenSSL::SSL OpenSSL::Crypto)
add_dependencies(test_rr_cluster_found rr_cluster)
rr_add_case_tests(rr_cluster_found test_rr_cluster_found
	${CMAKE_CURRENT_SOURCE_DIR}/test_rr_cluster_found.c)
set_tests_properties(${rr_cluster_found_CASE_TESTS} PROPERTIES TIMEOUT 120 PROCESSORS 3)

if(RR_TEST_HOOKS)
	add_executable(test_rr_cluster_join test_rr_cluster_join.c)
	target_compile_definitions(test_rr_cluster_join PRIVATE
		RR_CLUSTER_PATH="$<TARGET_FILE:rr_cluster>")
	target_link_libraries(test_rr_cluster_join PRIVATE rr_testcluster rr_client)
	add_dependencies(test_rr_cluster_join rr_cluster)
	rr_add_case_tests(rr_cluster_join test_rr_cluster_join
		${CMAKE_CURRENT_SOURCE_DIR}/test_rr_cluster_join.c)
	set_tests_properties(${rr_cluster_join_CASE_TESTS} PROPERTIES TIMEOUT 120 PROCESSORS 3)
endif()

add_executable(test_rr_protobuf test_rr_protobuf.c)
target_compile_definitions(test_rr_protobuf PRIVATE
	RR_PROTOBUF_TOOL_PATH="$<TARGET_FILE:rr_protobuf_tool>" EXT_PROTOBUF="$<TARGET_FILE:rr_protobuf>")
target_link_libraries(test_rr_protobuf PRIVATE rr_testcluster rr_client)
add_dependencies(test_rr_protobuf rr_protobuf_tool rr_protobuf)
add_test(NAME rr_protobuf_tool COMMAND test_rr_protobuf)
set_tests_properties(rr_protobuf_tool PROPERTIES TIMEOUT 180)

# The tools must not read a profile of the user who runs the tests.
set_tests_properties(rr_topic rr_acl rr_publish rr_health rr_cluster rr_protobuf_tool cli_retry
	${rr_cluster_found_CASE_TESTS}
	${rr_cluster_join_CASE_TESTS}
	PROPERTIES ENVIRONMENT "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/testdata/no-profiles;RR_PROFILE=")

rr_apply_quarantine()
