add_library(rr_server STATIC
	server.c
	server_acl.c
	server_cursor.c
	server_deliver.c
	server_alter.c
	server_topic_ext.c
	server_drop.c
	server_extblob.c
	server_extload.c
	server_extstate.c
	server_extcmd.c
	server_extloaded.c
	server_idscan.c
	server_heard.c
	server_hooks.c
	server_lease.c
	server_checkpoint.c
	server_client.c
	server_commit.c
	server_consensus.c
	server_member.c
	server_net.c
	server_ops.c
	server_pidfile.c
	server_prepared.c
	server_recover.c
	server_reload.c
	server_shutdown.c
	server_sub.c
	server_sweep.c
	server_retention.c
	server_topic.c
	server_txn.c
	server_txn_decide.c
	server_txn_ids.c)

target_link_libraries(rr_server PUBLIC rr_core rr_platform rr_config rr_crypto rr_format rr_storage rr_txn rr_consensus rr_net rr_abi)
