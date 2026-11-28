add_executable(test_server test_server.c)
target_link_libraries(test_server PRIVATE rr_server)
add_test(NAME server COMMAND test_server)

add_executable(test_server_cluster test_server_cluster.c ../net/testpki.c)
target_include_directories(test_server_cluster PRIVATE ../net)
target_link_libraries(test_server_cluster PRIVATE rr_server)
add_test(NAME server_cluster COMMAND test_server_cluster)

add_executable(test_server_crash test_server_crash.c)
target_link_libraries(test_server_crash PRIVATE rr_server)
add_test(NAME server_crash COMMAND test_server_crash)
set_tests_properties(server_crash PROPERTIES TIMEOUT 300)

add_executable(test_server_crash_prepare test_server_crash_prepare.c)
target_link_libraries(test_server_crash_prepare PRIVATE rr_server)
add_test(NAME server_crash_prepare COMMAND test_server_crash_prepare)
set_tests_properties(server_crash_prepare PROPERTIES TIMEOUT 300)

add_executable(test_server_client test_server_client.c ../net/testpki.c ../net/testclient.c)
target_include_directories(test_server_client PRIVATE ../net)
target_link_libraries(test_server_client PRIVATE rr_server)
add_test(NAME server_client COMMAND test_server_client)
set_tests_properties(server_client PROPERTIES TIMEOUT 300)

add_executable(test_consensus_flusher test_consensus_flusher.c)
target_link_libraries(test_consensus_flusher PRIVATE rr_server)
add_test(NAME consensus_flusher COMMAND test_consensus_flusher)
