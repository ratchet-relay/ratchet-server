# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_server STATIC
	server.c
	server_acl.c
	server_admit.c
	server_cursor.c
	server_deliver.c
	server_alter.c
	server_topic_ext.c
	server_topic_follow.c
	server_drop.c
	server_extblob.c
	server_extfile.c
	server_extgfile.c
	server_extload.c
	server_extseal.c
	server_extstate.c
	server_extcmd.c
	server_extloaded.c
	server_idscan.c
	server_health.c
	server_health_leader.c
	server_files.c
	server_found.c
	server_founding.c
	server_group.c
	server_group_delete.c
	server_group_list.c
	server_settings.c
	server_setting_frame.c
	server_fresh.c
	server_role.c
	server_heard.c
	server_held.c
	server_hooks.c
	server_lease.c
	server_read.c
	server_checkpoint.c
	server_client.c
	server_commit.c
	server_cluster_group.c
	server_consensus.c
	server_member.c
	server_member_reconcile.c
	server_member_frame.c
	server_members_ask.c
	server_leader_frame.c
	server_leader_watch.c
	server_net.c
	server_ops.c
	server_pidfile.c
	server_prepared.c
	server_recover.c
	server_reload.c
	server_shutdown.c
	server_sample.c
	server_snapshot.c
	server_snapshot_install.c
	server_snapshot_ops.c
	server_snapshot_read.c
	server_snapshot_recv.c
	server_snapshot_stage.c
	server_snapshot_swap.c
	server_snapshot_verify.c
	server_sub.c
	server_sweep.c
	server_retention.c
	server_topic.c
	server_txn.c
	server_txn_decide.c
	server_txn_ids.c)

if(RR_TEST_HOOKS)
	target_sources(rr_server PRIVATE server_clock.c)
endif()

target_link_libraries(rr_server PUBLIC rr_core rr_platform rr_config rr_crypto rr_format rr_storage rr_txn rr_consensus rr_net rr_abi)
