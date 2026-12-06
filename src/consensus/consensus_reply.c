/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"

rr_status_t rr_cons_replies_init(rr_consensus_t *c)
{
	c->replies = rr_zalloc(RR_MEM_CONSENSUS, RR_CONSENSUS_PENDING_REPLIES, sizeof(*c->replies));

	return c->replies != NULL ? RR_OK : RR_ERR_NOMEM;
}

void rr_cons_replies_free(rr_consensus_t *c)
{
	rr_free(c->replies);
	c->replies = NULL;
	c->reply_count = 0;
}

rr_status_t rr_cons_reply(rr_consensus_t *c, int32_t to, const rr_consensus_msg_t *msg,
                          uint64_t needed)
{
	if (c->reply_count == 0 && needed <= c->ops.synced_index(c->ops.ctx)) {
		return c->ops.send(c->ops.ctx, to, msg);
	}

	if (c->reply_count == RR_CONSENSUS_PENDING_REPLIES) {
		RR_LOG_WARN("a reply to node %d is dropped: the log sync is behind", (int) to);

		return RR_OK;
	}

	rr_cons_reply_t *r =
	    &c->replies[(c->reply_head + c->reply_count) % RR_CONSENSUS_PENDING_REPLIES];

	r->to = to;
	r->needed = needed;
	r->msg = *msg;
	c->reply_count++;

	return RR_OK;
}

/* A later reply never overtakes an earlier one: the leader reads them in order. */
rr_status_t rr_cons_replies_flush(rr_consensus_t *c)
{
	uint64_t synced = c->ops.synced_index(c->ops.ctx);

	while (c->reply_count > 0) {
		const rr_cons_reply_t *r = &c->replies[c->reply_head];

		if (r->needed > synced) {
			break;
		}

		rr_status_t st = c->ops.send(c->ops.ctx, r->to, &r->msg);

		c->reply_head = (c->reply_head + 1) % RR_CONSENSUS_PENDING_REPLIES;
		c->reply_count--;

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}
