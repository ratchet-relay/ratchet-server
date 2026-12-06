/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/macros.h"
#include "txn_flusher_internal.h"

void rr_flusher_wake(rr_flusher_t *f)
{
	if (!atomic_load(&f->sleeping)) {
		return;
	}

	if (rr_mutex_lock(&f->mu) != RR_OK) {
		return;
	}

	rr_status_t st = rr_cond_signal(&f->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&f->mu);
	RR_UNUSED(st);
}

rr_status_t rr_flusher_submit(rr_flusher_t *f, rr_flush_req_t *req)
{
	if (req->done == NULL || atomic_load(&f->stopping)) {
		return RR_ERR_INVALID;
	}

	rr_flush_req_t *old = atomic_load(&f->head);

	do {
		req->next = old;
	} while (!atomic_compare_exchange_weak(&f->head, &old, req));

	rr_flusher_wake(f);
	return RR_OK;
}
