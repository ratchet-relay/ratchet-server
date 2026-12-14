/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stddef.h>

#include "net_client_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"

/* The server space starts here, aligned for any type it may hold. */
#define SERVER_AT                                                                                  \
	((sizeof(rr_net_conn_req_t) + _Alignof(max_align_t) - 1u) / _Alignof(max_align_t) *            \
	 _Alignof(max_align_t))

_Static_assert(offsetof(rr_net_conn_req_t, pub) == 0, "the slot starts with its public part");

rr_net_conn_req_t *rr_net_conn_req_create(size_t req_bytes)
{
	uint8_t *mem = rr_zalloc(RR_MEM_NET, 1, SERVER_AT + req_bytes);

	if (mem == NULL) {
		return NULL;
	}

	rr_net_conn_req_t *r = (rr_net_conn_req_t *) (void *) mem;

	if (rr_mutex_init(&r->mu) != RR_OK) {
		rr_free(mem);
		return NULL;
	}

	if (rr_cond_init(&r->cv) != RR_OK) {
		rr_mutex_destroy(&r->mu);
		rr_free(mem);
		return NULL;
	}

	r->pub.server = req_bytes > 0 ? mem + SERVER_AT : NULL;
	return r;
}

bool rr_net_conn_req_wait(rr_net_conn_req_t *r)
{
	if (rr_mutex_lock(&r->mu) != RR_OK) {
		return false;
	}

	rr_status_t st = RR_OK;

	while (!r->done && st == RR_OK) {
		st = rr_cond_wait(&r->cv, &r->mu);
	}

	r->done = false;

	rr_status_t un = rr_mutex_unlock(&r->mu);

	return st == RR_OK && un == RR_OK;
}

void rr_net_client_complete(rr_net_client_req_t *req)
{
	rr_net_conn_req_t *r = (rr_net_conn_req_t *) req;

	if (rr_mutex_lock(&r->mu) != RR_OK) {
		RR_LOG_ERROR("cannot complete a client request: the lock failed");
		return;
	}

	r->done = true;

	rr_status_t st = rr_cond_signal(&r->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&r->mu);
	RR_UNUSED(st);
}

void rr_net_conn_req_destroy(rr_net_conn_req_t *r)
{
	if (r == NULL) {
		return;
	}

	rr_cond_destroy(&r->cv);
	rr_mutex_destroy(&r->mu);
	rr_free(r);
}
