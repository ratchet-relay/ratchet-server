/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/txn_payload.h"
#include "server_state_internal.h"

#define REQS_PER_SLAB 256u

/* Raft-internal entries (the leader's no-op) must fit when commits are being rejected. */
#define REQS_RESERVE 8u

/* The term of the entry at the applied index. Compaction keeps that entry readable. */
static rr_status_t applied_term(rr_server_group_t *g, uint64_t applied, uint64_t *term)
{
	*term = 0;

	if (applied == 0) {
		return RR_OK;
	}

	/* A log that a snapshot started has no entry at the applied index: its head has the term. */
	if (applied + 1 == rr_txlog_first_index(g->log) && rr_txlog_base_term(g->log) != 0) {
		*term = rr_txlog_base_term(g->log);

		return RR_OK;
	}

	rr_txlog_buf_t buf = {0};
	rr_txlog_entry_t e;
	rr_status_t st = rr_txlog_read(g->log, applied, &buf, &e);

#ifdef RR_TEST_HOOKS
	rr_status_t fail = (rr_status_t) atomic_load(&g->srv->test_applied_read);

	st = fail != RR_OK ? fail : st;
#endif

	if (st == RR_OK) {
		*term = e.term;
	} else {
		RR_LOG_ERROR("the entry at the applied index %llu cannot be read, status %d",
		             (unsigned long long) applied, (int) st);
	}

	/* A read, memory or OpenSSL failure can clear, so the open is tried again. */
	if (st != RR_OK && st != RR_ERR_IO && st != RR_ERR_NOMEM && st != RR_ERR_CRYPTO) {
		st = RR_ERR_CORRUPT;
	}

	rr_txlog_buf_free(&buf);

	return st;
}

/* Hand every log entry after the applied index to consensus, and track the newest commit time. */
static rr_status_t load_entries(rr_server_group_t *g, uint64_t applied)
{
	rr_txlog_buf_t buf = {0};
	rr_status_t st = RR_OK;
	uint64_t last = rr_txlog_last_index(g->log);

	for (uint64_t i = applied + 1; i <= last && st == RR_OK; i++) {
		rr_txlog_entry_t e;

		st = rr_txlog_read(g->log, i, &buf, &e);

		if (st != RR_OK) {
			break;
		}

		rr_consensus_entry_t ce = {.index = e.index,
		                           .term = e.term,
		                           .kind = e.kind,
		                           .payload = e.payload,
		                           .payload_len = e.payload_len};

		st = rr_consensus_load(g->consensus, &ce);

		rr_txn_reader_t r;

		if (st == RR_OK && e.kind == RR_TXLOG_COMMIT &&
		    rr_txn_reader_open(e.payload, e.payload_len, &r) == RR_OK &&
		    r.commit_ts_us > g->stamp.last_us) {
			g->stamp.last_us = r.commit_ts_us;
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

/* The member list that a group saved. This node must be in it. */
static rr_status_t members_from_meta(struct rr_server *srv, const rr_meta_t *m,
                                     rr_consensus_member_t *out, size_t *count)
{
	const rr_global_config_t *g = &srv->cfg.global;
	bool self_found = false;

	memset(out, 0, RR_CONSENSUS_MEMBERS_MAX * sizeof(*out));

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
		RR_LOG_ERROR(
		    "this node is not in the saved member list of group %u (%zu nodes): the node id "
		    "comes from the address in tls_cert, so a node at a new address is a new "
		    "node; drop the old address with rr_cluster drop-node, empty datadir and run "
		    "rr_cluster add-node (this node = %s:%u, id = %u, txlog_dir = %s)",
		    (unsigned) m->group_id, m->member_count, srv->self_host, (unsigned) srv->self_port,
		    (unsigned) g->node_id, g->txlog_dir);

		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

/* This node alone, without a vote. */
static void only_self(const struct rr_server *srv, rr_consensus_member_t *out, size_t *count)
{
	memset(out, 0, RR_CONSENSUS_MEMBERS_MAX * sizeof(*out));
	out[0].id = (int32_t) srv->cfg.global.node_id;
	out[0].port = srv->self_port;
	snprintf(out[0].host, sizeof(out[0].host), "%s", srv->self_host);
	*count = 1;
}

/*
 * No cluster member list, no mark of a lost cluster copy and no data group copy: a new node, or one
 * whose founding was cut before its list was saved.
 */
static rr_status_t node_is_new(const struct rr_server *srv, bool *is_new)
{
	uint32_t any = 0;
	uint32_t listed = 0;

	*is_new = false;

	if (srv->cluster.replay.meta.member_count > 0 || srv->cluster.held_out) {
		return RR_OK;
	}

	rr_status_t st = rr_server_group_first_copy(srv, &any, &listed);

	*is_new = st == RR_OK && any == 0;
	return st;
}

/*
 * The term, vote and join floor of a copy. A copy with no member list and no vote file is new and
 * saves its first one. Any other missing or damaged vote file is a lost vote: never guessed.
 */
static rr_status_t load_vote(rr_server_group_t *g)
{
	const rr_global_config_t *c = &g->srv->cfg.global;
	rr_status_t st = rr_vote_load(g->dir, &g->vote);

	/* A held-out cluster copy gives no vote and saves none: it stays lost at the next start. */
	if (g->held_out) {
		if (st != RR_OK) {
			g->vote.join_floor = UINT64_MAX;
		}

		return RR_OK;
	}

	if (st == RR_ERR_NOT_FOUND && g->replay.meta.member_count == 0) {
		return rr_vote_save(g->dir, &g->vote);
	}

	if (st == RR_ERR_NOT_FOUND || st == RR_ERR_CORRUPT) {
		RR_LOG_ERROR("the vote file of a group is damaged, or missing next to a saved member "
		             "list, status %d: its vote is never guessed, repair this copy as a lost copy "
		             "(group = %u, txlog_dir = %s)",
		             (int) st, (unsigned) g->id, c->txlog_dir);
		return RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot read the vote file of a group, status %d (group = %u, txlog_dir = %s)",
		             (int) st, (unsigned) g->id, c->txlog_dir);
	}

	return st;
}

/*
 * The data group as this node starts. A saved member list is used when there is one. Without one,
 * a standalone node is the only voter and a clustered node joins without a vote.
 */
static rr_status_t build_members(rr_server_group_t *grp, rr_consensus_member_t *out, size_t *count)
{
	struct rr_server *srv = grp->srv;
	const rr_global_config_t *g = &srv->cfg.global;

	*count = 0;

	if (grp->replay.meta.member_count > 0) {
		return members_from_meta(srv, &grp->replay.meta, out, count);
	}

	only_self(srv, out, count);

	/* A standalone node has no other copy to join. A lost copy with its mark is not opened. */
	if (g->server_role == RR_ROLE_STANDALONE) {
		out[0].voting = 1;
		return RR_OK;
	}

	/* Only the create entry makes voters. The group has the nodes that its row lists. */
	rr_consensus_member_t live[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = rr_consensus_members(srv->cluster.consensus, live, RR_CONSENSUS_MEMBERS_MAX);
	uint64_t changed = 0;
	const rr_group_place_t *place = rr_srvmember_place(srv, grp->id, &changed);
	rr_group_members_t want = {0};

	if (place != NULL) {
		rr_group_place_effective(place, rr_apply_members(srv->cluster.replay.apply), &want);
	}

	/* The addresses come from the cluster member list. */
	for (size_t i = 0; i < n && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		int at = rr_group_members_find(&want, (uint32_t) live[i].id);

		if (at < 0 || live[i].id == (int32_t) g->node_id) {
			continue;
		}

		if (*count == RR_CONSENSUS_MEMBERS_MAX) {
			return RR_ERR_LIMIT;
		}

		rr_consensus_member_t *m = &out[(*count)++];

		*m = live[i];
		m->voting = (uint8_t) (((uint32_t) want.voters >> (uint32_t) at) & 1u);
		m->read_only = m->voting != 0 ? 0 : 1;
	}

	grp->vote.join_floor = UINT64_MAX;
	RR_LOG_WARN("no saved state of a group: this node joins it without a vote (group = %u)",
	            (unsigned) grp->id);

	rr_status_t st = rr_vote_save(grp->dir, &grp->vote);

	return st == RR_OK ? rr_meta_save(grp->dir, &grp->replay.meta) : st;
}

void rr_server_member_to_meta(const rr_consensus_member_t *in, rr_meta_member_t *out)
{
	out->id = (uint32_t) in->id;
	out->voting = in->voting;
	out->read_only = in->read_only;
	out->port = in->port;
	memcpy(out->host, in->host, sizeof(out->host));
}

void rr_server_capture_group(rr_server_group_t *g)
{
	/* A held-out group saves no member list: its copy must read as lost at the next start. */
	if (g->consensus == NULL || g->srv->forming || g->held_out) {
		return;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	rr_meta_t *m = &g->replay.meta;
	size_t n = rr_consensus_members(g->consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	if (n > RR_META_MEMBERS_MAX) {
		n = RR_META_MEMBERS_MAX;
	}

	m->member_count = n;
	m->members_index = g->members_index;

	for (size_t i = 0; i < n; i++) {
		rr_server_member_to_meta(&members[i], &m->members[i]);
	}
}

void rr_server_capture_members(struct rr_server *srv)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_server_capture_group(g);
	}

	rr_server_capture_group(&srv->cluster);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_cluster_apply_stop(rr_server_t *srv, uint64_t index)
{
	srv->test_cluster_stop = index;

	if (srv->cluster.consensus != NULL) {
		rr_consensus_test_apply_stop(srv->cluster.consensus, index);
	}
}
#endif

/* Create, load and start the consensus of one group, then start its log flusher. */
static rr_status_t start_group(rr_server_group_t *g, const rr_consensus_member_t *members,
                               size_t member_count)
{
	struct rr_server *srv = g->srv;
	rr_consensus_config_t ccfg = {0};
	uint64_t applied = g->replay.meta.applied_index;

	g->members_index = g->replay.meta.members_index;
	ccfg.node_id = (int32_t) srv->cfg.global.node_id;
	ccfg.members = members;
	ccfg.member_count = member_count;
	ccfg.max_inflight = srv->cfg.global.max_inflight_appends;
	ccfg.applied_index = applied;
	ccfg.committed_floor = rr_txlog_marked_committed(g->log);
	ccfg.term = g->vote.term > g->replay.term ? g->vote.term : g->replay.term;
	ccfg.vote = g->vote.voted_for == 0 ? -1 : (int32_t) g->vote.voted_for;
#ifdef RR_TEST_HOOKS
	ccfg.pin_bytes = srv->test_pin_bytes;
#endif
	rr_server_make_ops(g, &ccfg.ops);

	rr_status_t st = rr_crypto_random(&ccfg.random_seed, sizeof(ccfg.random_seed));

	if (st == RR_OK) {
		st = applied_term(g, applied, &ccfg.applied_term);
	}

	if (st == RR_OK) {
		rr_consensus_init();
		st = rr_consensus_create(&ccfg, &g->consensus);
	}

#ifdef RR_TEST_HOOKS
	if (st == RR_OK && g == &srv->cluster) {
		rr_consensus_test_apply_stop(g->consensus, srv->test_cluster_stop);
	}
#endif

	if (st == RR_OK) {
		st = load_entries(g, applied);
	}

	if (st == RR_OK) {
		st = rr_consensus_start(g->consensus);
	}

	if (st != RR_OK) {
		return st;
	}

	g->log_floor_set = rr_txlog_first_index(g->log);
	atomic_store(&g->log_first_index, g->log_floor_set);
	rr_consensus_set_log_floor(g->consensus, g->log_floor_set);

	rr_flusher_config_t fcfg = {0};

	fcfg.log = g->log;
	fcfg.group_id = g->id;
	fcfg.idle_poll_ms = srv->cfg.global.flusher_idle_poll_ms;
	fcfg.mark_interval_ms = rr_server_mark_interval_ms(srv);

	return rr_flusher_start(&fcfg, &g->flusher);
}

rr_status_t rr_server_start_group(rr_server_group_t *g)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = 0;

	rr_txn_stamp_init(&g->stamp, g->replay.last_commit_ts_us);

	rr_status_t st = load_vote(g);

	if (st == RR_OK) {
		st = build_members(g, members, &count);
	}

	if (st != RR_OK) {
		return st;
	}

	st = start_group(g, members, count);

	if (st == RR_OK) {
		rr_srvheld_note(g);
	}

	return st;
}

/* A node with no saved cluster members: its first members seed the applied list. */
static rr_status_t seed_applied_members(struct rr_server *srv, const rr_consensus_member_t *members,
                                        size_t n)
{
	_Static_assert(RR_META_MEMBERS_MAX >= RR_CONSENSUS_MEMBERS_MAX, "every member fits meta.mta");
	rr_meta_t *m = &srv->cluster.replay.meta;

	m->member_count = n;

	for (size_t i = 0; i < n; i++) {
		rr_server_member_to_meta(&members[i], &m->members[i]);
	}

	return rr_apply_members_load(srv->cluster.replay.apply, m);
}

/* The first members of a cluster group that has no saved list. */
static rr_status_t first_cluster_members(struct rr_server *srv, rr_consensus_member_t *out,
                                         size_t *count)
{
	const rr_global_config_t *g = &srv->cfg.global;
	char dir[RR_PATH_MAX + 16];
	uint32_t any = 0;
	uint32_t first = 0;

	only_self(srv, out, count);

	if (g->server_role == RR_ROLE_STANDALONE) {
		out[0].voting = 1;
		return RR_OK;
	}

	if (srv->forming) {
		return RR_OK;
	}

	/* A node that holds a data group copy seeds from the members that copy saved. */
	rr_status_t st = rr_server_group_first_copy(srv, &any, &first);

	if (st == RR_OK && first != 0 &&
	    snprintf(dir, sizeof(dir), "%s/%u", g->txlog_dir, (unsigned) first) < (int) sizeof(dir)) {
		rr_meta_t m;

		st = rr_meta_load(dir, first, &m);

		if (st == RR_OK && m.member_count > 0) {
			st = members_from_meta(srv, &m, out, count);
		} else if (st == RR_ERR_NOT_FOUND) {
			st = RR_OK;
		}

		rr_meta_free(&m);
	}

	if (st != RR_OK) {
		return st;
	}

	/* A member with no cluster state may have lost a log that it had acknowledged. */
	for (size_t i = 0; i < *count; i++) {
		if (out[i].id == (int32_t) g->node_id) {
			out[i].voting = 0;
		}
	}

	srv->cluster.vote.join_floor = UINT64_MAX;
	RR_LOG_WARN("no saved state of a group: this node joins it without a vote (group = %u)",
	            (unsigned) srv->cluster.id);
	return rr_vote_save(srv->cluster.dir, &srv->cluster.vote);
}

static rr_status_t start_cluster_group(struct rr_server *srv)
{
	const rr_global_config_t *g = &srv->cfg.global;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	bool saved = srv->cluster.replay.meta.member_count > 0;
	bool is_new = false;
	size_t n = 0;
	rr_status_t st = load_vote(&srv->cluster);

	if (st == RR_OK) {
		st = node_is_new(srv, &is_new);
	}

	if (st != RR_OK) {
		return st;
	}

	if (is_new && g->server_role == RR_ROLE_STANDALONE) {
		RR_LOG_INFO("starting a new standalone node as the only voter (server_role = %s)",
		            rr_server_role_name(g->server_role));
	} else if (is_new) {
		srv->forming = true;
		srv->joiner_mode = true;
		RR_LOG_INFO("forming: no member list yet, waiting for rr_cluster start-cluster or add-node "
		            "(server_role = %s)",
		            rr_server_role_name(g->server_role));
	}

	if (srv->cluster.held_out) {
		only_self(srv, members, &n);

		return start_group(&srv->cluster, members, n);
	}

	st = saved ? members_from_meta(srv, &srv->cluster.replay.meta, members, &n)
	           : first_cluster_members(srv, members, &n);

	/* A saved list with no join floor yet is a copy with no state: it may have lost entries. */
	for (size_t i = 0; saved && srv->cluster.vote.join_floor == UINT64_MAX && i < n; i++) {
		if (members[i].id == (int32_t) g->node_id) {
			members[i].voting = 0;
		}
	}

	if (st == RR_OK && !saved) {
		st = seed_applied_members(srv, members, n);
	}

	if (st != RR_OK) {
		return st;
	}

	rr_server_floor_warn(g->min_voters, rr_server_voter_count(members, n));
	st = start_group(&srv->cluster, members, n);

	/* A list that was seeded just now is not saved yet: its mark comes with the checkpoint. */
	if (st == RR_OK && saved) {
		rr_srvheld_note(&srv->cluster);
	}

	return st;
}

/* The cluster group starts first: the member list of a new data group copy comes from it. */
rr_status_t rr_server_start_consensus(struct rr_server *srv)
{
	rr_status_t st = create_pool(srv);

	if (st == RR_OK) {
		st = start_cluster_group(srv);
	}

	for (rr_server_group_t *g = srv->groups; g != NULL && st == RR_OK; g = g->next) {
		st = rr_server_start_group(g);
	}

	return st;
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
