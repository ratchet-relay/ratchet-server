/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/config/config_diff.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/logfile.h"
#include "ratchet/server/server.h"
#include "server_client_internal.h"
#include "server_extload_internal.h"
#include "server_state_internal.h"

/* The most changes one reload lists: every key of the file plus every [ext.<name>] item. */
#define CHANGES_MAX 512u

typedef enum reload_result {
	RELOAD_APPLIED,
	RELOAD_RESTART, /* cannot change at run time: the running value stays */
	RELOAD_FAILED   /* could not be applied now: the running value stays */
} reload_result_t;

typedef reload_result_t (*apply_fn)(struct rr_server *srv, const rr_config_t *cand);

static reload_result_t apply_log_level(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.log_level = cand->global.log_level;
	rr_log_set_level(cand->global.log_level);
	return RELOAD_APPLIED;
}

static reload_result_t apply_log_format(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.log_format = cand->global.log_format;
	rr_log_set_format(cand->global.log_format);
	return RELOAD_APPLIED;
}

/* A switch to or from standard error cannot be done: that descriptor is the log. */
static reload_result_t apply_log_file(struct rr_server *srv, const rr_config_t *cand)
{
	const char *next = cand->global.log_file;

	if (rr_logfile_path() == NULL || strcmp(next, RR_LOG_FILE_STDERR) == 0) {
		RR_LOG_WARN("reload: the log file changes between a file and standard error: needs a "
		            "restart, the running value stays (file = %s)",
		            srv->cfg.global.log_file);
		return RELOAD_RESTART;
	}

	rr_status_t st = rr_logfile_open(next);

	if (st != RR_OK) {
		RR_LOG_ERROR("reload: cannot open the new log file, the old file stays in use, status %d "
		             "(file = %s)",
		             (int) st, next);
		return RELOAD_FAILED;
	}

	snprintf(srv->cfg.global.log_file, sizeof(srv->cfg.global.log_file), "%s", next);
	return RELOAD_APPLIED;
}

static reload_result_t apply_checkpoint_interval(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.checkpoint_interval_ms = cand->global.checkpoint_interval_ms;
	return RELOAD_APPLIED;
}

static reload_result_t apply_retention_check(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.retention_check_interval_ms = cand->global.retention_check_interval_ms;
	return RELOAD_APPLIED;
}

static reload_result_t apply_retain_bytes(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.txlog_retain_bytes = cand->global.txlog_retain_bytes;
	return RELOAD_APPLIED;
}

static reload_result_t apply_writeback_bytes(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.segment_writeback_bytes = cand->global.segment_writeback_bytes;

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_apply_writeback_set_bytes(g->replay.apply, cand->global.segment_writeback_bytes);
	}

	return RELOAD_APPLIED;
}

static reload_result_t apply_writeback_interval(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.segment_writeback_ms = cand->global.segment_writeback_ms;
	return RELOAD_APPLIED;
}

static reload_result_t apply_staging_bytes(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.txn_staging_bytes = cand->global.txn_staging_bytes;
	return RELOAD_APPLIED;
}

static reload_result_t apply_prepared_age(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.prepared_txn_max_age_ms = cand->global.prepared_txn_max_age_ms;
	return RELOAD_APPLIED;
}

static reload_result_t apply_decided_retention(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.decided_txn_retention_ms = cand->global.decided_txn_retention_ms;

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_apply_set_decided_retention(g->replay.apply,
		                               cand->global.decided_txn_retention_ms * 1000ull);
	}

	return RELOAD_APPLIED;
}

static reload_result_t apply_prepared_count(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.prepared_txn_max_count = cand->global.prepared_txn_max_count;
	return RELOAD_APPLIED;
}

static reload_result_t apply_prepared_bytes(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.prepared_txn_max_bytes = cand->global.prepared_txn_max_bytes;
	return RELOAD_APPLIED;
}

static reload_result_t apply_admin_principal(struct rr_server *srv, const rr_config_t *cand)
{
	snprintf(srv->cfg.global.admin_principal, sizeof(srv->cfg.global.admin_principal), "%s",
	         cand->global.admin_principal);
	return RELOAD_APPLIED;
}

/*
 * One call loads all four files, so the first key that changed does the work and the others see
 * the result. A set of files that does not load leaves the old set in use and the old paths in the
 * settings, so the next reload tries again.
 */
static reload_result_t apply_tls(struct rr_server *srv, const rr_config_t *cand)
{
	const rr_global_config_t *n = &cand->global;
	rr_global_config_t *g = &srv->cfg.global;

	if (srv->reload_tls != 0) {
		return srv->reload_tls == 1 ? RELOAD_APPLIED : RELOAD_FAILED;
	}

	if (srv->net != NULL) {
		rr_status_t st = rr_net_peers_reload_tls(srv->net, n->tls_cert_path, n->tls_key_path,
		                                         n->tls_ca_path, n->peer_tls_ca_path);

		if (st != RR_OK) {
			RR_LOG_ERROR("reload: cannot load the new TLS files, the old files stay in use, "
			             "status %d (tls_cert = %s, tls_key = %s, tls_ca = %s, peer_tls_ca = %s)",
			             (int) st, n->tls_cert_path, n->tls_key_path, n->tls_ca_path,
			             n->peer_tls_ca_path);
			srv->reload_tls = 2;
			return RELOAD_FAILED;
		}
	}

	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), "%s", n->tls_cert_path);
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), "%s", n->tls_key_path);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), "%s", n->tls_ca_path);
	snprintf(g->peer_tls_ca_path, sizeof(g->peer_tls_ca_path), "%s", n->peer_tls_ca_path);
	srv->reload_tls = 1;
	RR_LOG_INFO("reload: the new TLS files are in use for new connections, open connections keep "
	            "theirs");
	return RELOAD_APPLIED;
}

static reload_result_t apply_extensions(struct rr_server *srv, const rr_config_t *cand)
{
	switch (rr_srvext_reload(srv, cand)) {
		case RR_SRVEXT_APPLIED:
			return RELOAD_APPLIED;
		case RR_SRVEXT_RESTART:
			return RELOAD_RESTART;
		default:
			return RELOAD_FAILED;
	}
}

/* The defaults of a topic made later. A topic that exists keeps the values of its own entry. */
static reload_result_t apply_topic_defaults(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.topic_defaults.partitions = cand->topic_defaults.partitions;
	srv->cfg.topic_defaults.segment_bytes = cand->topic_defaults.segment_bytes;
	srv->cfg.topic_defaults.retention_ms = cand->topic_defaults.retention_ms;
	srv->cfg.topic_defaults.max_message_bytes = cand->topic_defaults.max_message_bytes;
	return RELOAD_APPLIED;
}

/* The key is loaded at the start only: without it a default of encrypted refuses every create. */
static reload_result_t apply_topic_encryption(struct rr_server *srv, const rr_config_t *cand)
{
	if (cand->topic_defaults.encryption_enabled && !srv->has_kek) {
		RR_LOG_WARN("reload: [topic_defaults] encryption = true needs file_encryption_enabled, "
		            "which needs a restart: the running value stays (file_encryption_enabled = "
		            "%s)",
		            srv->cfg.global.encryption_enabled ? "true" : "false");
		return RELOAD_RESTART;
	}

	srv->cfg.topic_defaults.encryption_enabled = cand->topic_defaults.encryption_enabled;
	return RELOAD_APPLIED;
}

/* Push the client-thread settings of srv->cfg to the network layer. */
static void push_client_limits(struct rr_server *srv)
{
	const rr_global_config_t *g = &srv->cfg.global;
	rr_net_client_limits_t lim = {g->client_keepalive_ms,
	                              g->max_connections,
	                              (uint32_t) g->txn_max_bytes,
	                              g->txn_max_messages,
	                              g->txn_timeout_ms,
	                              !g->accept_clients,
	                              g->reserved_monitor_connections,
	                              g->reserved_admin_connections,
	                              g->client_max_in_flight};

	atomic_store(&srv->cl_max, rr_srvcl_queue_max(g));
	rr_net_peers_set_client_limits(srv->net, &lim);
}

/* The slot table has the size of the three start counts: a larger value needs a restart. */
static reload_result_t apply_count(struct rr_server *srv, uint32_t cand, uint32_t start,
                                   uint32_t *field, const char *name)
{
	if (cand > start) {
		RR_LOG_WARN("reload: [server] %s = %u is above the %u of the start: needs a restart, the "
		            "running value stays",
		            name, (unsigned) cand, (unsigned) start);
		return RELOAD_RESTART;
	}

	*field = cand;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

static reload_result_t apply_max_connections(struct rr_server *srv, const rr_config_t *cand)
{
	return apply_count(srv, cand->global.max_connections, srv->cl_cap,
	                   &srv->cfg.global.max_connections, "max_connections");
}

static reload_result_t apply_reserved_monitor(struct rr_server *srv, const rr_config_t *cand)
{
	return apply_count(srv, cand->global.reserved_monitor_connections, srv->cl_cap_monitor,
	                   &srv->cfg.global.reserved_monitor_connections,
	                   "reserved_monitor_connections");
}

static reload_result_t apply_reserved_admin(struct rr_server *srv, const rr_config_t *cand)
{
	return apply_count(srv, cand->global.reserved_admin_connections, srv->cl_cap_admin,
	                   &srv->cfg.global.reserved_admin_connections, "reserved_admin_connections");
}

static reload_result_t apply_keepalive(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.client_keepalive_ms = cand->global.client_keepalive_ms;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

static reload_result_t apply_max_in_flight(struct rr_server *srv, const rr_config_t *cand)
{
	if (!rr_srvcl_memory_fits(&srv->cfg.global, cand->global.client_max_in_flight)) {
		RR_LOG_WARN("reload: [server] client_max_in_flight = %u does not fit the memory: the "
		            "running value %u stays",
		            (unsigned) cand->global.client_max_in_flight,
		            (unsigned) srv->cfg.global.client_max_in_flight);
		return RELOAD_FAILED;
	}

	srv->cfg.global.client_max_in_flight = cand->global.client_max_in_flight;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

static reload_result_t apply_handshake_timeout(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.handshake_timeout_ms = cand->global.handshake_timeout_ms;

	if (srv->net != NULL) {
		rr_net_peers_set_handshake_timeout(srv->net,
		                                   (uint32_t) srv->cfg.global.handshake_timeout_ms);
	}

	return RELOAD_APPLIED;
}

static reload_result_t apply_accept_clients(struct rr_server *srv, const rr_config_t *cand)
{
	bool was = srv->cfg.global.accept_clients;

	srv->cfg.global.accept_clients = cand->global.accept_clients;
	push_client_limits(srv);

	if (was && !cand->global.accept_clients) {
		RR_LOG_WARN(
		    "reload: [server] accept_clients = false: open client connections without admin "
		    "or monitor are closed, new ones are refused");
	}

	return RELOAD_APPLIED;
}

static reload_result_t apply_txn_max_bytes(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.txn_max_bytes = cand->global.txn_max_bytes;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

static reload_result_t apply_txn_max_messages(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.txn_max_messages = cand->global.txn_max_messages;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

static reload_result_t apply_txn_timeout(struct rr_server *srv, const rr_config_t *cand)
{
	srv->cfg.global.txn_timeout_ms = cand->global.txn_timeout_ms;
	push_client_limits(srv);
	return RELOAD_APPLIED;
}

#define CONSUME_APPLY(fn, field)                                                                   \
	static reload_result_t fn(struct rr_server *srv, const rr_config_t *cand)                      \
	{                                                                                              \
		srv->cfg.global.field = cand->global.field;                                                \
		return RELOAD_APPLIED;                                                                     \
	}

CONSUME_APPLY(apply_ack_flush, ack_flush_interval_ms)
CONSUME_APPLY(apply_owner_timeout, owner_timeout_ms)
CONSUME_APPLY(apply_window, window_messages)
CONSUME_APPLY(apply_batch_messages, batch_messages)
CONSUME_APPLY(apply_batch_max_messages, batch_max_messages)
CONSUME_APPLY(apply_batch_bytes, batch_bytes)
CONSUME_APPLY(apply_batch_max_bytes, batch_max_bytes)

static const struct {
	const char *section;
	const char *name;
	apply_fn fn;
} handlers[] = {
    {"logging", "level", apply_log_level},
    {"logging", "format", apply_log_format},
    {"logging", "file", apply_log_file},
    {"storage", "checkpoint_interval", apply_checkpoint_interval},
    {"storage", "retention_check_interval", apply_retention_check},
    {"storage", "txlog_retain_bytes", apply_retain_bytes},
    {"storage", "segment_writeback_bytes", apply_writeback_bytes},
    {"storage", "segment_writeback_interval", apply_writeback_interval},
    {"transactions", "txn_staging_bytes", apply_staging_bytes},
    {"transactions", "prepared_txn_max_age", apply_prepared_age},
    {"transactions", "decided_txn_retention", apply_decided_retention},
    {"transactions", "prepared_txn_max_count", apply_prepared_count},
    {"transactions", "prepared_txn_max_bytes", apply_prepared_bytes},
    {"server", "max_connections", apply_max_connections},
    {"server", "reserved_monitor_connections", apply_reserved_monitor},
    {"server", "reserved_admin_connections", apply_reserved_admin},
    {"server", "client_keepalive_ms", apply_keepalive},
    {"server", "handshake_timeout", apply_handshake_timeout},
    {"server", "client_max_in_flight", apply_max_in_flight},
    {"server", "accept_clients", apply_accept_clients},
    {"transactions", "txn_max_bytes", apply_txn_max_bytes},
    {"transactions", "txn_max_messages", apply_txn_max_messages},
    {"transactions", "txn_timeout_ms", apply_txn_timeout},
    {"consume", "ack_flush_interval", apply_ack_flush},
    {"consume", "owner_timeout", apply_owner_timeout},
    {"consume", "window_messages", apply_window},
    {"consume", "batch_messages", apply_batch_messages},
    {"consume", "batch_max_messages", apply_batch_max_messages},
    {"consume", "batch_bytes", apply_batch_bytes},
    {"consume", "batch_max_bytes", apply_batch_max_bytes},
    {"security", "admin_principal", apply_admin_principal},
    {"extensions", "extension", apply_extensions},
    {"server", "tls_cert", apply_tls},
    {"server", "tls_key", apply_tls},
    {"server", "tls_ca", apply_tls},
    {"server", "peer_tls_ca", apply_tls},
    {"topic_defaults", "partitions", apply_topic_defaults},
    {"topic_defaults", "segment_bytes", apply_topic_defaults},
    {"topic_defaults", "retention", apply_topic_defaults},
    {"topic_defaults", "max_message_bytes", apply_topic_defaults},
    {"topic_defaults", "encryption", apply_topic_encryption},
};

static apply_fn find_handler(const char *section, const char *name)
{
	for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
		if (strcmp(handlers[i].section, section) == 0 && strcmp(handlers[i].name, name) == 0) {
			return handlers[i].fn;
		}
	}

	return NULL;
}

int rr_server_reload_handles(const char *section, const char *name)
{
	return find_handler(section, name) != NULL;
}

void rr_server_request_reload(rr_server_t *srv)
{
	atomic_store(&srv->reload_requested, true);

	if (rr_mutex_lock(&srv->wake_mu) != RR_OK) {
		return;
	}

	srv->wake_ready = true;

	rr_status_t st = rr_cond_signal(&srv->wake_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&srv->wake_mu);
	RR_UNUSED(st);
}

static void reopen_log_file(void)
{
	const char *path = rr_logfile_path();

	if (path == NULL) {
		return;
	}

	rr_status_t st = rr_logfile_reopen();

	if (st == RR_OK) {
		RR_LOG_INFO("reload: log file opened again (file = %s)", path);
	} else {
		RR_LOG_ERROR("reload: cannot open the log file again, the old file stays in use, status "
		             "%d (file = %s)",
		             (int) st, path);
	}
}

#define RES_NONE (-1)

static uint32_t ext_section_at(const rr_config_t *cfg, const char *name)
{
	uint32_t i = 0;

	while (i < cfg->ext_section_count && strcmp(cfg->ext_sections[i].name, name) != 0) {
		i++;
	}

	return i;
}

static uint32_t ext_item_at(const rr_ext_section_config_t *sec, const char *key)
{
	uint32_t i = 0;

	while (i < sec->count && strcmp(sec->items[i].key, key) != 0) {
		i++;
	}

	return i;
}

/* Whether cand has these items of [ext.<ext>] and the running config has room for them. */
static bool ext_items_fit(const struct rr_server *srv, const rr_config_t *cand, const char *ext,
                          const rr_ext_setting_change_item_t *items, size_t count)
{
	uint32_t c = ext_section_at(cand, ext);
	uint32_t r = ext_section_at(&srv->cfg, ext);
	bool held = r < srv->cfg.ext_section_count;

	if (c == cand->ext_section_count || (!held && r == RR_EXTENSIONS_MAX)) {
		return false;
	}

	const rr_ext_section_config_t *from = &cand->ext_sections[c];
	const rr_ext_section_config_t *to = &srv->cfg.ext_sections[r];
	size_t total = held ? to->count : 0;

	for (size_t k = 0; k < count; k++) {
		if (ext_item_at(from, items[k].key) == from->count) {
			return false;
		}

		total += !held || ext_item_at(to, items[k].key) == to->count;
	}

	return total <= RR_EXT_ITEMS_MAX;
}

/* Keep the applied items in the running config. The caller checked ext_items_fit. */
static void ext_items_store(struct rr_server *srv, const rr_config_t *cand, const char *ext,
                            const rr_ext_setting_change_item_t *items, size_t count)
{
	const rr_ext_section_config_t *from = &cand->ext_sections[ext_section_at(cand, ext)];
	uint32_t r = ext_section_at(&srv->cfg, ext);
	rr_ext_section_config_t *to = &srv->cfg.ext_sections[r];

	if (r == srv->cfg.ext_section_count) {
		memcpy(to->name, from->name, sizeof(to->name));
		to->line = from->line;
		to->count = 0;
		srv->cfg.ext_section_count++;
	}

	for (size_t k = 0; k < count; k++) {
		uint32_t j = ext_item_at(to, items[k].key);

		if (j == to->count) {
			to->count++;
		}

		to->items[j] = from->items[ext_item_at(from, items[k].key)];
	}
}

/*
 * The live items of [ext.<name>] are applied per extension, all or nothing. res[i] stays RES_NONE
 * for every other change. A removed item (new value empty) cannot go back to its default here.
 * An applied item is kept in the running config, so the next reload compares with it.
 */
static void apply_ext_settings(struct rr_server *srv, const rr_config_t *cand,
                               const rr_config_change_t *chg, size_t n, int *res)
{
	bool visited[CHANGES_MAX] = {false};

	for (size_t i = 0; i < n; i++) {
		res[i] = RES_NONE;
	}

	for (size_t i = 0; srv->ext != NULL && i < n; i++) {
		if (visited[i] || strncmp(chg[i].section, "ext.", 4) != 0) {
			continue;
		}

		const char *ext = chg[i].section + 4;
		rr_ext_setting_change_item_t items[RR_EXT_SETTINGS_MAX];
		size_t at[RR_EXT_SETTINGS_MAX];
		size_t count = 0;
		bool bad = false;

		for (size_t j = i; j < n; j++) {
			if (visited[j] || strcmp(chg[j].section, chg[i].section) != 0) {
				continue;
			}

			visited[j] = true;

			rr_ext_setting_change_t cls =
			    chg[j].new_value[0] == '\0'
			        ? RR_EXT_SETTING_CHANGE_RESTART
			        : rr_ext_setting_change(*srv->ext, ext, chg[j].name, chg[j].new_value,
			                                srv->cfg.global.datadir);

			if (cls == RR_EXT_SETTING_CHANGE_INVALID) {
				RR_LOG_ERROR("reload: invalid value, the settings of the extension stay "
				             "([%s] %s)",
				             chg[j].section, chg[j].name);
				res[j] = RELOAD_FAILED;
				bad = true;
			} else if (cls == RR_EXT_SETTING_CHANGE_LIVE && count < RR_EXT_SETTINGS_MAX) {
				items[count].key = chg[j].name;
				items[count].old_value = chg[j].old_value;
				items[count].new_value = chg[j].new_value;
				at[count++] = j;
			}
		}

		rr_status_t st = RR_ERR_INVALID;
		bool room = true;

		if (!bad && count > 0) {
			room = ext_items_fit(srv, cand, ext, items, count);
		}

		if (!bad && count > 0 && room) {
			st = rr_ext_settings_apply(*srv->ext, ext, items, count, srv->cfg.global.datadir);
		}

		if (st == RR_OK) {
			ext_items_store(srv, cand, ext, items, count);
		}

		for (size_t k = 0; count > 0 && k < count; k++) {
			res[at[k]] = st == RR_OK ? RELOAD_APPLIED : RELOAD_FAILED;

			if (st == RR_OK) {
				RR_LOG_INFO("reload: [%s] %s changed", chg[at[k]].section, chg[at[k]].name);
			} else if (bad) {
				RR_LOG_WARN("reload: [%s] %s not applied: another value of the extension is "
				            "invalid",
				            chg[at[k]].section, chg[at[k]].name);
			} else if (!room) {
				RR_LOG_ERROR("reload: [%s] %s not applied, the old value stays: the running "
				             "settings have no room for it (at most %u extensions with %u items "
				             "each)",
				             chg[at[k]].section, chg[at[k]].name, (unsigned) RR_EXTENSIONS_MAX,
				             (unsigned) RR_EXT_ITEMS_MAX);
			} else {
				RR_LOG_ERROR("reload: [%s] %s not applied, the old value stays (status = %d)",
				             chg[at[k]].section, chg[at[k]].name, (int) st);
			}
		}
	}
}

/* Apply the changes of cand that can change at run time, and report the others. */
static void apply_changes(struct rr_server *srv, const rr_config_t *cand,
                          const rr_config_change_t *chg, size_t n)
{
	size_t applied = 0;
	size_t restart = 0;
	size_t failed = 0;

	int ext_res[CHANGES_MAX];

	srv->reload_tls = 0;
	apply_ext_settings(srv, cand, chg, n, ext_res);

	for (size_t i = 0; i < n; i++) {
		apply_fn fn =
		    chg[i].cls == RR_RELOAD_LIVE ? find_handler(chg[i].section, chg[i].name) : NULL;
		reload_result_t res = RELOAD_RESTART;

		if (ext_res[i] != RES_NONE) {
			res = (reload_result_t) ext_res[i];
		} else if (chg[i].cls == RR_RELOAD_LIVE && fn == NULL) {
			RR_LOG_ERROR("reload: no code applies [%s] %s, the running value stays "
			             "(old = %s, new = %s)",
			             chg[i].section, chg[i].name, chg[i].old_value, chg[i].new_value);
			res = RELOAD_FAILED;
		} else if (chg[i].cls == RR_RELOAD_RESTART) {
			RR_LOG_WARN("reload: [%s] %s changed from '%s' to '%s': needs a restart, the running "
			            "value stays",
			            chg[i].section, chg[i].name, chg[i].old_value, chg[i].new_value);
		} else if (fn != NULL) {
			res = fn(srv, cand);

			if (res == RELOAD_APPLIED) {
				RR_LOG_INFO("reload: [%s] %s changed from '%s' to '%s'", chg[i].section,
				            chg[i].name, chg[i].old_value, chg[i].new_value);
			}
		}

		applied += res == RELOAD_APPLIED;
		restart += res == RELOAD_RESTART;
		failed += res == RELOAD_FAILED;
	}

	RR_LOG_INFO("reload done: %u setting(s) applied, %u need a restart, %u failed",
	            (unsigned) applied, (unsigned) restart, (unsigned) failed);
}

static void reload_now(struct rr_server *srv)
{
	char err[256];
	rr_config_t *cand = RR_NEW(RR_MEM_CONFIG, rr_config_t);
	rr_config_change_t *chg = rr_alloc(RR_MEM_CONFIG, CHANGES_MAX * sizeof(*chg));

	if (cand == NULL || chg == NULL) {
		RR_LOG_ERROR("reload: out of memory, the running settings are unchanged");
		rr_free(cand);
		rr_free(chg);
		return;
	}

	reopen_log_file();
	rr_config_defaults(cand);

	rr_status_t st = rr_config_load(cand, srv->cfg.global.datadir, srv->cfg.global.config_path, err,
	                                sizeof(err));

	if (st == RR_OK) {
		st = rr_config_validate(cand, err, sizeof(err));
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("reload failed, the running settings are unchanged: %s (config file = %s)",
		             err, srv->cfg.global.config_path);
	} else {
		size_t n = rr_config_diff(&srv->cfg, cand, chg, CHANGES_MAX);

		if (n == 0) {
			RR_LOG_INFO("reload: the config file has no changes (config file = %s)",
			            srv->cfg.global.config_path);
		} else {
			apply_changes(srv, cand, chg, n > CHANGES_MAX ? CHANGES_MAX : n);
		}
	}

	rr_free(cand);
	rr_free(chg);
}

void rr_srvreload_tick(struct rr_server *srv)
{
	if (atomic_exchange(&srv->reload_requested, false)) {
		reload_now(srv);
	}
}
