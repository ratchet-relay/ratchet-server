/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
#include "txn_flusher_internal.h"

/* Take every queued request, oldest first. */
static rr_flush_req_t *take(rr_flusher_t *f)
{
	rr_flush_req_t *list = atomic_exchange(&f->head, NULL);
	rr_flush_req_t *fifo = NULL;

	while (list != NULL) {
		rr_flush_req_t *next = list->next;

		list->next = fifo;
		fifo = list;
		list = next;
	}

	return fifo;
}

static rr_status_t read_one(rr_flusher_t *f, rr_flush_req_t *req)
{
	rr_txlog_entry_t e;
	rr_status_t st = rr_txlog_read(f->log, req->at_index, &f->rbuf, &e);

	if (st != RR_OK) {
		return st;
	}

	req->kind = e.kind;
	req->term = e.term;
	req->payload_len = e.payload_len;

	if (e.payload_len > req->read_cap) {
		return RR_ERR_INVALID;
	}

	if (e.payload_len > 0) {
		memcpy(req->read_buf, e.payload, e.payload_len);
	}

	return RR_OK;
}

static rr_status_t compact_one(rr_flusher_t *f, rr_flush_req_t *req)
{
	rr_status_t st = rr_txlog_compact(f->log, req->at_index, req->retain_bytes, &req->log_bytes);

	req->first_index = rr_txlog_first_index(f->log);

	return st;
}

#ifdef RR_TEST_HOOKS
void rr_flusher_test_fail_append(rr_flusher_t *f, rr_status_t st)
{
	atomic_store(&f->test_fail_append, (int) st);
}
#endif

static rr_status_t append_one(rr_flusher_t *f, rr_flush_req_t *req)
{
#ifdef RR_TEST_HOOKS
	rr_status_t fail = (rr_status_t) atomic_load(&f->test_fail_append);

	/* A full disk stays full until the test clears it; any other failure happens once. */
	if (fail != RR_ERR_NOSPACE) {
		fail = (rr_status_t) atomic_exchange(&f->test_fail_append, (int) RR_OK);
	}

	if (fail != RR_OK) {
		return fail;
	}
#endif

	if (req->expected_index != 0 && req->expected_index != rr_txlog_last_index(f->log) + 1) {
		return RR_ERR_INVALID;
	}

	rr_txlog_entry_t e = {0};

	e.term = req->term;
	e.kind = req->kind;
	e.payload = req->payload;
	e.payload_len = req->payload_len;

	return rr_txlog_append(f->log, &e, 1, &req->index);
}

/* Queue r behind the append that found the disk full. Only APPEND requests wait there. */
static void hold(rr_flusher_t *f, rr_flush_req_t *r)
{
	r->next = NULL;
	*f->held_tail = r;
	f->held_tail = &r->next;
}

/* Take the waiting appends from the one that would get from_index on: they were never written. */
static rr_flush_req_t *cut_held(rr_flusher_t *f, uint64_t from_index)
{
	uint64_t next = rr_txlog_last_index(f->log) + 1;
	rr_flush_req_t **p = &f->held;

	while (*p != NULL && next < from_index) {
		p = &(*p)->next;
		next++;
	}

	rr_flush_req_t *cut = *p;

	*p = NULL;
	f->held_tail = p;
	return cut;
}

/* Answer every request of list with st, after the requests of the answer list. */
static void answer_all(rr_flush_req_t *list, rr_status_t st, rr_flush_req_t ***tail)
{
	for (rr_flush_req_t *r = list; r != NULL; r = r->next) {
		r->status = st;
	}

	**tail = list;

	while (**tail != NULL) {
		*tail = &(**tail)->next;
	}
}

static void note_full(rr_flusher_t *f)
{
	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	RR_UNUSED(st);
	f->last_try_us = now;

	if (!f->full) {
		f->full = true;
		f->full_since_us = now;
		RR_LOG_ERROR("a new log file found the disk full: appends wait and are tried again every "
		             "%u ms (group = %u)",
		             (unsigned) f->full_retry_ms, (unsigned) f->group_id);
	}
}

/* The disk took an append again. A cut that drops the waiting appends does not show that. */
static void note_not_full(rr_flusher_t *f, bool wrote)
{
	if (!f->full || !wrote || f->held != NULL) {
		return;
	}

	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	RR_UNUSED(st);
	f->full = false;
	RR_LOG_INFO("the log takes appends again after %llu ms of a full disk (group = %u)",
	            (unsigned long long) ((now - f->full_since_us) / 1000u), (unsigned) f->group_id);
}

static rr_status_t run_one(rr_flusher_t *f, rr_flush_req_t *r, rr_flush_req_t ***answer_tail)
{
	if (r->op == RR_FLUSH_READ) {
		return read_one(f, r);
	}

	if (r->op == RR_FLUSH_READ_RANGE) {
		return rr_flusher_read_range_one(f, r);
	}

	if (r->op == RR_FLUSH_COMPACT) {
		f->retry_now = f->held != NULL;
		return compact_one(f, r);
	}

	if (r->op == RR_FLUSH_TRUNCATE) {
		answer_all(cut_held(f, r->at_index), RR_ERR_INVALID, answer_tail);
		return rr_txlog_truncate_suffix(f->log, r->at_index);
	}

	return append_one(f, r);
}

static void flush_batch(rr_flusher_t *f, rr_flush_req_t *batch)
{
	size_t appended = 0;
	size_t total = 0;
	size_t reads = 0;
	uint64_t appended_bytes = 0;
	uint64_t start_us = rr_hooks_active() ? rr_hooks_now_us() : 0;
	uint64_t sync_us = 0;
	uint8_t role = 0;
	bool wrote = false;
	bool failed = atomic_load(&f->failed);
	rr_flush_req_t *answer = NULL;
	rr_flush_req_t **answer_tail = &answer;
	rr_flush_req_t *next = NULL;

	for (rr_flush_req_t *r = batch; r != NULL; r = next) {
		/* After a failure every request answers RR_ERR_IO, and only the failure itself logs. */
		bool skipped = failed;

		next = r->next;
		r->next = NULL;
		total++;

		/* Reads and compactions pass the waiting appends: they reach only entries on disk. */
		if (!failed && f->held != NULL && r->op == RR_FLUSH_APPEND) {
			hold(f, r);
			continue;
		}

		r->status = failed ? RR_ERR_IO : run_one(f, r, &answer_tail);

		if (r->status == RR_ERR_NOSPACE && r->op == RR_FLUSH_APPEND) {
			note_full(f);
			hold(f, r);
			continue;
		}

		*answer_tail = r;
		answer_tail = &r->next;

		bool is_read = r->op == RR_FLUSH_READ || r->op == RR_FLUSH_READ_RANGE;

		reads += is_read ? 1u : 0u;

		if (r->status == RR_OK && !is_read && r->op != RR_FLUSH_COMPACT) {
			appended++;
			appended_bytes += r->op == RR_FLUSH_APPEND ? r->payload_len : 0u;
			wrote = wrote || r->op == RR_FLUSH_APPEND;
			role = r->op == RR_FLUSH_APPEND ? r->ext_role : role;
		} else if (r->status == RR_ERR_INVALID && is_read) {
			/* The read buffer is too small and payload_len holds the size: the caller grows it. */
			RR_LOG_DEBUG("log read needs %u bytes", (unsigned) r->payload_len);
		} else if (r->status == RR_ERR_INVALID || r->status == RR_ERR_NOT_FOUND) {
			RR_LOG_WARN("flush request rejected, status %d", (int) r->status);
		} else if (skipped) {
			RR_LOG_TRACE("flush request refused: the log failed (group = %u)",
			             (unsigned) f->group_id);
		} else if (r->status != RR_OK && is_read) {
			RR_LOG_ERROR("log read failed, status %d (group = %u)", (int) r->status,
			             (unsigned) f->group_id);
		} else if (r->status != RR_OK) {
			RR_LOG_ERROR("log write failed, status %d: the log takes no more writes (group = %u)",
			             (int) r->status, (unsigned) f->group_id);
			failed = true;
		}
	}

	rr_status_t sync_st = RR_OK;

	if (appended > 0) {
		uint64_t sync_start = start_us != 0 ? rr_hooks_now_us() : 0;

		sync_st = rr_txlog_sync(f->log);
		sync_us = start_us != 0 ? rr_hooks_now_us() - sync_start : 0;

		if (sync_st != RR_OK) {
			RR_LOG_ERROR("log sync failed, status %d, %zu entries not durable: the log takes no "
			             "more writes (group = %u)",
			             (int) sync_st, appended, (unsigned) f->group_id);
			failed = true;
		}
	}

	note_not_full(f, wrote && sync_st == RR_OK);

	uint64_t synced = rr_txlog_synced_index(f->log);

	RR_LOG_TRACE("flushed batch: %zu requests, %zu appended, synced index %llu", total, appended,
	             (unsigned long long) synced);
	rr_flusher_publish(f, synced, failed, f->held != NULL);

	if (start_us != 0 && appended > 0) {
		rr_ext_flush_event_t ev = {0};

		ev.size = (uint32_t) sizeof(ev);
		ev.requests = (uint32_t) total;
		ev.appended = (uint32_t) appended;
		ev.reads = (uint32_t) reads;
		ev.appended_bytes = appended_bytes;
		ev.synced_index = synced;
		ev.sync_us = sync_us;
		ev.start_us = start_us;
		ev.group_id = f->group_id;
		ev.group_role = role;
		rr_hooks_after_flush(&ev, sync_st == RR_OK && !failed ? 0 : 1);
	}

	rr_flush_req_t *r = answer;

	while (r != NULL) {
		rr_flush_req_t *after = r->next;

		if (r->status == RR_OK && sync_st != RR_OK) {
			r->status = sync_st;
		}

		r->done(r, r->status);
		r = after;
	}
}

/*
 * Write the synced mark when it is behind the synced or the noted committed index and the interval
 * has passed (or force is set). *wait_ms is how long until it is due, UINT32_MAX when none is
 * pending.
 */
static void mark_if_due(rr_flusher_t *f, bool force, uint32_t *wait_ms)
{
	*wait_ms = UINT32_MAX;

	uint64_t committed = atomic_load_explicit(&f->committed, memory_order_acquire);

	if (f->mark_interval_us == UINT64_MAX || atomic_load(&f->failed) ||
	    !rr_txlog_mark_due(f->log, committed)) {
		return;
	}

	/* The interval is real time: the mark bounds what a real crash can lose. */
	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	if (st == RR_OK && !force && f->marked && now - f->last_mark_us < f->mark_interval_us) {
		uint64_t left_ms = (f->mark_interval_us - (now - f->last_mark_us) + 999u) / 1000u;

		*wait_ms = left_ms < UINT32_MAX ? (uint32_t) left_ms : UINT32_MAX;
		return;
	}

	if (st == RR_OK) {
		st = rr_txlog_mark_synced(f->log, committed);
		f->last_mark_us = now;
		f->marked = true;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("synced mark write failed, status %d, the log is unusable", (int) st);
		rr_flusher_publish(f, rr_txlog_synced_index(f->log), true, false);
	}
}

/*
 * Try the waiting appends again when the retry interval has passed or a compaction ran. *wait_ms
 * is how long until the next try, UINT32_MAX when nothing waits.
 */
static void retry_if_due(rr_flusher_t *f, uint32_t *wait_ms)
{
	*wait_ms = UINT32_MAX;

	if (f->held == NULL) {
		return;
	}

	/* The interval is real time: the disk does not follow a test clock. */
	uint64_t now = 0;
	uint64_t every = (uint64_t) f->full_retry_ms * 1000u;
	rr_status_t st = rr_clock_monotonic_us(&now);

	if (st == RR_OK && !f->retry_now && now - f->last_try_us < every) {
		*wait_ms = (uint32_t) ((every - (now - f->last_try_us) + 999u) / 1000u);
		return;
	}

	rr_flush_req_t *list = f->held;

	f->held = NULL;
	f->held_tail = &f->held;
	f->retry_now = false;
	flush_batch(f, list);
}

/* At stop the waiting appends get RR_ERR_NOSPACE: they were never written. */
static void drop_held(rr_flusher_t *f)
{
	rr_flush_req_t *r = f->held;

	f->held = NULL;
	f->held_tail = &f->held;

	while (r != NULL) {
		rr_flush_req_t *next = r->next;

		r->status = RR_ERR_NOSPACE;
		r->done(r, r->status);
		r = next;
	}
}

static void sleep_until_work(rr_flusher_t *f, uint32_t wait_ms)
{
	if (rr_mutex_lock(&f->mu) != RR_OK) {
		return;
	}

	atomic_store(&f->sleeping, true);

	if (atomic_load(&f->head) == NULL && !atomic_load(&f->stopping)) {
		rr_status_t st =
		    rr_cond_timedwait(&f->cv, &f->mu, wait_ms < f->poll_ms ? wait_ms : f->poll_ms);

		RR_UNUSED(st);
	}

	atomic_store(&f->sleeping, false);

	rr_status_t st = rr_mutex_unlock(&f->mu);

	RR_UNUSED(st);
}

void *rr_flusher_run(void *arg)
{
	rr_flusher_t *f = arg;

	for (;;) {
		rr_flush_req_t *batch = take(f);
		uint32_t wait_ms;
		uint32_t retry_ms;

		/* A steady stream of reads must not keep the waiting appends from their next try. */
		if (batch != NULL) {
			flush_batch(f, batch);
			retry_if_due(f, &retry_ms);
			mark_if_due(f, false, &wait_ms);
			continue;
		}

		if (atomic_load(&f->stopping)) {
			batch = take(f);

			if (batch == NULL) {
				drop_held(f);
				mark_if_due(f, true, &wait_ms);
				break;
			}

			flush_batch(f, batch);
			mark_if_due(f, false, &wait_ms);
			continue;
		}

		retry_if_due(f, &retry_ms);
		mark_if_due(f, false, &wait_ms);
		sleep_until_work(f, wait_ms < retry_ms ? wait_ms : retry_ms);
	}

	return NULL;
}
