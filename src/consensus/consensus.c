/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "raft_private.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/txlog_entry.h"

rr_status_t rr_cons_map_error(int e)
{
	switch (e) {
		case RAFT_ERR_NOT_LEADER:
			return RR_ERR_DENIED;
		case RAFT_ERR_NOMEM:
			return RR_ERR_NOMEM;
		case RAFT_ERR_MISUSE:
			return RR_ERR_INVALID;
		case RAFT_ERR_ONE_VOTING_CHANGE_ONLY:
		case RAFT_ERR_TRYAGAIN:
		case RAFT_ERR_LEADER_TRANSFER_IN_PROGRESS:
		case RAFT_ERR_SNAPSHOT_IN_PROGRESS:
			return RR_ERR_TIMEOUT;
		default:
			return RR_ERR_IO;
	}
}

static rr_status_t config_check(const rr_consensus_config_t *cfg)
{
	if (cfg->node_id < 0 || cfg->vote < -1 || cfg->ops.write == NULL ||
	    cfg->ops.wait_synced == NULL || cfg->ops.synced_index == NULL || cfg->ops.apply == NULL ||
	    cfg->ops.persist == NULL || cfg->ops.monotonic_us == NULL) {
		return RR_ERR_INVALID;
	}

	if (cfg->applied_index == 0 && cfg->applied_term != 0) {
		return RR_ERR_INVALID;
	}

	size_t others = cfg->member_count > 0 ? cfg->member_count - 1 : cfg->peer_count;

	if (others > 0 &&
	    (cfg->ops.send == NULL || cfg->ops.truncate == NULL || cfg->ops.read == NULL)) {
		return RR_ERR_INVALID;
	}

	if (cfg->member_count == 0 && cfg->peer_count > 0 && cfg->peers == NULL) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; cfg->member_count == 0 && i < cfg->peer_count; i++) {
		if (cfg->peers[i] < 0 || cfg->peers[i] == cfg->node_id) {
			return RR_ERR_INVALID;
		}
	}

	for (size_t i = 0; i < cfg->member_count && cfg->members != NULL; i++) {
		for (size_t j = 0; j < i; j++) {
			if (cfg->members[j].id == cfg->members[i].id) {
				return RR_ERR_INVALID;
			}
		}

		if (cfg->members[i].id < 0) {
			return RR_ERR_INVALID;
		}
	}

	if (cfg->applied_term > cfg->term) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static rr_status_t restore_state(rr_consensus_t *c, const rr_consensus_config_t *cfg)
{
	if (cfg->applied_index > 0) {
		int e = raft_restore_snapshot(c->raft, (raft_term_t) cfg->applied_term,
		                              (raft_index_t) cfg->applied_index);

		if (e != 0) {
			return rr_cons_map_error(e);
		}
	}

	int e = raft_restore_metadata(c->raft, (raft_term_t) cfg->term, (raft_node_id_t) cfg->vote);

	raft_set_commit_floor(c->raft, (raft_index_t) cfg->committed_floor);

	return e == 0 ? RR_OK : rr_cons_map_error(e);
}

/* A node of the starting state. A non-voting node counts as added: its entry is applied. */
rr_status_t rr_cons_add_node(rr_consensus_t *c, const rr_consensus_member_t *m, int self)
{
	raft_node_id_t id = (raft_node_id_t) m->id;
	raft_node_t *n = m->voting ? raft_add_node(c->raft, NULL, id, self)
	                           : raft_add_non_voting_node(c->raft, NULL, id, self);

	if (n == NULL) {
		return RR_ERR_NOMEM;
	}

	if (!m->voting) {
		raft_node_set_addition_committed(n, 1);
	}

	return self ? RR_OK : rr_cons_peer_add(c, m->id);
}

static rr_status_t setup_nodes(rr_consensus_t *c, const rr_consensus_config_t *cfg)
{
	if (raft_config(c->raft, 1, RAFT_CONFIG_AUTO_FLUSH, 0) != 0) {
		return RR_ERR_NOMEM;
	}

	if (cfg->election_timeout_ms != 0) {
		raft_config(c->raft, 1, RAFT_CONFIG_ELECTION_TIMEOUT, (int) cfg->election_timeout_ms);
	}

	if (cfg->request_timeout_ms != 0) {
		raft_config(c->raft, 1, RAFT_CONFIG_REQUEST_TIMEOUT, (int) cfg->request_timeout_ms);
	}

	c->peers = rr_zalloc(RR_MEM_CONSENSUS, RR_CONSENSUS_PEERS_MAX, sizeof(*c->peers));

	if (c->peers == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_cons_members_init(c, cfg);

	/* This node first: the library keeps the node it was created for at that position. */
	for (size_t i = 0; st == RR_OK && i < c->member_count; i++) {
		if (c->members[i].id == cfg->node_id) {
			st = rr_cons_add_node(c, &c->members[i], 1);
		}
	}

	for (size_t i = 0; st == RR_OK && i < c->member_count; i++) {
		if (c->members[i].id != cfg->node_id) {
			st = rr_cons_add_node(c, &c->members[i], 0);
		}
	}

	return st;
}

rr_status_t rr_consensus_create(const rr_consensus_config_t *cfg, rr_consensus_t **out)
{
	if (!rr_consensus_is_initialized()) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = config_check(cfg);

	if (st != RR_OK) {
		return st;
	}

	rr_consensus_t *c = RR_NEW(RR_MEM_CONSENSUS, rr_consensus_t);

	if (c == NULL) {
		return RR_ERR_NOMEM;
	}

	c->ops = cfg->ops;
	c->window_bytes =
	    cfg->window_bytes != 0 ? cfg->window_bytes : RR_CONSENSUS_WINDOW_BYTES_DEFAULT;
	c->pin_bytes = cfg->pin_bytes != 0 ? cfg->pin_bytes : RR_CONSENSUS_PIN_BYTES_DEFAULT;
	c->append_bytes =
	    cfg->append_bytes != 0 ? cfg->append_bytes : RR_CONSENSUS_APPEND_BYTES_DEFAULT;
	rr_cons_window_init(&c->win, cfg->applied_index);
	rr_cons_pins_init(&c->pins);
	c->raft = raft_new_with_log(&rr_cons_log_impl, c);

	if (c->raft == NULL) {
		rr_cons_window_free(&c->win);
		rr_free(c);

		return RR_ERR_NOMEM;
	}

	raft_cbs_t cbs;

	rr_cons_callbacks(&cbs, cfg->ops.send != NULL, cfg->ops.apply_ready != NULL);
	raft_set_callbacks(c->raft, &cbs, c);
	raft_set_random_seed(c->raft, cfg->random_seed ^
	                                  ((uint64_t) (uint32_t) cfg->node_id * 0x9E3779B97F4A7C15ull));

	c->self_id = cfg->node_id;
	c->inflight_timeout_us =
	    (uint64_t) (cfg->election_timeout_ms != 0 ? cfg->election_timeout_ms
		                                          : RR_CONSENSUS_ELECTION_MS_DEFAULT) *
	    1000u;
	st = rr_cons_replies_init(c);

	if (st == RR_OK) {
		st = rr_cons_inflight_init(c, cfg->max_inflight != 0 ? cfg->max_inflight
		                                                     : RR_CONSENSUS_INFLIGHT_DEFAULT);
	}

	if (st == RR_OK) {
		st = setup_nodes(c, cfg);
	}

	if (st == RR_OK) {
		st = restore_state(c, cfg);
	}

	if (st != RR_OK) {
		rr_consensus_destroy(c);

		return st;
	}

	*out = c;

	return RR_OK;
}

void rr_consensus_destroy(rr_consensus_t *c)
{
	if (c == NULL) {
		return;
	}

	/* The library ends a queued confirmation here: its owner may be gone already. */
	c->read_done = NULL;
	raft_destroy(c->raft);
	rr_free(c->peers);
	rr_cons_inflight_free(c);
	rr_cons_snap_free(c);
	rr_cons_replies_free(c);
	rr_free(c->msg_entries);
	rr_free(c->msg_raft_entries);
	rr_free(c);
}

rr_status_t rr_consensus_load(rr_consensus_t *c, const rr_consensus_entry_t *e)
{
	int type = rr_cons_type_for_entry(e->kind, e->payload, e->payload_len);

	if (type < 0 || e->index != rr_cons_window_last(&c->win) + 1 ||
	    e->payload_len > RR_TXLOG_ENTRY_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	raft_entry_t *ent = raft_entry_new(e->payload_len);

	if (ent == NULL) {
		return RR_ERR_NOMEM;
	}

	ent->type = type;
	ent->term = (raft_term_t) e->term;

	if (e->payload_len > 0) {
		memcpy(ent->data, e->payload, e->payload_len);
	}

	rr_status_t st = rr_cons_window_push(&c->win, ent);

	raft_entry_release(ent);

	return st;
}

static bool joins(const rr_consensus_t *c)
{
	for (size_t i = 0; i < c->member_count; i++) {
		if (c->members[i].id == c->self_id) {
			return c->member_count > 1 && !c->members[i].voting;
		}
	}

	return false;
}

rr_status_t rr_consensus_start(rr_consensus_t *c)
{
	int e = raft_restore_log(c->raft);

	/* A node that joins starts without a vote; founders keep every check. */
	if (e == 0 && joins(c) && raft_get_current_idx(c->raft) == 0) {
		raft_open_seed(c->raft);
	}

	return e == 0 ? RR_OK : rr_cons_map_error(e);
}

rr_status_t rr_consensus_propose(rr_consensus_t *c, uint8_t kind, size_t len,
                                 rr_consensus_fill_fn fill, void *ctx, uint64_t *index)
{
	int type = rr_cons_type_for_kind(kind);

	if (c->failed) {
		return RR_ERR_IO;
	}

	if (type < 0 || len > RR_TXLOG_ENTRY_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	if (!raft_is_leader(c->raft)) {
		return RR_ERR_DENIED;
	}

	raft_entry_t *ent = raft_entry_new(len);

	if (ent == NULL) {
		return RR_ERR_NOMEM;
	}

	ent->type = type;

	rr_status_t st = fill(ctx, (uint8_t *) ent->data, len);

	if (st != RR_OK) {
		raft_entry_release(ent);

		return st;
	}

	raft_entry_resp_t resp;
	int e = raft_recv_entry(c->raft, ent, &resp);

	raft_entry_release(ent);

	if (e != 0) {
		c->failed = e == RAFT_ERR_SHUTDOWN || e == RAFT_ERR_NOMEM;

		return rr_cons_map_error(e);
	}

	*index = (uint64_t) resp.idx;

	return RR_OK;
}

/* A leader keeps what its followers still need, up to the byte cap. Older entries are read back. */
static void trim_window(rr_consensus_t *c)
{
	uint64_t synced = c->ops.synced_index(c->ops.ctx);
	uint64_t applied = (uint64_t) raft_get_last_applied_idx(c->raft);
	uint64_t floor = synced < applied ? synced : applied;
	uint64_t keep = floor;

	if (c->ops.written_index != NULL) {
		rr_cons_pins_release_upto(&c->pins, c->ops.written_index(c->ops.ctx));
	}

	if (raft_is_leader(c->raft)) {
		for (size_t i = 0; i < c->peer_count; i++) {
			raft_node_t *n = raft_get_node(c->raft, (raft_node_id_t) c->peers[i]);
			uint64_t match = n != NULL ? (uint64_t) raft_node_get_match_idx(n) : 0;

			keep = match < keep ? match : keep;
		}
	}

	rr_cons_window_trim(&c->win, keep);

	if (c->win.bytes > c->window_bytes) {
		rr_cons_window_trim(&c->win, floor);
	}
}

rr_status_t rr_consensus_set_electable(rr_consensus_t *c, bool electable)
{
	if (c == NULL) {
		return RR_ERR_INVALID;
	}

	return raft_config(c->raft, 1, RAFT_CONFIG_NOT_ELECTABLE, electable ? 0 : 1) == 0
	           ? RR_OK
			   : RR_ERR_INVALID;
}

rr_status_t rr_consensus_set_apply_enabled(rr_consensus_t *c, bool enabled)
{
	if (c == NULL) {
		return RR_ERR_INVALID;
	}

	return raft_config(c->raft, 1, RAFT_CONFIG_DISABLE_APPLY, enabled ? 0 : 1) == 0
	           ? RR_OK
			   : RR_ERR_INVALID;
}

bool rr_consensus_apply_enabled(const rr_consensus_t *c)
{
	int disabled = 0;

	return c == NULL || raft_config(c->raft, 0, RAFT_CONFIG_DISABLE_APPLY, &disabled) != 0 ||
	       disabled == 0;
}

/* The highest index that may be applied: the synced index, or a test's stop below it. */
static raft_index_t apply_limit(const rr_consensus_t *c, uint64_t synced)
{
#ifdef RR_TEST_HOOKS
	if (c->test_apply_stop != 0 && c->test_apply_stop < synced) {
		return (raft_index_t) c->test_apply_stop;
	}
#else
	RR_UNUSED(c);
#endif

	return (raft_index_t) synced;
}

#ifdef RR_TEST_HOOKS
void rr_consensus_test_apply_stop(rr_consensus_t *c, uint64_t index)
{
	c->test_apply_stop = index;
}
#endif

rr_status_t rr_consensus_tick(rr_consensus_t *c)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	c->send_deferred = false;
	rr_cons_log_reads_reset(c);

	rr_status_t wst = rr_cons_log_write_held(c);

	if (wst != RR_OK) {
		RR_LOG_ERROR("the log writer refused an entry that waited for disk space, status %d "
		             "(index = %llu)",
		             (int) wst, (unsigned long long) c->unwritten_from);
		c->failed = true;

		return RR_ERR_IO;
	}

	/* Entries above the durable index may be committed here, but the segments must not get them. */
	raft_set_apply_limit(c->raft, apply_limit(c, c->ops.synced_index(c->ops.ctx)));

	int e = raft_periodic(c->raft);

	if (e == 0) {
		raft_index_t synced = (raft_index_t) c->ops.synced_index(c->ops.ctx);

		raft_set_apply_limit(c->raft, apply_limit(c, (uint64_t) synced));
		e = raft_flush(c->raft, synced);
	}

	if (e == 0 && rr_cons_replies_flush(c) != RR_OK) {
		e = RAFT_ERR_SHUTDOWN;
	}

	if (e != 0) {
		RR_LOG_ERROR("consensus step failed, code %d", e);
		c->failed = true;

		return RR_ERR_IO;
	}

	trim_window(c);

	return RR_OK;
}

int rr_consensus_pending(const rr_consensus_t *c)
{
	return raft_pending_operations(c->raft) || c->send_deferred;
}

uint64_t rr_consensus_peer_floor(const rr_consensus_t *c, int32_t *slowest)
{
	uint64_t floor = UINT64_MAX;

	if (!raft_is_leader(c->raft)) {
		return UINT64_MAX;
	}

	for (size_t i = 0; i < c->peer_count; i++) {
		raft_node_t *n = raft_get_node(c->raft, (raft_node_id_t) c->peers[i]);
		uint64_t match = n != NULL ? (uint64_t) raft_node_get_match_idx(n) : 0;

		if (match < floor) {
			floor = match;
			*slowest = c->peers[i];
		}
	}

	return floor;
}

rr_status_t rr_consensus_set_snapshot(rr_consensus_t *c, uint64_t index, uint64_t term)
{
	if (index == 0 || term == 0 || index > INT64_MAX || term > INT64_MAX) {
		return RR_ERR_INVALID;
	}

	int e = raft_set_snapshot_info(c->raft, (raft_term_t) term, (raft_index_t) index);

	return e == 0 ? RR_OK : rr_cons_map_error(e);
}

void rr_consensus_set_log_floor(rr_consensus_t *c, uint64_t first_index)
{
	raft_set_log_floor(c->raft, first_index > INT64_MAX ? 0 : (raft_index_t) first_index);
}

int rr_consensus_is_leader(const rr_consensus_t *c)
{
	return raft_is_leader(c->raft);
}

int rr_consensus_is_voting(const rr_consensus_t *c)
{
	raft_node_t *n = raft_get_my_node(c->raft);

	return n != NULL && raft_node_is_voting(n);
}

int32_t rr_consensus_leader_id(const rr_consensus_t *c)
{
	raft_node_id_t id = raft_get_leader_id(c->raft);

	return id == RAFT_NODE_ID_NONE ? -1 : (int32_t) id;
}

uint64_t rr_consensus_term(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_current_term(c->raft);
}

uint64_t rr_consensus_election_timer_ms(const rr_consensus_t *c)
{
	return (uint64_t) c->raft->election_timeout_rand;
}

uint64_t rr_consensus_commit_index(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_commit_idx(c->raft);
}

uint64_t rr_consensus_last_index(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_current_idx(c->raft);
}

uint64_t rr_consensus_applied_index(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_last_applied_idx(c->raft);
}

uint64_t rr_consensus_snapshot_index(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_snapshot_last_idx(c->raft);
}

uint64_t rr_consensus_snapshot_term(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_snapshot_last_term(c->raft);
}

uint64_t rr_consensus_applied_term(const rr_consensus_t *c)
{
	return (uint64_t) raft_get_last_applied_term(c->raft);
}
