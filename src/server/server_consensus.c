#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/txn_payload.h"
#include "server_state_internal.h"

#define REQS_PER_SLAB 256u

/* Raft-internal entries (the leader's no-op) must fit when commits are being rejected. */
#define REQS_RESERVE 8u

/* The term of the entry at the applied index. Compaction keeps that entry readable. */
static rr_status_t applied_term(struct rr_server *srv, uint64_t applied, uint64_t *term)
{
	*term = 0;

	if (applied == 0) {
		return RR_OK;
	}

	/* A log that a snapshot started has no entry at the applied index: its head has the term. */
	if (applied + 1 == rr_txlog_first_index(srv->log) && rr_txlog_base_term(srv->log) != 0) {
		*term = rr_txlog_base_term(srv->log);

		return RR_OK;
	}

	rr_txlog_buf_t buf = {0};
	rr_txlog_entry_t e;
	rr_status_t st = rr_txlog_read(srv->log, applied, &buf, &e);

	if (st == RR_OK) {
		*term = e.term;
	} else {
		RR_LOG_ERROR("the entry at the applied index %llu cannot be read, status %d",
		             (unsigned long long) applied, (int) st);
		st = RR_ERR_CORRUPT;
	}

	rr_txlog_buf_free(&buf);

	return st;
}

/* Hand every log entry after the applied index to consensus, and track the newest commit time. */
static rr_status_t load_entries(struct rr_server *srv, rr_consensus_t *c, uint64_t applied)
{
	rr_txlog_buf_t buf = {0};
	rr_status_t st = RR_OK;
	uint64_t last = rr_txlog_last_index(srv->log);

	for (uint64_t i = applied + 1; i <= last && st == RR_OK; i++) {
		rr_txlog_entry_t e;

		st = rr_txlog_read(srv->log, i, &buf, &e);

		if (st != RR_OK) {
			break;
		}

		rr_consensus_entry_t ce = {.index = e.index,
		                           .term = e.term,
		                           .kind = e.kind,
		                           .payload = e.payload,
		                           .payload_len = e.payload_len};

		st = rr_consensus_load(c, &ce);

		rr_txn_reader_t r;

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT &&
		    rr_txn_reader_open(e.payload, e.payload_len, &r) == RR_OK &&
		    r.commit_ts_us > srv->stamp.last_us) {
			srv->stamp.last_us = r.commit_ts_us;
		}
	}

	rr_txlog_buf_free(&buf);

	return st;
}

static rr_status_t create_pool(struct rr_server *srv)
{
	rr_pool_config_t pcfg = {0};

	pcfg.tag = RR_MEM_TXN;
	pcfg.object_size = sizeof(rr_flush_req_t);
	pcfg.objects_per_slab = REQS_PER_SLAB;
	pcfg.max_slabs = (srv->cfg.global.flusher_queue_entries + REQS_PER_SLAB - 1) / REQS_PER_SLAB;
	srv->req_capacity = (uint64_t) pcfg.max_slabs * REQS_PER_SLAB;

	return rr_pool_create(&pcfg, &srv->reqs);
}

/*
 * The group as this node starts. The saved list wins over rr.conf: after the first start, members
 * come from CONFIG entries. A new node with bootstrap founds the group from rr.conf. A new node
 * with peers only is a non-voting joiner. A new node with neither cannot start.
 */
static rr_status_t build_members(struct rr_server *srv, rr_consensus_member_t *out, size_t *count)
{
	const rr_global_config_t *g = &srv->cfg.global;
	const rr_meta_t *m = &srv->replay.meta;
	bool self_found = false;

	*count = 0;
	memset(out, 0, RR_CONSENSUS_MEMBERS_MAX * sizeof(*out));

	if (m->member_count > 0) {
		for (size_t i = 0; i < m->member_count; i++) {
			out[i].id = (int32_t) m->members[i].id;
			out[i].voting = m->members[i].voting;
			out[i].read_only = m->members[i].read_only;
			out[i].port = m->members[i].port;
			memcpy(out[i].host, m->members[i].host, sizeof(out[i].host));
			self_found = self_found || m->members[i].id == g->node_id;
		}

		*count = m->member_count;

		for (size_t i = 0; i < *count && srv->self_port != 0; i++) {
			if (out[i].id == (int32_t) g->node_id) {
				out[i].port = srv->self_port;
				memcpy(out[i].host, srv->self_host, sizeof(out[i].host));
			}
		}

		if (!self_found) {
			RR_LOG_ERROR("this node is not in the saved member list (this node = %s:%u, id = %u)",
			             srv->self_host, (unsigned) srv->self_port, (unsigned) g->node_id);

			return RR_ERR_CORRUPT;
		}

		for (uint32_t i = 0; i < g->peer_count; i++) {
			bool known = false;

			for (size_t j = 0; j < *count; j++) {
				known = known || out[j].id == g->peers[i].id;
			}

			if (!known) {
				RR_LOG_INFO("rr.conf lists node %d, which is not a member of the group: the saved "
				            "member list is used (peer = %d)",
				            (int) g->peers[i].id, (int) g->peers[i].id);
			}
		}

		return RR_OK;
	}

	if (!g->bootstrap && g->peer_count == 0) {
		srv->forming = true;
		RR_LOG_INFO("forming: no member list yet, waiting for rr_cluster start-cluster "
		            "(server_role = %s)",
		            rr_server_role_name(g->server_role));
	}

	out[0].id = (int32_t) g->node_id;
	out[0].voting = (uint8_t) g->bootstrap;
	out[0].port = srv->self_port;
	snprintf(out[0].host, sizeof(out[0].host), "%s", srv->self_host);
	*count = 1;

	for (uint32_t i = 0; i < g->peer_count && *count < RR_CONSENSUS_MEMBERS_MAX; i++) {
		out[*count].id = g->peers[i].id;
		out[*count].voting = 1;
		out[*count].port = g->peers[i].port;
		snprintf(out[*count].host, sizeof(out[*count].host), "%s", g->peers[i].host);
		(*count)++;
	}

	if (g->bootstrap) {
		char list[128] = {0};
		size_t used = 0;

		for (size_t i = 0; i < *count && used + 1 < sizeof(list); i++) {
			int n = snprintf(list + used, sizeof(list) - used, "%s%d", i > 0 ? "," : "",
			                 (int) out[i].id);

			if (n < 0 || (size_t) n >= sizeof(list) - used) {
				break;
			}

			used += (size_t) n;
		}

		RR_LOG_WARN("founding a new cluster: every listed node is a voter (bootstrap = true, "
		            "members = %s); set it on the first start only",
		            list);
	} else {
		srv->joiner_mode = true;

		if (!srv->forming) {
			RR_LOG_INFO("joining a cluster as a non-voting node, waiting to be added "
			            "(peer lines = %u)",
			            (unsigned) g->peer_count);
		}
	}

	return RR_OK;
}

void rr_server_capture_members(struct rr_server *srv)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	rr_meta_t *m = &srv->replay.meta;

	if (srv->consensus == NULL || srv->forming) {
		return;
	}

	size_t n = rr_consensus_members(srv->consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	if (n > RR_META_MEMBERS_MAX) {
		n = RR_META_MEMBERS_MAX;
	}

	m->member_count = n;

	for (size_t i = 0; i < n; i++) {
		m->members[i].id = (uint32_t) members[i].id;
		m->members[i].voting = members[i].voting;
		m->members[i].read_only = members[i].read_only;
		m->members[i].port = members[i].port;
		memcpy(m->members[i].host, members[i].host, sizeof(m->members[i].host));
	}
}

rr_status_t rr_server_start_consensus(struct rr_server *srv)
{
	rr_status_t st = create_pool(srv);

	if (st != RR_OK) {
		return st;
	}

	rr_txn_stamp_init(&srv->stamp, srv->replay.last_commit_ts_us);

	rr_consensus_config_t ccfg = {0};
	uint64_t applied = srv->replay.meta.applied_index;

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t member_count = 0;

	st = build_members(srv, members, &member_count);

	if (st != RR_OK) {
		return st;
	}

	ccfg.node_id = (int32_t) srv->cfg.global.node_id;
	ccfg.members = members;
	ccfg.member_count = member_count;
	ccfg.max_inflight = srv->cfg.global.max_inflight_appends;
	ccfg.applied_index = applied;
	ccfg.term = srv->replay.term;
	ccfg.vote = srv->replay.meta.voted_for == 0 ? -1 : (int32_t) srv->replay.meta.voted_for;
	rr_server_make_ops(srv, &ccfg.ops);
	st = applied_term(srv, applied, &ccfg.applied_term);

	if (st == RR_OK) {
		rr_consensus_init();
		st = rr_consensus_create(&ccfg, &srv->consensus);
	}

	if (st == RR_OK) {
		st = load_entries(srv, srv->consensus, applied);
	}

	if (st == RR_OK) {
		st = rr_consensus_start(srv->consensus);
	}

	if (st != RR_OK) {
		return st;
	}

	srv->log_floor_set = rr_txlog_first_index(srv->log);
	atomic_store(&srv->log_first_index, srv->log_floor_set);
	rr_consensus_set_log_floor(srv->consensus, srv->log_floor_set);

	rr_flusher_config_t fcfg = {0};

	fcfg.log = srv->log;
	fcfg.idle_poll_ms = srv->cfg.global.flusher_idle_poll_ms;

	return rr_flusher_start(&fcfg, &srv->flusher);
}

uint64_t rr_server_queue_room(const struct rr_server *srv)
{
	rr_pool_stats_t ps;

	rr_pool_get_stats(srv->reqs, &ps);

	if (ps.slots_in_use + REQS_RESERVE >= srv->req_capacity) {
		return 0;
	}

	return srv->req_capacity - REQS_RESERVE - ps.slots_in_use;
}
