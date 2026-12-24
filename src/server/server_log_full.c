/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/flusher.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

/* As often as the writer tries the disk again: one ERROR for each try that finds it still full. */
#define FULL_WARN_US ((uint64_t) RR_FLUSHER_FULL_RETRY_MS_DEFAULT * 1000u)

/* As often as a stalled writer tries its run again. */
#define SEG_WARN_US ((uint64_t) RR_APPLY_WRITER_RETRY_MS * 1000u)

int32_t rr_srvfull_hand_off(rr_server_group_t *g)
{
	if (!rr_consensus_is_leader(g->consensus)) {
		return -1;
	}

	int32_t to = rr_consensus_transfer_target(g->consensus);

	if (to < 0) {
		rr_consensus_member_t table[RR_CONSENSUS_MEMBERS_MAX];
		size_t count = rr_consensus_members(g->consensus, table, RR_CONSENSUS_MEMBERS_MAX);

		count = count < RR_CONSENSUS_MEMBERS_MAX ? count : RR_CONSENSUS_MEMBERS_MAX;

		const rr_consensus_member_t *t = rr_srvleader_pick(g->srv, g, table, count);

		if (t != NULL && rr_consensus_transfer_leader(g->consensus, t->id) == RR_OK) {
			to = t->id;
		}
	}

	return to;
}

/* Until every append sent is answered, one still queued may come after a given-back one. */
static void pass_back(rr_server_group_t *g)
{
	if (atomic_load_explicit(&g->give_from, memory_order_relaxed) == 0 ||
	    atomic_load_explicit(&g->writes_answered, memory_order_acquire) != g->writes_sent) {
		return;
	}

	uint64_t from = atomic_load_explicit(&g->give_from, memory_order_relaxed);
	uint64_t term = atomic_load_explicit(&g->give_term, memory_order_relaxed);

	atomic_store_explicit(&g->give_from, 0, memory_order_relaxed);

	bool again = rr_consensus_rewrite_from(g->consensus, from, term);

	RR_LOG_DEBUG("the log writer gave back the entries from index %llu, %s (group = %u)",
	             (unsigned long long) from,
	             again ? "they are written again" : "a truncate replaced them", (unsigned) g->id);
}

void rr_srvfull_tick(rr_server_group_t *g)
{
	if (g->consensus != NULL) {
		pass_back(g);
	}

	bool full = g->flusher != NULL && g->consensus != NULL && rr_flusher_full(g->flusher);
	const struct rr_server *srv = g->srv;
	uint64_t now = 0;

	if ((!full && !g->log_full) || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (full != g->log_full) {
		g->log_full = full;
		rr_server_ext_sync(g);

		if (!full) {
			RR_LOG_INFO(
			    "the transaction log of group %s takes entries again after %llu s on a full "
			    "disk (group id = %u)",
			    rr_server_group_name(srv, g->id),
			    (unsigned long long) ((now - g->full_since_us) / 1000000u), (unsigned) g->id);
			return;
		}

		g->full_since_us = now;
	} else if (now - g->full_warn_us < FULL_WARN_US) {
		return;
	}

	char note[128];

	g->full_warn_us = now;
	note[0] = '\0';

	if (rr_consensus_is_leader(g->consensus)) {
		int32_t to = rr_srvfull_hand_off(g);

		if (to >= 0) {
			snprintf(note, sizeof(note), "; it hands the group to node %d", (int) to);
		} else {
			snprintf(note, sizeof(note),
			         "; it leads the group and no other voter is healthy and caught up to "
			         "take over, so writes are refused");
		}
	}

	uint64_t last = rr_consensus_last_index(g->consensus);
	uint64_t synced = rr_flusher_synced_index(g->flusher);

	RR_LOG_ERROR("the transaction log of group %s found the disk full and takes no entries on this "
	             "node until space is freed%s (group id = %u, txlog_dir = %s, full for %llu s, "
	             "entries waiting = %llu)",
	             rr_server_group_name(srv, g->id), note, (unsigned) g->id,
	             srv->cfg.global.txlog_dir,
	             (unsigned long long) ((now - g->full_since_us) / 1000000u),
	             (unsigned long long) (last > synced ? last - synced : 0u));
}

void rr_srvsegfull_tick(rr_server_group_t *g)
{
	rr_status_t why = RR_OK;
	uint64_t since = 0;
	bool stalled = g->replay.apply != NULL && g->consensus != NULL &&
	               rr_apply_writers_stalled(g->replay.apply, &why, &since);
	const struct rr_server *srv = g->srv;
	uint64_t now = 0;

	if ((!stalled && !g->seg_full) || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (stalled != g->seg_full) {
		g->seg_full = stalled;
		rr_server_ext_sync(g);

		if (!stalled) {
			RR_LOG_INFO("the topic segments of group %s take writes again after %llu s, and the "
			            "group applies entries again (group id = %u)",
			            rr_server_group_name(srv, g->id),
			            (unsigned long long) ((now - g->seg_full_since_us) / 1000000u),
			            (unsigned) g->id);
			return;
		}

		g->seg_full_since_us = since < now ? since : now;
	} else if (now - g->seg_full_warn_us < SEG_WARN_US) {
		return;
	}

	char note[128];

	g->seg_full_warn_us = now;
	note[0] = '\0';

	if (rr_consensus_is_leader(g->consensus)) {
		int32_t to = rr_srvfull_hand_off(g);

		if (to >= 0) {
			snprintf(note, sizeof(note), "; it hands the group to node %d", (int) to);
		} else {
			snprintf(note, sizeof(note),
			         "; it leads the group and no other voter is healthy and caught up to "
			         "take over, so writes are refused");
		}
	}

	uint64_t committed = rr_consensus_commit_index(g->consensus);
	uint64_t written = rr_apply_written_index(g->replay.apply);
	bool disk = why == RR_ERR_NOSPACE;

	RR_LOG_ERROR("a writer of the topic segments of group %s found %s, so the group applies no "
	             "entry on this node until %s; the writer tries again each second%s (group id = "
	             "%u, data_dir = %s, status %d, stalled for %llu s, entries waiting = %llu)",
	             rr_server_group_name(srv, g->id), disk ? "the disk full" : "no memory",
	             disk ? "space is freed" : "memory is freed", note, (unsigned) g->id,
	             srv->cfg.global.data_dir, (int) why,
	             (unsigned long long) ((now - g->seg_full_since_us) / 1000000u),
	             (unsigned long long) (committed > written ? committed - written : 0u));
}

rr_status_t rr_srvfull_propose(rr_server_group_t *g, uint8_t kind, size_t len,
                               rr_consensus_fill_fn fill, void *ctx, uint64_t *index)
{
	if (g->flusher != NULL && rr_flusher_full(g->flusher)) {
		return RR_ERR_TIMEOUT;
	}

	/* The stamp has not seen the times of the entries that wait: this time could be below them. */
	if (rr_srvgroup_kind_timed(kind) && rr_consensus_writes_wait(g->consensus)) {
		return RR_ERR_TIMEOUT;
	}

	return rr_consensus_propose(g->consensus, kind, len, fill, ctx, index);
}
