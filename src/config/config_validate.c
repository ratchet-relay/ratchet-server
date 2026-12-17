/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"
#include "ratchet/config/config.h"
#include "ratchet/core/label.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/macros.h"

RR_PRINTF_LIKE(3, 4)
static rr_status_t fail(char *err, size_t err_len, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(err, err_len, fmt, ap);
	va_end(ap);

	return RR_ERR_INVALID;
}

/* "spiffe://" and at least one more byte, then printable ASCII with no space. */
static bool principal_valid(const char *p)
{
	size_t len = strlen(p);

	if (len <= 9 || len >= RR_PRINCIPAL_MAX || strncmp(p, "spiffe://", 9) != 0) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if ((unsigned char) p[i] <= 0x20 || (unsigned char) p[i] >= 0x7f) {
			return false;
		}
	}

	return true;
}

static rr_status_t validate_global(const rr_global_config_t *g, char *err, size_t err_len)
{
	if (g->tls_cert_path[0] == '\0' || g->tls_key_path[0] == '\0' || g->tls_ca_path[0] == '\0') {
		return fail(err, err_len,
		            "mTLS requires tls_cert, tls_key and tls_ca (tls_cert = '%s', tls_key = '%s', "
		            "tls_ca = '%s')",
		            g->tls_cert_path, g->tls_key_path, g->tls_ca_path);
	}

	if (g->listen_port == 0) {
		return fail(err, err_len, "listen_port must be between 1 and 65535 (listen_port = %u)",
		            (unsigned) g->listen_port);
	}

	if (g->client_keepalive_ms != 0 &&
	    (g->client_keepalive_ms < 1000 || g->client_keepalive_ms > 3600u * 1000u)) {
		return fail(err, err_len,
		            "client_keepalive_ms must be 0 or between 1000 and 3600000 "
		            "(client_keepalive_ms = %u)",
		            (unsigned) g->client_keepalive_ms);
	}

	if (g->client_send_buffer_bytes < RR_CLIENT_SEND_BUFFER_MIN ||
	    g->client_send_buffer_bytes > RR_CLIENT_SEND_BUFFER_MAX) {
		return fail(err, err_len,
		            "client_send_buffer_bytes must be between 64KB and 64MB "
		            "(client_send_buffer_bytes = %llu)",
		            (unsigned long long) g->client_send_buffer_bytes);
	}

	if (g->client_send_stall_ms < RR_CLIENT_SEND_STALL_MS_MIN ||
	    g->client_send_stall_ms > RR_CLIENT_SEND_STALL_MS_MAX) {
		return fail(err, err_len,
		            "client_send_stall_ms must be between %u and %u (client_send_stall_ms = %u)",
		            (unsigned) RR_CLIENT_SEND_STALL_MS_MIN, (unsigned) RR_CLIENT_SEND_STALL_MS_MAX,
		            (unsigned) g->client_send_stall_ms);
	}

	if (g->client_max_in_flight < 1u || g->client_max_in_flight > RR_CLIENT_MAX_IN_FLIGHT_MAX) {
		return fail(err, err_len,
		            "client_max_in_flight must be between 1 and %u (client_max_in_flight = %u)",
		            (unsigned) RR_CLIENT_MAX_IN_FLIGHT_MAX, (unsigned) g->client_max_in_flight);
	}

	if (g->client_large_publish_threshold < RR_CLIENT_LARGE_THRESHOLD_MIN ||
	    g->client_large_publish_threshold > RR_CLIENT_LARGE_THRESHOLD_MAX) {
		return fail(err, err_len,
		            "client_large_publish_threshold must be between 1KB and 64KB "
		            "(client_large_publish_threshold = %u)",
		            (unsigned) g->client_large_publish_threshold);
	}

	if (g->client_large_publish_memory != 0 &&
	    g->client_large_publish_memory < RR_CLIENT_LARGE_MEMORY_MIN) {
		return fail(err, err_len,
		            "client_large_publish_memory must be auto or at least 16MB "
		            "(client_large_publish_memory = %llu)",
		            (unsigned long long) g->client_large_publish_memory);
	}

	if (g->shutdown_drain_ms > 600u * 1000u) {
		return fail(err, err_len,
		            "shutdown_drain_ms must be between 0 and 600000 (shutdown_drain_ms = %u)",
		            (unsigned) g->shutdown_drain_ms);
	}

	/* Both ends are a guess: under 100 ms a loaded host may fail a sound handshake. */
	if (g->handshake_timeout_ms < 100 || g->handshake_timeout_ms > 60000) {
		return fail(
		    err, err_len,
		    "handshake_timeout must be between 100 ms and 60 s (handshake_timeout = %llu ms)",
		    (unsigned long long) g->handshake_timeout_ms);
	}

	if (g->max_connections == 0 || g->max_connections > RR_CONNECTIONS_MAX) {
		return fail(err, err_len, "max_connections must be between 1 and %u (max_connections = %u)",
		            (unsigned) RR_CONNECTIONS_MAX, (unsigned) g->max_connections);
	}

	if (g->reserved_monitor_connections > RR_CONNECTIONS_MAX ||
	    g->reserved_admin_connections > RR_CONNECTIONS_MAX ||
	    (uint64_t) g->max_connections + g->reserved_monitor_connections +
	            g->reserved_admin_connections >
	        RR_CONNECTIONS_MAX) {
		return fail(err, err_len,
		            "max_connections plus the reserved connections must be at most %u "
		            "(max_connections = %u, reserved_monitor_connections = %u, "
		            "reserved_admin_connections = %u)",
		            (unsigned) RR_CONNECTIONS_MAX, (unsigned) g->max_connections,
		            (unsigned) g->reserved_monitor_connections,
		            (unsigned) g->reserved_admin_connections);
	}

	if (g->total_allocated_memory != 0 && g->total_allocated_memory < RR_TOTAL_MEMORY_MIN) {
		return fail(err, err_len,
		            "total_allocated_memory must be auto or at least 256 MB "
		            "(total_allocated_memory = %llu)",
		            (unsigned long long) g->total_allocated_memory);
	}

	if (g->total_allocated_memory != 0 && g->total_extension_memory >= g->total_allocated_memory &&
	    g->total_extension_memory != 0) {
		return fail(err, err_len,
		            "total_extension_memory must be smaller than total_allocated_memory "
		            "(total_extension_memory = %llu, total_allocated_memory = %llu)",
		            (unsigned long long) g->total_extension_memory,
		            (unsigned long long) g->total_allocated_memory);
	}

	if (g->admin_principal[0] != '\0' && !principal_valid(g->admin_principal)) {
		return fail(err, err_len,
		            "admin_principal must be a SPIFFE ID of printable characters, at most %u "
		            "bytes (the SPIFFE limit) (admin_principal = '%s', length = %zu)",
		            (unsigned) RR_SPIFFE_ID_MAX, g->admin_principal, strlen(g->admin_principal));
	}

	if (g->network_threads == 0 || g->indexer_threads == 0) {
		return fail(err, err_len,
		            "thread counts must be at least 1 (network_threads = %u, indexer_threads = %u)",
		            (unsigned) g->network_threads, (unsigned) g->indexer_threads);
	}

	/* A guess, measured at W5: today's maximum, when partitions defaulted to writer_threads. */
	if (g->writer_threads > 64u) {
		return fail(err, err_len, "writer_threads must be 0 to 64 (writer_threads = %u)",
		            (unsigned) g->writer_threads);
	}

	if (g->network_threads > RR_NETWORK_THREADS_MAX) {
		return fail(err, err_len, "network_threads must be 1 to %u (network_threads = %u)",
		            (unsigned) RR_NETWORK_THREADS_MAX, (unsigned) g->network_threads);
	}

	if (g->node_connection_threads == 0 || g->node_connection_threads > RR_NET_LINKS_MAX) {
		return fail(err, err_len,
		            "node_connection_threads must be 1 to %u, one loop per link to another node "
		            "(node_connection_threads = %u)",
		            (unsigned) RR_NET_LINKS_MAX, (unsigned) g->node_connection_threads);
	}

	if (g->client_worker_threads == 0 || g->client_worker_threads > RR_CLIENT_WORKER_THREADS_MAX) {
		return fail(err, err_len,
		            "client_worker_threads must be 1 to %u (client_worker_threads = %u)",
		            (unsigned) RR_CLIENT_WORKER_THREADS_MAX, (unsigned) g->client_worker_threads);
	}

	if ((unsigned) g->server_role > (unsigned) RR_ROLE_READ_REPLICA) {
		return fail(err, err_len,
		            "server_role must be standalone, clustered or read_replica "
		            "(server_role = %u)",
		            (unsigned) g->server_role);
	}

	if (g->zone[0] != '\0' && !rr_label_valid(g->zone, strlen(g->zone), RR_ZONE_MAX)) {
		return fail(err, err_len,
		            "zone must be 1 to %u letters, digits, '.', '_' or '-' (the limit is a guess) "
		            "(zone = '%s')",
		            (unsigned) RR_ZONE_MAX, g->zone);
	}

	if (g->tag_count > RR_TAGS_MAX) {
		return fail(err, err_len, "too many tags (tags = %u, at most %u, the limit is a guess)",
		            (unsigned) g->tag_count, (unsigned) RR_TAGS_MAX);
	}

	if (g->peer_queue_bytes < (1ull << 20) || g->peer_queue_bytes > (1ull << 30)) {
		return fail(err, err_len,
		            "peer_queue_bytes must be between 1 MB and 1 GB (peer_queue_bytes = %llu)",
		            (unsigned long long) g->peer_queue_bytes);
	}

	if (g->prepare_hold_timeout_ms < 1000ull || g->prepare_hold_timeout_ms > 3600ull * 1000ull) {
		return fail(err, err_len,
		            "prepare_hold_timeout must be between 1 s and 1 h "
		            "(prepare_hold_timeout = %llu ms)",
		            (unsigned long long) g->prepare_hold_timeout_ms);
	}

	if (g->log_file[0] == '\0') {
		return fail(err, err_len, "log file must not be empty, use %s for standard error (file = )",
		            RR_LOG_FILE_STDERR);
	}

	if ((unsigned) g->log_level > (unsigned) RR_LOG_ERROR) {
		return fail(err, err_len, "unknown logging level (level = %u)", (unsigned) g->log_level);
	}

	if (g->log_format != RR_LOG_FORMAT_TEXT && g->log_format != RR_LOG_FORMAT_JSON) {
		return fail(err, err_len, "unknown logging format (format = %d)", (int) g->log_format);
	}

	if (g->flusher_idle_poll_ms == 0 || g->flusher_idle_poll_ms > 60000) {
		return fail(err, err_len,
		            "flusher_idle_poll_ms must be between 1 and 60000 (flusher_idle_poll_ms = %u)",
		            (unsigned) g->flusher_idle_poll_ms);
	}

	if (g->flusher_queue_entries < 64 || g->flusher_queue_entries > 1048576) {
		return fail(
		    err, err_len,
		    "flusher_queue_entries must be between 64 and 1048576 (flusher_queue_entries = %u)",
		    (unsigned) g->flusher_queue_entries);
	}

	if (g->txlog_file_bytes < (128ull << 20) || g->txlog_file_bytes > (1ull << 30)) {
		return fail(err, err_len,
		            "txlog_file_bytes must be between 128 MB and 1 GB (txlog_file_bytes = %llu)",
		            (unsigned long long) g->txlog_file_bytes);
	}

	if (g->cluster_txlog_file_bytes < (1ull << 20) || g->cluster_txlog_file_bytes > (1ull << 30)) {
		return fail(err, err_len,
		            "cluster_txlog_file_bytes must be between 1 MB and 1 GB "
		            "(cluster_txlog_file_bytes = %llu)",
		            (unsigned long long) g->cluster_txlog_file_bytes);
	}

	if (g->checkpoint_interval_ms < 1000 || g->checkpoint_interval_ms > 3600ull * 1000) {
		return fail(err, err_len,
		            "checkpoint_interval must be between 1s and 1h (checkpoint_interval = %llu ms)",
		            (unsigned long long) g->checkpoint_interval_ms);
	}

	if (g->synced_mark_interval_ms != RR_CONFIG_DURATION_OFF &&
	    g->synced_mark_interval_ms > 3600ull * 1000) {
		return fail(err, err_len,
		            "synced_mark_interval must be off or between 0 and 1h "
		            "(synced_mark_interval = %llu ms)",
		            (unsigned long long) g->synced_mark_interval_ms);
	}

	if (g->retention_check_interval_ms < 1000 || g->retention_check_interval_ms > 3600ull * 1000) {
		return fail(
		    err, err_len,
		    "retention_check_interval must be between 1s and 1h (retention_check_interval = "
		    "%llu ms)",
		    (unsigned long long) g->retention_check_interval_ms);
	}

	if (g->txlog_retain_bytes > (1ull << 40)) {
		return fail(err, err_len,
		            "txlog_retain_bytes must be at most 1 TB (txlog_retain_bytes = %llu)",
		            (unsigned long long) g->txlog_retain_bytes);
	}

	if (g->segment_writeback_bytes != 0 &&
	    (g->segment_writeback_bytes < (1ull << 20) || g->segment_writeback_bytes > (1ull << 30))) {
		return fail(err, err_len,
		            "segment_writeback_bytes must be 0 (off) or between 1 MB and 1 GB "
		            "(segment_writeback_bytes = %llu)",
		            (unsigned long long) g->segment_writeback_bytes);
	}

	if (g->segment_writeback_ms != 0 &&
	    (g->segment_writeback_ms < 100 || g->segment_writeback_ms >= g->checkpoint_interval_ms)) {
		return fail(err, err_len,
		            "segment_writeback_interval must be 0 (off) or between 100ms and below "
		            "checkpoint_interval (segment_writeback_interval = %llu ms, "
		            "checkpoint_interval = %llu ms)",
		            (unsigned long long) g->segment_writeback_ms,
		            (unsigned long long) g->checkpoint_interval_ms);
	}

	if (g->txn_timeout_ms == 0) {
		return fail(err, err_len, "txn_timeout_ms must be above 0 (txn_timeout_ms = 0)");
	}

	if (g->txn_max_bytes == 0 || g->txn_max_bytes > RR_TXN_ENTRY_MAX_BYTES) {
		return fail(err, err_len,
		            "txn_max_bytes must be between 1 and 64 MB (txn_max_bytes = %llu)",
		            (unsigned long long) g->txn_max_bytes);
	}

	if (g->txn_max_messages == 0 || g->txn_max_messages > RR_TXN_MESSAGES_HARD_MAX) {
		return fail(err, err_len,
		            "txn_max_messages must be between 1 and %u (txn_max_messages = %u)",
		            (unsigned) RR_TXN_MESSAGES_HARD_MAX, (unsigned) g->txn_max_messages);
	}

	if (g->txn_staging_bytes < g->txn_max_bytes || g->txn_staging_bytes > (1ull << 40)) {
		return fail(err, err_len,
		            "txn_staging_bytes must be between txn_max_bytes and 1 TB (txn_staging_bytes = "
		            "%llu, txn_max_bytes = %llu)",
		            (unsigned long long) g->txn_staging_bytes,
		            (unsigned long long) g->txn_max_bytes);
	}

	const uint64_t ten_years_ms = 3650ull * 86400ull * 1000ull;

	if (g->prepared_txn_max_age_ms != 0 &&
	    (g->prepared_txn_max_age_ms < 1000 || g->prepared_txn_max_age_ms > ten_years_ms)) {
		return fail(err, err_len,
		            "prepared_txn_max_age must be 0 or between 1 s and 10 years "
		            "(prepared_txn_max_age = %llu ms)",
		            (unsigned long long) g->prepared_txn_max_age_ms);
	}

	if (g->decided_txn_retention_ms < 3600ull * 1000ull ||
	    g->decided_txn_retention_ms > ten_years_ms) {
		return fail(err, err_len,
		            "decided_txn_retention must be between 1 h and 10 years "
		            "(decided_txn_retention = %llu ms)",
		            (unsigned long long) g->decided_txn_retention_ms);
	}

	if (g->prepared_txn_max_count == 0 || g->prepared_txn_max_count > 1000000u) {
		return fail(err, err_len,
		            "prepared_txn_max_count must be between 1 and 1000000 "
		            "(prepared_txn_max_count = %u)",
		            (unsigned) g->prepared_txn_max_count);
	}

	if (g->prepared_txn_max_bytes < g->txn_max_bytes || g->prepared_txn_max_bytes > (1ull << 40)) {
		return fail(err, err_len,
		            "prepared_txn_max_bytes must be between txn_max_bytes and 1 TB "
		            "(prepared_txn_max_bytes = %llu, txn_max_bytes = %llu)",
		            (unsigned long long) g->prepared_txn_max_bytes,
		            (unsigned long long) g->txn_max_bytes);
	}

	if (g->ack_flush_interval_ms < 10 || g->ack_flush_interval_ms > 60ull * 1000ull) {
		return fail(err, err_len,
		            "ack_flush_interval must be between 10 ms and 1 min "
		            "(ack_flush_interval = %llu ms)",
		            (unsigned long long) g->ack_flush_interval_ms);
	}

	if (g->owner_timeout_ms < 1000 || g->owner_timeout_ms > 3600ull * 1000ull) {
		return fail(err, err_len,
		            "owner_timeout must be between 1 s and 1 h (owner_timeout = %llu ms)",
		            (unsigned long long) g->owner_timeout_ms);
	}

	if (g->window_messages < 1 || g->window_messages > 1000000u) {
		return fail(err, err_len,
		            "window_messages must be between 1 and 1000000 (window_messages = %u)",
		            (unsigned) g->window_messages);
	}

	if (g->batch_max_messages < 1 || g->batch_max_messages > RR_CONFIG_BATCH_MESSAGES_MAX ||
	    g->batch_messages < 1 || g->batch_messages > g->batch_max_messages) {
		return fail(err, err_len,
		            "batch_max_messages must be between 1 and %u and batch_messages between 1 and "
		            "batch_max_messages (batch_messages = %u, batch_max_messages = %u)",
		            (unsigned) RR_CONFIG_BATCH_MESSAGES_MAX, (unsigned) g->batch_messages,
		            (unsigned) g->batch_max_messages);
	}

	if (g->batch_max_bytes < 4096u || g->batch_max_bytes > RR_MESSAGE_HARD_MAX_BYTES ||
	    g->batch_bytes < 4096u || g->batch_bytes > g->batch_max_bytes) {
		return fail(
		    err, err_len,
		    "batch_max_bytes must be between 4 KB and 8 MB and batch_bytes between 4 KB and "
		    "batch_max_bytes (batch_bytes = %u, batch_max_bytes = %u)",
		    (unsigned) g->batch_bytes, (unsigned) g->batch_max_bytes);
	}

	if (g->encryption_enabled && g->kek_path[0] == '\0') {
		return fail(err, err_len,
		            "file_encryption_enabled requires kek_path (file_encryption_enabled = true, "
		            "kek_path = '%s')",
		            g->kek_path);
	}

	if (g->fsync_policy != RR_FSYNC_EVERY_COMMIT && g->fsync_policy != RR_FSYNC_GROUP &&
	    g->fsync_policy != RR_FSYNC_INTERVAL) {
		return fail(err, err_len, "unknown fsync_policy (fsync_policy = %d)",
		            (int) g->fsync_policy);
	}

	return RR_OK;
}

static rr_status_t validate_topic_defaults(const rr_global_config_t *g,
                                           const rr_topic_defaults_t *t, char *err, size_t err_len)
{
	if (t->partitions == 0 || t->partitions > RR_TOPIC_PARTITIONS_MAX) {
		return fail(err, err_len,
		            "topic_defaults: partitions must be between 1 and %u (partitions = %u)",
		            (unsigned) RR_TOPIC_PARTITIONS_MAX, (unsigned) t->partitions);
	}

	if (t->max_message_bytes > g->txn_max_bytes) {
		return fail(err, err_len,
		            "topic_defaults: max_message_bytes must not exceed txn_max_bytes "
		            "(max_message_bytes = %llu, txn_max_bytes = %llu)",
		            (unsigned long long) t->max_message_bytes,
		            (unsigned long long) g->txn_max_bytes);
	}

	if (t->segment_bytes < g->segment_bytes_min) {
		return fail(err, err_len,
		            "topic_defaults: segment_bytes must be at least 16 MB (segment_bytes = %llu)",
		            (unsigned long long) t->segment_bytes);
	}

	if (t->segment_bytes == 0 || t->index_interval_bytes == 0 || t->time_index_interval_ms == 0) {
		return fail(
		    err, err_len,
		    "topic_defaults: segment and index intervals must not be 0 (segment_bytes = %llu, "
		    "index_interval_bytes = %u, time_index_interval_ms = %u)",
		    (unsigned long long) t->segment_bytes, (unsigned) t->index_interval_bytes,
		    (unsigned) t->time_index_interval_ms);
	}

	if (t->max_message_bytes == 0 || t->max_message_bytes > RR_MESSAGE_HARD_MAX_BYTES) {
		return fail(
		    err, err_len,
		    "topic_defaults: max_message_bytes must be between 1 and 8 MB (max_message_bytes = "
		    "%llu)",
		    (unsigned long long) t->max_message_bytes);
	}

	if (t->encryption_enabled && !g->encryption_enabled) {
		return fail(err, err_len,
		            "topic_defaults: encryption requires file_encryption_enabled (topic_defaults "
		            "encryption = "
		            "true, file_encryption_enabled = false)");
	}

	return RR_OK;
}

rr_status_t rr_config_validate(const rr_config_t *cfg, char *err, size_t err_len)
{
	rr_status_t st = validate_global(&cfg->global, err, err_len);

	if (st != RR_OK) {
		return st;
	}

	return validate_topic_defaults(&cfg->global, &cfg->topic_defaults, err, err_len);
}
