/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/storage/metafile.h"
#include "server_state_internal.h"

size_t rr_server_voter_count(const rr_consensus_member_t *table, size_t count)
{
	size_t voters = 0;

	for (size_t i = 0; i < count; i++) {
		voters += table[i].voting ? 1u : 0u;
	}

	return voters;
}

void rr_server_floor_warn(uint32_t min_voters, size_t voters)
{
	/* A forming node has no member list yet, so there is no margin to warn about. */
	if (voters > 0u && voters <= min_voters) {
		RR_LOG_WARN("the cluster has %u voters, at or below min_voters = %u: it tolerates %u node "
		            "failures and refuses drop-node of a voter; add-node restores the margin",
		            (unsigned) voters, (unsigned) min_voters, (unsigned) ((voters - 1u) / 2u));
	}
}

/* The defaults with the saved values over them. */
static rr_status_t from_meta(const rr_meta_t *m, rr_net_settings_t *s)
{
	rr_net_settings_default(s);

	for (size_t i = 0; i < m->setting_count; i++) {
		if (rr_net_settings_set(s, m->settings[i].key, m->settings[i].value) != RR_OK) {
			RR_LOG_ERROR("the saved cluster settings are not valid (key %u, value %llu)",
			             (unsigned) m->settings[i].key, (unsigned long long) m->settings[i].value);
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

rr_status_t rr_server_settings_load(struct rr_server *srv)
{
	rr_net_settings_t s;
	rr_status_t st = from_meta(&srv->cluster.replay.meta, &s);

	if (st != RR_OK) {
		return st;
	}

	rr_global_config_t *g = &srv->cfg.global;

	g->max_frame_bytes = s.max_frame_bytes;
	g->max_inflight_appends = (uint32_t) s.max_inflight_appends;
	g->min_voters = (uint32_t) s.min_voters;
	return RR_OK;
}

void rr_server_settings_get(const struct rr_server *srv, rr_net_settings_t *out)
{
	if (from_meta(&srv->cluster.replay.meta, out) != RR_OK) {
		rr_net_settings_default(out);
	}
}

void rr_server_settings_live(struct rr_server *srv)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->consensus != NULL) {
			rr_consensus_set_max_inflight(g->consensus, srv->cfg.global.max_inflight_appends);
		}
	}

	if (srv->cluster.consensus != NULL) {
		rr_consensus_set_max_inflight(srv->cluster.consensus, srv->cfg.global.max_inflight_appends);
	}
}

rr_status_t rr_server_settings_store(struct rr_server *srv, const rr_net_settings_t *s)
{
	rr_meta_t *m = &srv->cluster.replay.meta;

	m->setting_count = 0;

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		if (rr_net_settings_entry(s, i, &m->settings[i].key, &m->settings[i].value) != RR_OK) {
			return RR_ERR_INVALID;
		}

		m->setting_count++;
	}

	return RR_OK;
}

rr_status_t rr_server_settings_apply(struct rr_server *srv, const uint8_t *payload, size_t len)
{
	rr_setting_change_t c;
	rr_net_settings_t s;

	if (rr_setting_decode(payload, len, &c) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	rr_server_settings_get(srv, &s);

	if (rr_net_settings_set(&s, c.key, c.value) != RR_OK) {
		RR_LOG_ERROR("a cluster setting in the log is not valid (key %u, value %llu)",
		             (unsigned) c.key, (unsigned long long) c.value);
		return RR_ERR_CORRUPT;
	}

	/* A start reads max_frame_bytes before it replays the log, so a crash must find it saved. */
	rr_status_t st = rr_server_settings_store(srv, &s);

	if (st == RR_OK) {
		st = rr_meta_save(srv->cluster.dir, &srv->cluster.replay.meta);
	}

	if (st != RR_OK) {
		return st;
	}

	srv->cfg.global.max_inflight_appends = (uint32_t) s.max_inflight_appends;
	srv->cfg.global.min_voters = (uint32_t) s.min_voters;
	rr_server_settings_live(srv);
	RR_LOG_INFO("cluster setting changed (key %u, value %llu)", (unsigned) c.key,
	            (unsigned long long) c.value);
	return RR_OK;
}

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	RR_UNUSED(len);
	return rr_setting_encode(ctx, out);
}

rr_status_t rr_server_settings_set(struct rr_server *srv, uint16_t key, uint64_t value,
                                   uint64_t *index, bool *restart)
{
	rr_net_settings_t probe;
	rr_setting_change_t c = {.key = key, .value = value};

	*index = 0;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		return RR_ERR_DENIED;
	}

	rr_server_settings_get(srv, &probe);

	if (rr_net_settings_set(&probe, key, value) != RR_OK) {
		return RR_ERR_INVALID;
	}

	if (rr_server_queue_room(srv) == 0) {
		return RR_ERR_NOMEM;
	}

	*restart = key == RR_NET_SETTING_MAX_FRAME_BYTES;
	return rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_SETTING, RR_SETTING_PAYLOAD_BYTES,
	                            fill_payload, &c, index);
}
