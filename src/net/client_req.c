/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stddef.h>

#include "net_client_internal.h"
#include "ratchet/core/mem.h"

/* The server space starts here, aligned for any type it may hold. */
#define SERVER_AT                                                                                  \
	((sizeof(rr_net_conn_req_t) + _Alignof(max_align_t) - 1u) / _Alignof(max_align_t) *            \
	 _Alignof(max_align_t))

_Static_assert(offsetof(rr_net_conn_req_t, pub) == 0, "the slot starts with its public part");

rr_net_conn_req_t *rr_net_conn_req_create(size_t req_bytes, rr_net_client_slot_t *slot)
{
	uint8_t *mem = rr_zalloc(RR_MEM_NET, 1, SERVER_AT + req_bytes);

	if (mem == NULL) {
		return NULL;
	}

	rr_net_conn_req_t *r = (rr_net_conn_req_t *) (void *) mem;

	r->slot = slot;
	r->pub.server = req_bytes > 0 ? mem + SERVER_AT : NULL;
	return r;
}

void rr_net_client_complete(rr_net_client_req_t *req)
{
	rr_net_conn_req_t *r = (rr_net_conn_req_t *) req;

	rr_net_client_loop_post(r->slot, true);
}

void rr_net_conn_req_destroy(rr_net_conn_req_t *r)
{
	rr_free(r);
}
