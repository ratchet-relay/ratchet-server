add_library(rr_net STATIC
	client_alter_frame.c
	client_consume_frame.c
	client_frame.c
	client_health_frame.c
	client_found_frame.c
	client_group_frame.c
	client_settings_frame.c
	client_member_frame.c
	client_leader_frame.c
	client_list_frame.c
	client_drop_frame.c
	client_ext_frame.c
	client_pools.c
	client_sample_frame.c
	client_serve.c
	client_slots.c
	client_txn_frame.c
	client_wake.c
	cert_cache.c
	cert_capture.c
	cert_seen.c
	cert_ring.c
	conn_handshake.c
	conn_io.c
	frame.c
	msg_decode.c
	msg_encode.c
	node_address.c
	peers_accept.c
	peers_io.c
	peers_link.c
	peers_members.c
	peers_queue.c
	peers_start.c
	peers_tls.c
	tls_ctx.c)

target_link_libraries(rr_net PUBLIC rr_core rr_platform rr_format rr_consensus rr_abi
	OpenSSL::SSL OpenSSL::Crypto)
