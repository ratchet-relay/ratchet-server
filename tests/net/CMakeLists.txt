add_executable(test_net_codec test_net_codec.c)
target_link_libraries(test_net_codec PRIVATE rr_net)
add_test(NAME net_codec COMMAND test_net_codec)

add_executable(test_net_client test_net_client.c testclient.c testpki.c)
target_link_libraries(test_net_client PRIVATE rr_net)
target_compile_definitions(test_net_client PRIVATE
	EXT_GOOD="$<TARGET_FILE:ext_test_good>"
	EXT_REJECT="$<TARGET_FILE:ext_test_reject>")
add_dependencies(test_net_client ext_test_good ext_test_reject)
add_test(NAME net_client COMMAND test_net_client)

add_executable(test_net_peers test_net_peers.c testpki.c)
target_link_libraries(test_net_peers PRIVATE rr_net)
add_test(NAME net_peers COMMAND test_net_peers)

add_executable(test_node_address test_node_address.c testpki.c)
target_link_libraries(test_node_address PRIVATE rr_net)
add_test(NAME node_address COMMAND test_node_address)

add_executable(test_cert_capture test_cert_capture.c testpki.c)
target_link_libraries(test_cert_capture PRIVATE rr_net)
add_test(NAME net_cert_capture COMMAND test_cert_capture)

add_executable(test_cert_ring test_cert_ring.c)
target_link_libraries(test_cert_ring PRIVATE rr_net)
add_test(NAME net_cert_ring COMMAND test_cert_ring)

add_executable(test_cert_cost test_cert_cost.c testpki.c)
target_link_libraries(test_cert_cost PRIVATE rr_net)
add_test(NAME net_cert_cost COMMAND test_cert_cost)
