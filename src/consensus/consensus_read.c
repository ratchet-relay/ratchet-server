/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/consensus/consensus.h"

static void read_done(void *arg, int can_read)
{
	rr_consensus_t *c = arg;
	rr_consensus_confirm_fn done = c->read_done;

	c->read_done = NULL;

	if (done != NULL) {
		done(c->read_ctx, can_read != 0);
	}
}

rr_status_t rr_consensus_read_confirm(rr_consensus_t *c, rr_consensus_confirm_fn done, void *ctx)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	if (done == NULL) {
		return RR_ERR_INVALID;
	}

	if (c->read_done != NULL) {
		return RR_ERR_LIMIT;
	}

	c->read_done = done;
	c->read_ctx = ctx;

	int e = raft_recv_read_request(c->raft, read_done, c);

	if (e != 0) {
		c->read_done = NULL;
		return rr_cons_map_error(e);
	}

	return RR_OK;
}
