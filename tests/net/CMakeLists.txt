add_executable(test_net_codec test_net_codec.c)
target_link_libraries(test_net_codec PRIVATE rr_net)
add_test(NAME net_codec COMMAND test_net_codec)

add_executable(test_net_client test_net_client.c testclient.c testpki.c)
target_link_libraries(test_net_client PRIVATE rr_net)
add_test(NAME net_client COMMAND test_net_client)

add_executable(test_net_peers test_net_peers.c testpki.c)
target_link_libraries(test_net_peers PRIVATE rr_net)
add_test(NAME net_peers COMMAND test_net_peers)
