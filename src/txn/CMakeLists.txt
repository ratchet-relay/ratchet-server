# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_txn STATIC
	acl_table.c
	apply_acl.c
	apply_alter.c
	apply_ext.c
	apply_extcheck.c
	apply_extfile.c
	apply_extrestore.c
	apply_checkpoint.c
	apply_create.c
	apply_cursor.c
	apply_detach.c
	apply_drop.c
	apply_entry.c
	apply_group.c
	apply_group_set.c
	apply_ids.c
	apply_lease.c
	apply_members.c
	apply_prepared.c
	apply_run.c
	apply_writer.c
	apply_store.c
	apply_store_cold.c
	apply_store_note.c
	apply_store_queue.c
	apply_store_thread.c
	apply_sync.c
	apply_writeback.c
	apply_topic.c
	apply_verdict.c
	apply_visible.c
	cursor_table.c
	flusher_range.c
	flusher_run.c
	flusher_start.c
	flusher_submit.c
	flusher_sync.c
	idset.c
	lease_table.c
	replay_run.c
	standby_list.c
	stamp.c
	topic_marks.c)

target_link_libraries(rr_txn PUBLIC rr_core rr_platform rr_format rr_storage rr_abi)
