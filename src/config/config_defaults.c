/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/config/config.h"
#include "ratchet/core/limits.h"

void rr_config_defaults(rr_config_t *cfg)
{
	memset(cfg, 0, sizeof(*cfg));

	rr_global_config_t *g = &cfg->global;

	g->server_role = RR_ROLE_STANDALONE;
	g->peer_queue_bytes = 64ull << 20;
	g->prepare_hold_timeout_ms = 60ull * 1000ull;
	snprintf(g->listen_addr, sizeof(g->listen_addr), "0.0.0.0");
	g->listen_port = 7443;
	g->accept_clients = true;
	g->max_connections = 256;
	g->reserved_monitor_connections = 1;
	g->reserved_admin_connections = 4;
	g->client_keepalive_ms = 30000;
	g->shutdown_drain_ms = 5000;
	g->client_send_buffer_bytes = 1ull << 20;
	g->client_send_stall_ms = 10000;
	g->client_max_in_flight = 16;
	g->client_large_publish_threshold = 4u << 10;
	g->client_large_publish_memory = 0;
	g->handshake_timeout_ms = 1000;
	snprintf(g->pid_file, sizeof(g->pid_file), "%s", RR_DEFAULT_PID_FILE);
	snprintf(g->data_dir, sizeof(g->data_dir), "topics");
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), "txlog");
	snprintf(g->extension_path, sizeof(g->extension_path), "lib/extensions");
	g->network_threads = 2;
	g->node_connection_threads = 1;
	g->client_worker_threads = 2;
	g->writer_threads = 2;
	g->indexer_threads = 1;
	g->encryption_enabled = true;
	g->txn_timeout_ms = 30000;
	g->segment_bytes_min = RR_SEGMENT_BYTES_MIN;
	g->txn_max_bytes = 16ull << 20;
	g->txn_max_messages = 1000;
	g->txn_staging_bytes = 256ull << 20;
	g->prepared_txn_max_age_ms = 0;
	g->decided_txn_retention_ms = 30ull * 86400ull * 1000ull;
	g->ack_flush_interval_ms = 200;
	g->owner_timeout_ms = 5000;
	g->window_messages = 1000;
	g->batch_messages = 100;
	g->batch_max_messages = RR_CONFIG_BATCH_MESSAGES_MAX;
	g->batch_bytes = 1u << 20;
	g->batch_max_bytes = 8u << 20;
	g->prepared_txn_max_count = 10000;
	g->prepared_txn_max_bytes = 1ull << 30;
	g->group_commit_max_delay_us = 200;
	g->flusher_idle_poll_ms = 100;
	g->flusher_queue_entries = 4096;
	g->txlog_file_bytes = 256ull << 20;
	g->cluster_txlog_file_bytes = 16ull << 20;
	g->checkpoint_interval_ms = 30ull * 1000;
	g->synced_mark_interval_ms = 1000;
	g->retention_check_interval_ms = 60ull * 1000;
	g->txlog_retain_bytes = 1ull << 30;
	g->segment_writeback_bytes = 8ull << 20;
	g->segment_writeback_ms = 1000;
	g->fsync_policy = RR_FSYNC_GROUP;
	g->log_level = RR_LOG_INFO;
	g->log_format = RR_LOG_FORMAT_TEXT;
	snprintf(g->log_file, sizeof(g->log_file), "%s", RR_DEFAULT_LOG_FILE);

	rr_topic_defaults_t *t = &cfg->topic_defaults;

	t->partitions = g->writer_threads;
	t->segment_bytes = 1ull << 30;
	t->max_message_bytes = 1ull << 20;
	t->index_interval_bytes = 4096;
	t->time_index_interval_ms = 1000;
	t->encryption_enabled = g->encryption_enabled;
}
