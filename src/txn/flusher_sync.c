/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/macros.h"
#include "txn_flusher_internal.h"

uint64_t rr_flusher_synced_index(const rr_flusher_t *f)
{
	return atomic_load_explicit(&f->synced, memory_order_acquire);
}

void rr_flusher_note_committed(rr_flusher_t *f, uint64_t index)
{
	atomic_store_explicit(&f->committed, index, memory_order_release);
}

void rr_flusher_publish(rr_flusher_t *f, uint64_t synced, bool failed, bool held)
{
	if (rr_mutex_lock(&f->sync_mu) != RR_OK) {
		atomic_store_explicit(&f->synced, synced, memory_order_release);
		atomic_store(&f->failed, failed);
		atomic_store(&f->held_now, held);
		return;
	}

	atomic_store_explicit(&f->synced, synced, memory_order_release);
	atomic_store(&f->failed, failed);
	atomic_store(&f->held_now, held);

	rr_status_t st = rr_cond_broadcast(&f->sync_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&f->sync_mu);
	RR_UNUSED(st);
}

bool rr_flusher_failed(const rr_flusher_t *f)
{
	return atomic_load(&f->failed);
}

bool rr_flusher_full(const rr_flusher_t *f)
{
	return atomic_load(&f->held_now);
}

rr_status_t rr_flusher_wait_synced(rr_flusher_t *f, uint64_t index)
{
	rr_status_t st = rr_mutex_lock(&f->sync_mu);

	if (st != RR_OK) {
		return st;
	}

	while (rr_flusher_synced_index(f) < index && !atomic_load(&f->failed) &&
	       !atomic_load(&f->held_now)) {
		st = rr_cond_timedwait(&f->sync_cv, &f->sync_mu, f->poll_ms);

		if (st != RR_OK && st != RR_ERR_TIMEOUT) {
			break;
		}

		st = RR_OK;
	}

	rr_status_t un = rr_mutex_unlock(&f->sync_mu);

	RR_UNUSED(un);

	if (st != RR_OK) {
		return st;
	}

	if (rr_flusher_synced_index(f) >= index) {
		return RR_OK;
	}

	return atomic_load(&f->failed) ? RR_ERR_IO : RR_ERR_NOSPACE;
}

typedef struct rpc {
	rr_flush_req_t req;
	rr_mutex_t mu;
	rr_cond_t cv;
	bool done;
} rpc_t;

static void rpc_done(rr_flush_req_t *req, rr_status_t st)
{
	rpc_t *r = req->ctx;

	RR_UNUSED(st);

	if (rr_mutex_lock(&r->mu) != RR_OK) {
		return;
	}

	r->done = true;

	rr_status_t un = rr_cond_broadcast(&r->cv);

	RR_UNUSED(un);
	un = rr_mutex_unlock(&r->mu);
	RR_UNUSED(un);
}

/* Submit one request and wait for the flusher to finish it. */
static rr_status_t rpc_run(rr_flusher_t *f, rpc_t *r)
{
	r->req.done = rpc_done;
	r->req.ctx = r;
	r->done = false;

	rr_status_t st = rr_mutex_init(&r->mu);

	if (st != RR_OK) {
		return st;
	}

	st = rr_cond_init(&r->cv);

	if (st == RR_OK) {
		st = rr_flusher_submit(f, &r->req);
	}

	if (st == RR_OK) {
		st = rr_mutex_lock(&r->mu);

		while (st == RR_OK && !r->done) {
			st = rr_cond_wait(&r->cv, &r->mu);
		}

		if (st == RR_OK) {
			st = r->req.status;
		}

		rr_status_t un = rr_mutex_unlock(&r->mu);

		RR_UNUSED(un);
	}

	rr_cond_destroy(&r->cv);
	rr_mutex_destroy(&r->mu);

	return st;
}

rr_status_t rr_flusher_truncate_sync(rr_flusher_t *f, uint64_t from_index)
{
	rpc_t r = {0};

	r.req.op = RR_FLUSH_TRUNCATE;
	r.req.at_index = from_index;

	return rpc_run(f, &r);
}

rr_status_t rr_flusher_read_range_sync(rr_flusher_t *f, uint64_t first, uint32_t max_entries,
                                       uint32_t limit, uint8_t *buf, uint32_t cap, uint32_t *n,
                                       uint32_t *used, uint32_t *needed)
{
	rpc_t r = {0};

	r.req.op = RR_FLUSH_READ_RANGE;
	r.req.at_index = first;
	r.req.read_buf = buf;
	r.req.read_cap = cap;
	r.req.read_max = max_entries;
	r.req.read_limit = limit;

	rr_status_t st = rpc_run(f, &r);

	*n = r.req.read_n;
	*used = r.req.read_used;
	*needed = r.req.payload_len;

	return st;
}

rr_status_t rr_flusher_read_sync(rr_flusher_t *f, uint64_t index, uint8_t *buf, uint32_t cap,
                                 rr_flusher_entry_t *out)
{
	rpc_t r = {0};

	r.req.op = RR_FLUSH_READ;
	r.req.at_index = index;
	r.req.read_buf = buf;
	r.req.read_cap = cap;

	rr_status_t st = rpc_run(f, &r);

	out->kind = r.req.kind;
	out->term = r.req.term;
	out->payload_len = r.req.payload_len;

	return st;
}
