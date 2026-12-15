/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stddef.h>
#include <string.h>

#include "net_client_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"

/* Request slots per slab of the pool of a loop. A guess: 16 slots of 4.4 KB are 71 KB. */
#define REQS_PER_SLAB 16u

/* The server space starts here, aligned for any type it may hold. */
#define SERVER_AT                                                                                  \
	((sizeof(rr_net_conn_req_t) + _Alignof(max_align_t) - 1u) / _Alignof(max_align_t) *            \
	 _Alignof(max_align_t))

_Static_assert(offsetof(rr_net_conn_req_t, pub) == 0, "the slot starts with its public part");

size_t rr_net_conn_req_bytes(size_t req_bytes)
{
	return SERVER_AT + req_bytes;
}

size_t rr_net_client_slot_bytes(size_t req_bytes)
{
	return rr_net_conn_req_bytes(req_bytes);
}

static void init(rr_net_conn_req_t *r, uint8_t *mem, size_t req_bytes, rr_net_client_slot_t *slot,
                 bool pooled)
{
	r->slot = slot;
	r->pooled = pooled;
	r->pub.server = req_bytes > 0 ? mem + SERVER_AT : NULL;
}

rr_net_conn_req_t *rr_net_conn_req_create(size_t req_bytes, rr_net_client_slot_t *slot)
{
	uint8_t *mem = rr_zalloc(RR_MEM_NET, 1, SERVER_AT + req_bytes);

	if (mem == NULL) {
		return NULL;
	}

	rr_net_conn_req_t *r = (rr_net_conn_req_t *) (void *) mem;

	init(r, mem, req_bytes, slot, false);
	return r;
}

/* Made at the first request beyond the first of a connection: a node with no pipelining has none.
 */
static bool pool_ready(rr_net_client_loop_t *lp)
{
	if (lp->reqs != NULL) {
		return true;
	}

	const rr_net_clients_t *cl = lp->owner;
	size_t per_loop = (cl->cap + cl->loop_count - 1u) / cl->loop_count;
	/* Bounds the slab table; memory follows use, and a full pool makes a request wait. */
	rr_pool_config_t pc = {
	    RR_MEM_NET, rr_net_conn_req_bytes(cl->hooks.req_bytes), REQS_PER_SLAB,
	    (uint32_t) ((per_loop * (RR_NET_CLIENT_IN_FLIGHT_MAX - 1u) + REQS_PER_SLAB - 1u) /
		            REQS_PER_SLAB)};
	rr_status_t st = rr_pool_create(&pc, &lp->reqs);

	if (st != RR_OK) {
		RR_LOG_WARN("client loop %u: no request pool, status %d: requests wait their turn",
		            (unsigned) lp->index, (int) st);
		lp->reqs = NULL;
		return false;
	}

	return true;
}

rr_net_conn_req_t *rr_net_conn_req_get(rr_net_client_slot_t *slot)
{
	if (!pool_ready(slot->loop)) {
		return NULL;
	}

	uint8_t *mem = rr_pool_get(slot->loop->reqs);

	if (mem == NULL) {
		return NULL;
	}

	rr_net_conn_req_t *r = (rr_net_conn_req_t *) (void *) mem;

	memset(r, 0, sizeof(*r));
	init(r, mem, slot->owner->hooks.req_bytes, slot, true);
	return r;
}

void rr_net_conn_req_put(rr_net_conn_req_t *r)
{
	rr_free(r->body);
	r->body = NULL;
	r->next = NULL;

	if (r->pooled) {
		rr_pool_put(r->slot->loop->reqs, r);
	}
}

void rr_net_client_complete(rr_net_client_req_t *req)
{
	rr_net_client_loop_complete((rr_net_conn_req_t *) req);
}

void rr_net_conn_req_destroy(rr_net_conn_req_t *r)
{
	if (r != NULL) {
		rr_free(r->body);
	}

	rr_free(r);
}
