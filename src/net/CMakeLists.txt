# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_net STATIC
	client_alter_frame.c
	client_budget.c
	client_consume_frame.c
	client_frame.c
	client_health_frame.c
	client_found_frame.c
	client_group_frame.c
	client_settings_frame.c
	client_member_frame.c
	client_leader_frame.c
	client_list_frame.c
	client_loop.c
	client_drop_frame.c
	client_ext_frame.c
	client_pools.c
	client_req.c
	client_sample_frame.c
	client_send.c
	client_serve.c
	client_slots.c
	client_txn_frame.c
	client_wake.c
	conn_handshake.c
	conn_hs.c
	conn_io.c
	frame.c
	msg_decode.c
	msg_encode.c
	node_address.c
	peer_members_frame.c
	peers_accept.c
	peers_io.c
	peers_link.c
	peers_loop.c
	peers_members.c
	peers_queue.c
	peers_resolve.c
	peers_start.c
	peers_tls.c
	tls_ctx.c)

if(RR_BENCH)
	target_sources(rr_net PRIVATE net_stats.c)
endif()

target_link_libraries(rr_net PUBLIC rr_core rr_platform rr_format rr_consensus rr_abi
	OpenSSL::SSL OpenSSL::Crypto)
