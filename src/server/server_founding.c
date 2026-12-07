/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include "ratchet/core/log.h"
#include "ratchet/format/founding_payload.h"
#include "ratchet/txn/apply.h"
#include "server_state_internal.h"

static rr_status_t fill_payload(void *ctx, uint8_t *out, size_t len)
{
	size_t used = 0;
	rr_status_t st = rr_founding_encode(ctx, out, &used);

	return st == RR_OK && used != len ? RR_ERR_INVALID : st;
}

#ifdef RR_TEST_HOOKS
static atomic_bool test_hold;

void rr_server_test_hold_founding(bool hold)
{
	atomic_store(&test_hold, hold);
}
#endif

bool rr_srvfounding_applied(const struct rr_server *srv)
{
	return rr_apply_founded_index(srv->cluster.replay.apply) != 0;
}

void rr_srvfounding_tick(struct rr_server *srv)
{
	const rr_apply_t *a = srv->cluster.replay.apply;

	if (!rr_consensus_is_leader(srv->cluster.consensus)) {
		srv->founding_proposed = 0;
		return;
	}

#ifdef RR_TEST_HOOKS
	if (atomic_load(&test_hold)) {
		return;
	}
#endif

	if (rr_apply_founded_index(a) != 0 ||
	    (srv->founding_proposed != 0 &&
	     rr_consensus_applied_index(srv->cluster.consensus) < srv->founding_proposed) ||
	    rr_server_queue_room(srv) == 0) {
		return;
	}

	rr_founding_t f = {.base_index = rr_apply_members_changed_index(a),
	                   .members = *rr_apply_members(a)};
	size_t len = RR_FOUNDING_FIXED_BYTES + (size_t) f.members.count * RR_GROUP_MEMBER_BYTES;
	uint64_t index = 0;
	rr_status_t st = rr_consensus_propose(srv->cluster.consensus, RR_TXLOG_FOUNDING_LIST, len,
	                                      fill_payload, &f, &index);

	if (st != RR_OK) {
		RR_LOG_WARN("the founding list was not proposed, status %d (members = %u)", (int) st,
		            (unsigned) f.members.count);
		return;
	}

	srv->founding_proposed = index;
	RR_LOG_INFO("founding list proposed (index = %llu, members = %u)", (unsigned long long) index,
	            (unsigned) f.members.count);
}
