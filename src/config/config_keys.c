/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stddef.h>
#include <string.h>

#include "config_parse_internal.h"

#define MEMBER_SIZE(type, member) sizeof(((type *) 0)->member)

#define G(sec, key, kind, member)                                                                  \
	{sec,                                                                                          \
	 key,                                                                                          \
	 RR_CFG_TARGET_GLOBAL,                                                                         \
	 kind,                                                                                         \
	 offsetof(rr_global_config_t, member),                                                         \
	 MEMBER_SIZE(rr_global_config_t, member)}

#define T(key, kind, member)                                                                       \
	{"topic_defaults",                                                                             \
	 key,                                                                                          \
	 RR_CFG_TARGET_TOPIC_DEFAULTS,                                                                 \
	 kind,                                                                                         \
	 offsetof(rr_topic_defaults_t, member),                                                        \
	 MEMBER_SIZE(rr_topic_defaults_t, member)}

static const rr_config_key_t keys[] = {
    G("cluster", "peer_queue_bytes", RR_CFG_SIZE, peer_queue_bytes),
    G("cluster", "prepare_hold_timeout", RR_CFG_DURATION_MS, prepare_hold_timeout_ms),
    G("extensions", "extension_path", RR_CFG_STR, extension_path),
    G("extensions", "extension", RR_CFG_EXTENSION, extension_count),
    G("server", "server_role", RR_CFG_ROLE, server_role),
    G("server", "zone", RR_CFG_STR, zone),
    G("server", "tags", RR_CFG_TAGS, tags),
    G("server", "listen_addr", RR_CFG_STR, listen_addr),
    G("server", "listen_port", RR_CFG_U16, listen_port),
    G("server", "accept_clients", RR_CFG_BOOL, accept_clients),
    G("server", "tls_cert", RR_CFG_STR, tls_cert_path),
    G("server", "tls_key", RR_CFG_STR, tls_key_path),
    G("server", "tls_ca", RR_CFG_STR, tls_ca_path),
    G("server", "peer_tls_ca", RR_CFG_STR, peer_tls_ca_path),
    G("server", "max_connections", RR_CFG_U32, max_connections),
    G("server", "reserved_monitor_connections", RR_CFG_U32, reserved_monitor_connections),
    G("server", "reserved_admin_connections", RR_CFG_U32, reserved_admin_connections),
    G("server", "client_keepalive_ms", RR_CFG_U32, client_keepalive_ms),
    G("server", "shutdown_drain_ms", RR_CFG_U32, shutdown_drain_ms),
    G("server", "client_send_buffer_bytes", RR_CFG_SIZE, client_send_buffer_bytes),
    G("server", "client_send_stall_ms", RR_CFG_U32, client_send_stall_ms),
    G("server", "client_max_in_flight", RR_CFG_U32, client_max_in_flight),
    G("server", "client_large_publish_threshold", RR_CFG_SIZE_U32, client_large_publish_threshold),
    G("server", "client_large_publish_memory", RR_CFG_SIZE_AUTO, client_large_publish_memory),
    G("server", "handshake_timeout", RR_CFG_DURATION_MS, handshake_timeout_ms),
    G("server", "pid_file", RR_CFG_STR, pid_file),
    G("server", "total_allocated_memory", RR_CFG_SIZE_AUTO, total_allocated_memory),
    G("server", "total_extension_memory", RR_CFG_SIZE_AUTO, total_extension_memory),
    G("security", "admin_principal", RR_CFG_STR, admin_principal),
    G("resources", "network_threads", RR_CFG_U32, network_threads),
    G("resources", "node_connection_threads", RR_CFG_U32, node_connection_threads),
    G("resources", "client_worker_threads", RR_CFG_U32, client_worker_threads),
    G("resources", "writer_threads", RR_CFG_U32, writer_threads),
    G("resources", "indexer_threads", RR_CFG_U32, indexer_threads),
    G("resources", "pin_threads", RR_CFG_BOOL, pin_threads),
    G("storage", "data_dir", RR_CFG_STR, data_dir),
    G("storage", "txlog_dir", RR_CFG_STR, txlog_dir),
    G("storage", "fsync_policy", RR_CFG_FSYNC, fsync_policy),
    G("storage", "group_commit_max_delay_us", RR_CFG_U32, group_commit_max_delay_us),
    G("storage", "flusher_idle_poll_ms", RR_CFG_U32, flusher_idle_poll_ms),
    G("storage", "flusher_queue_entries", RR_CFG_U32, flusher_queue_entries),
    G("storage", "txlog_file_bytes", RR_CFG_SIZE, txlog_file_bytes),
    G("storage", "cluster_txlog_file_bytes", RR_CFG_SIZE, cluster_txlog_file_bytes),
    G("storage", "checkpoint_interval", RR_CFG_DURATION_MS, checkpoint_interval_ms),
    G("storage", "synced_mark_interval", RR_CFG_DURATION_OFF, synced_mark_interval_ms),
    G("storage", "retention_check_interval", RR_CFG_DURATION_MS, retention_check_interval_ms),
    G("storage", "txlog_retain_bytes", RR_CFG_SIZE, txlog_retain_bytes),
    G("storage", "segment_writeback_bytes", RR_CFG_SIZE, segment_writeback_bytes),
    G("storage", "segment_writeback_interval", RR_CFG_DURATION_MS, segment_writeback_ms),
    G("security", "file_encryption_enabled", RR_CFG_BOOL, encryption_enabled),
    G("security", "kek_path", RR_CFG_STR, kek_path),
    G("transactions", "txn_timeout_ms", RR_CFG_U32, txn_timeout_ms),
    G("transactions", "txn_max_bytes", RR_CFG_SIZE, txn_max_bytes),
    G("transactions", "txn_max_messages", RR_CFG_U32, txn_max_messages),
    G("transactions", "txn_staging_bytes", RR_CFG_SIZE, txn_staging_bytes),
    G("transactions", "prepared_txn_max_age", RR_CFG_DURATION_MS, prepared_txn_max_age_ms),
    G("transactions", "decided_txn_retention", RR_CFG_DURATION_MS, decided_txn_retention_ms),
    G("transactions", "prepared_txn_max_count", RR_CFG_U32, prepared_txn_max_count),
    G("transactions", "prepared_txn_max_bytes", RR_CFG_SIZE, prepared_txn_max_bytes),
    G("consume", "ack_flush_interval", RR_CFG_DURATION_MS, ack_flush_interval_ms),
    G("consume", "owner_timeout", RR_CFG_DURATION_MS, owner_timeout_ms),
    G("consume", "window_messages", RR_CFG_U32, window_messages),
    G("consume", "batch_messages", RR_CFG_U32, batch_messages),
    G("consume", "batch_max_messages", RR_CFG_U32, batch_max_messages),
    G("consume", "batch_bytes", RR_CFG_SIZE_U32, batch_bytes),
    G("consume", "batch_max_bytes", RR_CFG_SIZE_U32, batch_max_bytes),
    G("logging", "level", RR_CFG_LOGLEVEL, log_level),
    G("logging", "format", RR_CFG_LOGFORMAT, log_format),
    G("logging", "file", RR_CFG_STR, log_file),
    T("partitions", RR_CFG_U32, partitions),
    T("segment_bytes", RR_CFG_SIZE, segment_bytes),
    T("retention", RR_CFG_DURATION_MS, retention_ms),
    T("retention_bytes", RR_CFG_SIZE, retention_bytes),
    T("max_message_bytes", RR_CFG_SIZE, max_message_bytes),
    T("index_interval_bytes", RR_CFG_SIZE_U32, index_interval_bytes),
    T("time_index_interval_ms", RR_CFG_U32, time_index_interval_ms),
    T("encryption", RR_CFG_BOOL, encryption_enabled),
};

#define KEY_COUNT (sizeof(keys) / sizeof(keys[0]))

size_t rr_config_key_count(void)
{
	return KEY_COUNT;
}

bool rr_config_key_name(size_t index, const char **section, const char **name)
{
	if (index >= KEY_COUNT) {
		return false;
	}

	*section = keys[index].section;
	*name = keys[index].name;
	return true;
}

bool rr_config_is_section(const char *name)
{
	for (size_t i = 0; i < KEY_COUNT; i++) {
		if (strcmp(keys[i].section, name) == 0) {
			return true;
		}
	}

	return false;
}

const rr_config_key_t *rr_config_find_key(const char *section, const char *name)
{
	for (size_t i = 0; i < KEY_COUNT; i++) {
		if (strcmp(keys[i].section, section) == 0 && strcmp(keys[i].name, name) == 0) {
			return &keys[i];
		}
	}

	return NULL;
}

static rr_status_t parse_fsync(const char *value, rr_fsync_policy_t *out)
{
	if (strcmp(value, "every_commit") == 0) {
		*out = RR_FSYNC_EVERY_COMMIT;
	} else if (strcmp(value, "group") == 0) {
		*out = RR_FSYNC_GROUP;
	} else if (strcmp(value, "interval") == 0) {
		*out = RR_FSYNC_INTERVAL;
	} else {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

const char *rr_server_role_name(rr_server_role_t role)
{
	switch (role) {
		case RR_ROLE_STANDALONE:
			return "standalone";
		case RR_ROLE_CLUSTERED:
			return "clustered";
		case RR_ROLE_READ_REPLICA:
			return "read_replica";
		default:
			return "unknown";
	}
}

static rr_status_t parse_role(const char *value, rr_server_role_t *out)
{
	if (strcmp(value, "standalone") == 0) {
		*out = RR_ROLE_STANDALONE;
	} else if (strcmp(value, "clustered") == 0) {
		*out = RR_ROLE_CLUSTERED;
	} else if (strcmp(value, "read_replica") == 0) {
		*out = RR_ROLE_READ_REPLICA;
	} else {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static rr_status_t store_number(const rr_config_key_t *key, uint8_t *dst, uint64_t v)
{
	if (key->kind == RR_CFG_U16) {
		uint16_t x = (uint16_t) v;

		if (v > UINT16_MAX) {
			return RR_ERR_INVALID;
		}

		memcpy(dst, &x, sizeof(x));
	} else if (key->kind == RR_CFG_U32 || key->kind == RR_CFG_SIZE_U32) {
		uint32_t x = (uint32_t) v;

		if (v > UINT32_MAX) {
			return RR_ERR_INVALID;
		}

		memcpy(dst, &x, sizeof(x));
	} else {
		memcpy(dst, &v, sizeof(v));
	}

	return RR_OK;
}

static rr_status_t set_string(const rr_config_key_t *key, uint8_t *dst, const char *value)
{
	size_t len = strlen(value);

	if (len >= key->cap) {
		return RR_ERR_INVALID;
	}

	memcpy(dst, value, len + 1);
	return RR_OK;
}

rr_status_t rr_config_set_value(const rr_config_key_t *key, rr_config_t *cfg, const char *value,
                                char *why, size_t why_cap)
{
	void *base =
	    key->target == RR_CFG_TARGET_GLOBAL ? (void *) &cfg->global : (void *) &cfg->topic_defaults;
	uint8_t *dst = (uint8_t *) base + key->offset;
	uint64_t v = 0;
	rr_status_t st;

	why[0] = '\0';

	if (key->kind == RR_CFG_STR) {
		return set_string(key, dst, value);
	}

	if (key->kind == RR_CFG_BOOL) {
		bool b;

		st = rr_config_parse_bool(value, &b);

		if (st == RR_OK) {
			memcpy(dst, &b, sizeof(b));
		}

		return st;
	}

	if (key->kind == RR_CFG_ROLE) {
		rr_server_role_t role;

		st = parse_role(value, &role);

		if (st == RR_OK) {
			memcpy(dst, &role, sizeof(role));
		}

		return st;
	}

	if (key->kind == RR_CFG_TAGS) {
		rr_global_config_t *g = &cfg->global;

		return rr_config_parse_tags(value, g->tags, &g->tag_count, why, why_cap);
	}

	if (key->kind == RR_CFG_EXTENSION) {
		rr_global_config_t *g = &cfg->global;

		return rr_config_add_extension(value, g->extensions, &g->extension_count);
	}

	if (key->kind == RR_CFG_FSYNC) {
		rr_fsync_policy_t p;

		st = parse_fsync(value, &p);

		if (st == RR_OK) {
			memcpy(dst, &p, sizeof(p));
		}

		return st;
	}

	if (key->kind == RR_CFG_LOGLEVEL) {
		rr_log_level_t lv;

		st = rr_log_level_parse(value, &lv);

		if (st == RR_OK) {
			memcpy(dst, &lv, sizeof(lv));
		}

		return st;
	}

	if (key->kind == RR_CFG_LOGFORMAT) {
		rr_log_format_t lf;

		st = rr_log_format_parse(value, &lf);

		if (st == RR_OK) {
			memcpy(dst, &lf, sizeof(lf));
		}

		return st;
	}

	if (key->kind == RR_CFG_SIZE_AUTO) {
		if (strcmp(value, "auto") == 0) {
			v = 0;
			st = RR_OK;
		} else {
			st = rr_config_parse_size(value, &v);

			if (st == RR_OK && v == 0) {
				st = RR_ERR_INVALID;
			}
		}
	} else if (key->kind == RR_CFG_SIZE || key->kind == RR_CFG_SIZE_U32) {
		st = rr_config_parse_size(value, &v);
	} else if (key->kind == RR_CFG_DURATION_MS) {
		st = rr_config_parse_duration_ms(value, &v);
	} else if (key->kind == RR_CFG_DURATION_OFF) {
		v = RR_CONFIG_DURATION_OFF;
		st = strcmp(value, "off") == 0 ? RR_OK : rr_config_parse_duration_ms(value, &v);
	} else {
		st = rr_config_parse_u64(value, &v);
	}

	return st == RR_OK ? store_number(key, dst, v) : st;
}
