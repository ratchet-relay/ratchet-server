/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "consensus_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

/* The library's log store. The window holds entries. The writer thread owns the file. */

static void *log_init(void *raft, void *arg)
{
	RR_UNUSED(raft);

	return arg;
}

static void log_free(void *log)
{
	rr_consensus_t *c = log;

	rr_cons_window_free(&c->win);
	rr_cons_pins_free(&c->pins);
}

static void log_reset(void *log, raft_index_t first_idx, raft_term_t term)
{
	rr_consensus_t *c = log;

	RR_UNUSED(term);
	rr_cons_window_reset(&c->win, (uint64_t) first_idx - 1);
	rr_cons_pins_free(&c->pins);
	c->unwritten_from = 0;
}

static int log_append(void *log, raft_entry_t *entry)
{
	rr_consensus_t *c = log;
	rr_consensus_entry_t view;
	uint64_t index = rr_cons_window_last(&c->win) + 1;

	if (!rr_cons_entry_view(entry, index, &view)) {
		return RAFT_ERR_MISUSE;
	}

	rr_status_t st = rr_cons_window_push(&c->win, entry);

	if (st != RR_OK) {
		return RAFT_ERR_NOMEM;
	}

	/* An entry behind one the writer refused waits in the window too: the writer keeps order. */
	if (c->unwritten_from == 0) {
		st = c->ops.write(c->ops.ctx, &view);
		c->unwritten_from = st == RR_ERR_NOSPACE ? index : 0;
		st = st == RR_ERR_NOSPACE ? RR_OK : st;
	}

	if (st != RR_OK) {
		rr_cons_window_pop_from(&c->win, index);

		return RAFT_ERR_SHUTDOWN;
	}

	return 0;
}

rr_status_t rr_cons_log_write_held(rr_consensus_t *c)
{
	uint64_t last = rr_cons_window_last(&c->win);

	while (c->unwritten_from != 0 && c->unwritten_from <= last) {
		rr_consensus_entry_t view;
		raft_entry_t *e = rr_cons_window_get(&c->win, c->unwritten_from);

		if (e == NULL || !rr_cons_entry_view(e, c->unwritten_from, &view)) {
			return RR_ERR_CORRUPT;
		}

		rr_status_t st = c->ops.write(c->ops.ctx, &view);

		if (st == RR_ERR_NOSPACE) {
			return RR_OK;
		}

		if (st != RR_OK) {
			return st;
		}

		c->unwritten_from++;
	}

	c->unwritten_from = 0;

	return RR_OK;
}

bool rr_consensus_rewrite_from(rr_consensus_t *c, uint64_t index, uint64_t term)
{
	const raft_entry_t *e = rr_cons_window_get(&c->win, index);

	/* Same index and term is the same entry: anything else replaced what was given back. */
	if (e == NULL || (uint64_t) e->term != term) {
		return false;
	}

	if (c->unwritten_from == 0 || index < c->unwritten_from) {
		c->unwritten_from = index;
	}

	return true;
}

bool rr_consensus_writes_wait(const rr_consensus_t *c)
{
	return c->unwritten_from != 0;
}

static int log_poll(void *log, raft_index_t first_idx)
{
	rr_consensus_t *c = log;

	rr_cons_window_trim(&c->win, (uint64_t) first_idx - 1);

	return 0;
}

/* Truncate the file first, then release the bytes: the writer's queue is ordered. */
static int log_pop(void *log, raft_index_t from_idx)
{
	rr_consensus_t *c = log;

	if (c->ops.truncate == NULL || (uint64_t) from_idx <= c->win.base) {
		return RAFT_ERR_MISUSE;
	}

	if (c->ops.truncate(c->ops.ctx, (uint64_t) from_idx) != RR_OK) {
		return RAFT_ERR_SHUTDOWN;
	}

	rr_cons_window_pop_from(&c->win, (uint64_t) from_idx);

	if (c->unwritten_from >= (uint64_t) from_idx) {
		c->unwritten_from = 0;
	}

	return 0;
}

typedef struct read_ctx {
	raft_entry_t **out;
	size_t n;
	size_t cap;
	uint64_t bytes;
} read_ctx_t;

static rr_status_t read_visit(void *ctx, const rr_consensus_entry_t *e)
{
	read_ctx_t *rc = ctx;
	int type = rr_cons_type_for_entry(e->kind, e->payload, e->payload_len);

	if (type < 0) {
		return RR_ERR_CORRUPT;
	}

	if (rc->n >= rc->cap) {
		return RR_ERR_INVALID;
	}

	raft_entry_t *r = raft_entry_new(e->payload_len);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	r->type = type;
	r->term = (raft_term_t) e->term;

	if (e->payload_len > 0) {
		memcpy(r->data, e->payload, e->payload_len);
	}

	rc->out[rc->n++] = r;
	rc->bytes += e->payload_len;

	return RR_OK;
}

static void warn_failed_read(rr_consensus_t *c, uint64_t idx, rr_status_t st)
{
	uint64_t now = c->ops.monotonic_us(c->ops.ctx);

	if (now < c->read_warn_until_us) {
		return;
	}

	c->read_warn_until_us = now + RR_CONSENSUS_READ_WARN_US;
	RR_LOG_WARN("a read of the log from index %llu failed, status %d: what needs the entry waits "
	            "for a read that works",
	            (unsigned long long) idx, (int) st);
}

/* One read for the entries on disk. Those are always older than the window. */
static size_t get_from_disk(rr_consensus_t *c, uint64_t idx, size_t max_n, uint32_t max_bytes,
                            raft_entry_t **out)
{
	uint64_t span = c->win.base - idx + 1;
	uint64_t want = span < max_n ? span : max_n;
	read_ctx_t rc = {.out = out, .cap = want > UINT32_MAX ? UINT32_MAX : (size_t) want};
	rr_status_t st = c->ops.read(c->ops.ctx, idx, (uint32_t) rc.cap, max_bytes, read_visit, &rc);

	if (st != RR_OK) {
		for (size_t i = 0; i < rc.n; i++) {
			raft_entry_release(out[i]);
		}

		if (st != RR_ERR_NOT_FOUND) {
			warn_failed_read(c, idx, st);
		}

		return 0;
	}

	return rc.n;
}

size_t rr_cons_get_many(rr_consensus_t *c, uint64_t idx, size_t max_n, uint64_t max_bytes,
                        raft_entry_t **out)
{
	size_t n = 0;
	uint64_t bytes = 0;

	if (idx == 0 || max_n == 0) {
		return 0;
	}

	if (idx <= c->win.base) {
		if (c->ops.read == NULL) {
			return 0;
		}

		uint32_t cap = max_bytes > UINT32_MAX ? UINT32_MAX : (uint32_t) max_bytes;
		size_t k = get_from_disk(c, idx, max_n, cap, out);

		for (size_t i = 0; i < k; i++) {
			bytes += out[i]->data_len;
		}

		n = k;

		/* A short read means the byte cap or the end of the log: the window is not next. */
		if (n < max_n && idx + n <= c->win.base) {
			return n;
		}
	}

	while (n < max_n) {
		raft_entry_t *e = rr_cons_window_get(&c->win, idx + n);

		if (e == NULL || (n > 0 && bytes + e->data_len > max_bytes)) {
			break;
		}

		raft_entry_hold(e);
		out[n++] = e;
		bytes += e->data_len;
	}

	return n;
}

raft_entry_t *rr_cons_get(rr_consensus_t *c, uint64_t idx)
{
	raft_entry_t *e = NULL;

	return rr_cons_get_many(c, idx, 1, UINT64_MAX, &e) == 1 ? e : NULL;
}

static raft_entry_t *log_get(void *log, raft_index_t idx)
{
	return rr_cons_get(log, (uint64_t) idx);
}

static raft_index_t log_get_batch(void *log, raft_index_t idx, raft_index_t entries_n,
                                  raft_entry_t **entries)
{
	rr_consensus_t *c = log;

	if (idx <= 0 || entries_n <= 0) {
		return 0;
	}

	return (raft_index_t) rr_cons_get_many(c, (uint64_t) idx, (size_t) entries_n, c->append_bytes,
	                                       entries);
}

static raft_index_t log_first_idx(void *log)
{
	rr_consensus_t *c = log;

	return (raft_index_t) c->win.base + 1;
}

static raft_index_t log_current_idx(void *log)
{
	rr_consensus_t *c = log;

	return (raft_index_t) rr_cons_window_last(&c->win);
}

static raft_index_t log_count(void *log)
{
	rr_consensus_t *c = log;

	return (raft_index_t) c->win.count;
}

static int log_sync(void *log)
{
	rr_consensus_t *c = log;
	uint64_t last = rr_cons_window_last(&c->win);

	/* A follower answers after the writer has synced, from the tick. See consensus_reply.c. */
	if (c->in_append || last == 0) {
		return 0;
	}

	return c->ops.wait_synced(c->ops.ctx, last) == RR_OK ? 0 : -1;
}

const raft_log_impl_t rr_cons_log_impl = {
    .init = log_init,
    .free = log_free,
    .reset = log_reset,
    .append = log_append,
    .poll = log_poll,
    .pop = log_pop,
    .get = log_get,
    .get_batch = log_get_batch,
    .first_idx = log_first_idx,
    .current_idx = log_current_idx,
    .count = log_count,
    .sync = log_sync,
};
