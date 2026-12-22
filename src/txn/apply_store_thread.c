/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/storage/segment.h"
#include "txn_writer_internal.h"

static void kick_cb(void *ctx)
{
	rr_apply_store_kick(ctx);
}

static void wake_raft(apply_store_t *s)
{
	if (s->manual || rr_mutex_lock(&s->mu) != RR_OK) {
		return;
	}

	rr_status_t st = rr_cond_broadcast(&s->raft_cv);

	if (rr_mutex_unlock(&s->mu) != RR_OK || st != RR_OK) {
		RR_LOG_ERROR("cannot wake the apply of a group (group = %u)", (unsigned) s->group_id);
	}
}

/* Nothing more is stored: the Raft thread hears of st. */
static void fail(apply_store_t *s, rr_status_t st)
{
	s->failed = true;

	if (s->fail_first != RR_OK) {
		return;
	}

	s->fail_first = st != RR_OK ? st : RR_ERR_IO;
	RR_LOG_ERROR("the store of a group failed, status %d: it stores no entry until a restart "
	             "(group = %u, log index = %llu)",
	             (int) s->fail_first, (unsigned) s->group_id,
	             (unsigned long long) s->applied_index + 1u);
	atomic_store_explicit(&s->fail_st, (int) s->fail_first, memory_order_release);
	wake_raft(s);
	s->woke_notes = true;
}

static apply_directive_t *peek(const apply_store_t *s)
{
	return atomic_load_explicit(&s->dir_head->next, memory_order_acquire);
}

/* The head directive is taken: it becomes the stub, the one before is freed. */
static void pop(apply_store_t *s)
{
	apply_directive_t *next = peek(s);

	rr_free(s->dir_head);
	s->dir_head = next;
}

/* Run the directives that wait for an entry already stored. A failed store returns them all. */
static void run_due(apply_store_t *s)
{
	for (apply_directive_t *d = peek(s); d != NULL; d = peek(s)) {
		if (!s->failed && (d->kind == APPLY_DIRECT_VERDICT || d->index > s->applied_index)) {
			return;
		}

		pop(s);

		if (d->kind == APPLY_DIRECT_VERDICT) {
			rr_apply_verdict_free(&d->verdict);
		} else if (d->kind == APPLY_DIRECT_CHECKPOINT) {
			rr_apply_store_ckpt(s, d->ckpt);
		} else if (!s->failed) {
			rr_status_t st = rr_apply_store_writeback(s);

			if (st != RR_OK) {
				RR_LOG_ERROR("cannot start writing the topic segments to disk, status %d (group "
				             "= %u)",
				             (int) st, (unsigned) s->group_id);
			}
		}
	}
}

/* Store te. se: its ring entry; NULL for an entry read from the log, whose role a directive has. */
static void store_one(apply_store_t *s, const rr_txlog_entry_t *te, const apply_sentry_t *se)
{
	apply_directive_t *d = peek(s);
	apply_verdict_t none = {.index = te->index};
	apply_verdict_t *v = &none;

	RR_ASSERT(d == NULL || d->kind != APPLY_DIRECT_VERDICT || d->index >= te->index);

	if (d != NULL && d->kind == APPLY_DIRECT_VERDICT && d->index == te->index) {
		v = &d->verdict;
	}

	if (se != NULL) {
		s->role = se->group_role;
	} else if (v != &none) {
		s->role = d->group_role;
	}

	rr_status_t st = rr_apply_store_entry(s, te, v);

	if (v != &none) {
		rr_apply_verdict_free(v);
		pop(s);
	}

	if (st != RR_OK && !s->gave_up) {
		fail(s, st);
	}

	if (st == RR_OK) {
		atomic_store_explicit(&s->stored, te->index, memory_order_release);
	}
}

static void store_hot(apply_store_t *s, const apply_sentry_t *se)
{
	rr_txlog_entry_t te = {.index = se->index,
	                       .term = se->term,
	                       .kind = se->kind,
	                       .group_id = s->group_id,
	                       .payload = se->payload,
	                       .payload_len = se->payload_len};

	s->cold_open = false;
	store_one(s, &te, se);
}

static bool drain_pending(apply_store_t *s)
{
	return atomic_load_explicit(&s->drain_req, memory_order_acquire) >
	       atomic_load_explicit(&s->drained, memory_order_relaxed);
}

/* No memory for the entry the store must read: say so each second, answer a drain, try again. */
static void cold_nomem(apply_store_t *s, size_t need)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) == RR_OK &&
	    (!s->cold_nomem || now - s->cold_nomem_us >= APPLY_COLD_LOG_US)) {
		RR_LOG_ERROR("the store of a group has no memory for an entry of %zu bytes read from the "
		             "log; it tries again each second (group = %u)",
		             need, (unsigned) s->group_id);
		s->cold_nomem_us = now;
	}

	s->cold_nomem = true;
	rr_apply_store_answer_stalled(s, RR_ERR_NOMEM);
}

/*
 * Every cold buffer holds entries not yet written. A pending drain writes them, and is answered
 * here when a writer is stalled. True: there is room now. False: come back at the next kick.
 */
static bool cold_wait(apply_store_t *s)
{
	if (!drain_pending(s)) {
		return false;
	}

	rr_status_t st = rr_apply_writer_drain(s);

	if (s->failed) {
		fail(s, st);
		return false;
	}

	if (st != RR_OK) {
		rr_apply_store_answer_stalled(s, st);
		return false;
	}

	return true;
}

/* Store the entry at index, which is not in the ring, from the log. False: leave the loop. */
static bool store_cold(apply_store_t *s, uint64_t index)
{
	rr_txlog_entry_t got = {0};
	bool wait = false;
	size_t need = 0;

	if (atomic_load(&s->no_cold)) {
		s->gave_up = true;
		return false;
	}

	rr_status_t st = rr_apply_store_cold_next(s, index, &got, &wait, &need);

	if (st == RR_ERR_NOMEM) {
		cold_nomem(s, need);
		return false;
	}

	if (st == RR_OK && wait) {
		return cold_wait(s);
	}

	/* The log reader checks both itself: this guards any other cold read. */
	if (st == RR_OK && (got.index != index || got.group_id != s->group_id)) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("the store of a group cannot read log index %llu, status %d (group = %u)",
		             (unsigned long long) index, (int) st, (unsigned) s->group_id);
		fail(s, st);
		return false;
	}

	if (s->cold_nomem) {
		RR_LOG_INFO("the store of a group has memory again for the entries it reads from the log "
		            "(group = %u)",
		            (unsigned) s->group_id);
		s->cold_nomem = false;
	}

	rr_txlog_entry_t te = {.index = index,
	                       .term = got.term,
	                       .kind = got.kind,
	                       .group_id = s->group_id,
	                       .payload = got.payload,
	                       .payload_len = got.payload_len};

	if (!s->cold_open) {
		s->cold_open = true;
		atomic_fetch_add_explicit(&s->cold_episodes, 1u, memory_order_relaxed);
	}

	atomic_fetch_add_explicit(&s->cold_entries, 1u, memory_order_relaxed);
	store_one(s, &te, NULL);
	return true;
}

/* The store has caught up: free the cold buffers once no queued run reads them. */
static void cold_end(apply_store_t *s, uint64_t decided)
{
	if (s->applied_index < decided) {
		return;
	}

	s->cold_open = false;

	if (s->cold_bufs[0].data == NULL) {
		return;
	}

	uint64_t written = rr_apply_writer_written(s);

	for (uint32_t i = 0; i < APPLY_COLD_BUFS; i++) {
		if (s->cold_bufs[i].used != 0 && written < s->cold_bufs[i].last) {
			return;
		}
	}

	rr_apply_store_cold_free(s);
}

void rr_apply_store_written(apply_store_t *s)
{
	uint64_t written = rr_apply_writer_written(s);

	atomic_store_explicit(&s->written, written, memory_order_release);
}

/* Publish the written index; wake the server for what moved. */
static void publish(apply_store_t *s)
{
	rr_apply_store_written(s);

	uint64_t epoch = atomic_load_explicit(&s->visible_epoch, memory_order_relaxed);

	if (epoch == s->woke_epoch && !s->woke_notes) {
		return;
	}

	s->woke_epoch = epoch;
	s->woke_notes = false;

	if (s->wake != NULL) {
		s->wake(s->wake_ctx);
	}
}

static void poll_writers(apply_store_t *s)
{
	if (s->writer_count == 0 || s->failed) {
		return;
	}

	rr_status_t st = rr_apply_writer_poll(s);

	if (st != RR_OK || s->failed) {
		fail(s, st);
	}
}

void rr_apply_store_answer_stalled(apply_store_t *s, rr_status_t st)
{
	uint64_t req = atomic_load_explicit(&s->drain_req, memory_order_acquire);

	if (req <= atomic_load_explicit(&s->drained, memory_order_relaxed)) {
		return;
	}

	publish(s);
	s->drain_st = st;
	atomic_store_explicit(&s->drained, req, memory_order_release);
	wake_raft(s);
}

/* A drain asked by the Raft thread: write every queued run, then answer. False: store first. */
static bool answer_drain(apply_store_t *s)
{
	uint64_t req = atomic_load_explicit(&s->drain_req, memory_order_acquire);

	if (req <= atomic_load_explicit(&s->drained, memory_order_relaxed)) {
		return true;
	}

	/* Entries pushed before the request may have come after the store loop last looked. */
	if (!s->failed && !s->gave_up &&
	    s->applied_index < atomic_load_explicit(&s->decided, memory_order_acquire)) {
		return false;
	}

	/* A checkpoint begun before the request posts its SYNC first: the drain takes its acks. */
	run_due(s);

	rr_status_t st = s->failed ? s->fail_first : rr_apply_writer_drain(s);

	if (s->failed) {
		fail(s, st);
		st = s->fail_first;
	}

	publish(s);
	s->drain_st = st;
	atomic_store_explicit(&s->drained, req, memory_order_release);
	return true;
}

static void step(apply_store_t *s)
{
	bool waits = false;

	do {
		uint64_t decided = 0;

		for (;;) {
			/* Read before run_due: what must run before an entry is queued before its push. */
			decided = atomic_load_explicit(&s->decided, memory_order_acquire);

			run_due(s);
#ifdef RR_TEST_HOOKS

			if (s->test_step != NULL) {
				s->test_step(s->wake_ctx, 0);
			}
#endif

			if (s->failed || s->gave_up || s->applied_index >= decided) {
				break;
			}

			uint64_t index = s->applied_index + 1u;
			const apply_sentry_t *se = &s->ring[index & s->ring_mask];

			/* A skipped entry left its slot to an older one: indexes never repeat in a store. */
			if (se->index == index) {
				store_hot(s, se);
			} else if (!store_cold(s, index)) {
				waits = !s->failed && !s->gave_up;
				break;
			}

			poll_writers(s);
			publish(s);
		}

		poll_writers(s);
		run_due(s);
		cold_end(s, decided);

		if (s->failed) {
			fail(s, RR_ERR_IO);
		}
#ifdef RR_TEST_HOOKS

		if (s->test_step != NULL) {
			s->test_step(s->wake_ctx, 1);
		}
#endif
	} while (!answer_drain(s) && !waits);

	publish(s);
}

void rr_apply_store_run(apply_store_t *s, bool wait)
{
	for (;;) {
		uint64_t seen = atomic_load(&s->kicks);

		step(s);

		if (!wait) {
			return;
		}

		if (rr_mutex_lock(&s->mu) != RR_OK) {
			RR_LOG_ERROR("the store of a group cannot lock its queue and stops (group = %u)",
			             (unsigned) s->group_id);
			return;
		}

		rr_status_t st = rr_cond_broadcast(&s->raft_cv);

		while (st == RR_OK && !atomic_load(&s->stopping) && atomic_load(&s->kicks) == seen) {
			if (!s->cold_nomem) {
				st = rr_cond_wait(&s->cv, &s->mu);
				continue;
			}

			/* Nothing kicks the store when memory is back. */
			st = rr_cond_timedwait(&s->cv, &s->mu, APPLY_COLD_LOG_US / 1000u);

			if (st == RR_ERR_TIMEOUT) {
				st = RR_OK;
				break;
			}
		}

		bool stop = atomic_load(&s->stopping);

		if (rr_mutex_unlock(&s->mu) != RR_OK || st != RR_OK) {
			RR_LOG_ERROR("the store of a group cannot wait for its queue and stops (group = %u)",
			             (unsigned) s->group_id);
			return;
		}

		if (stop) {
			return;
		}
	}
}

static void *store_main(void *arg)
{
	rr_apply_store_run(arg, true);
	return NULL;
}

/* What start made: the lock and the rings stay until the apply is destroyed. */
static rr_status_t make(apply_store_t *s, uint32_t entries, bool own_buf)
{
	rr_status_t st = rr_mutex_init(&s->mu);

	if (st != RR_OK) {
		return st;
	}

	st = rr_cond_init(&s->cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&s->mu);
		return st;
	}

	st = rr_cond_init(&s->raft_cv);

	if (st != RR_OK) {
		rr_cond_destroy(&s->cv);
		rr_mutex_destroy(&s->mu);
		return st;
	}

	s->ring = rr_zalloc(RR_MEM_TXN, entries, sizeof(*s->ring));
	s->notes = rr_zalloc(RR_MEM_TXN, APPLY_STORE_NOTES, sizeof(*s->notes));
	s->dir_head = rr_zalloc(RR_MEM_TXN, 1, sizeof(*s->dir_head));
	s->own_segment_buf = own_buf ? rr_alloc(RR_MEM_SEGMENT, RR_SEGMENT_BUF_BYTES) : NULL;

	if (s->ring != NULL && s->notes != NULL && s->dir_head != NULL &&
	    (!own_buf || s->own_segment_buf != NULL)) {
		return RR_OK;
	}

	rr_free(s->ring);
	rr_free(s->notes);
	rr_free(s->dir_head);
	rr_free(s->own_segment_buf);
	s->ring = NULL;
	s->notes = NULL;
	s->dir_head = NULL;
	s->own_segment_buf = NULL;
	rr_cond_destroy(&s->raft_cv);
	rr_cond_destroy(&s->cv);
	rr_mutex_destroy(&s->mu);
	return RR_ERR_NOMEM;
}

rr_status_t rr_apply_store_start(rr_apply_t *a, const rr_apply_store_config_t *cfg)
{
	apply_store_t *s = &a->store;
	uint32_t entries = cfg->ring_entries == 0 ? APPLY_STORE_RING : cfg->ring_entries;

	if (s->topic_ops.definitions_only) {
		return RR_OK;
	}

	/* A store starts once in the life of an apply. */
	if (s->notes != NULL || entries < 2u || (entries & (entries - 1u)) != 0 ||
	    s->applied_index != a->applied_index) {
		return RR_ERR_INVALID;
	}

	if (rr_apply_stopped(a)) {
		return RR_ERR_IO;
	}

	/* The threads of other groups share the buffer the apply got at create. */
	rr_status_t st = make(s, entries, !cfg->manual);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot make the store of a group, status %d (group = %u)", (int) st,
		             (unsigned) s->group_id);
		return st;
	}

	if (s->own_segment_buf != NULL) {
		s->segment_buf = s->own_segment_buf;
	}

	s->ring_mask = entries - 1u;
	s->dir_tail = s->dir_head;
	atomic_init(&s->dir_head->next, NULL);
	atomic_store(&s->decided, s->applied_index);
	atomic_store(&s->stored, s->applied_index);
	atomic_store(&s->no_cold, false);
	s->cold_read = cfg->cold_read;
	s->cold_ctx = cfg->cold_ctx;
	s->now = cfg->now != NULL ? cfg->now : rr_clock_monotonic_us;
	s->role_told = UINT8_MAX;
	atomic_store(&s->written, rr_apply_writer_written(s));
	atomic_store(&s->fail_st, (int) RR_OK);
	atomic_store(&s->stopping, false);
	s->fail_first = RR_OK;
	s->manual = cfg->manual;
	s->wake = cfg->wake;
	s->wake_ctx = cfg->ctx;
	s->save = cfg->save;
	s->save_ctx = cfg->save_ctx;
#ifdef RR_TEST_HOOKS
	s->test_step = cfg->test_step;
#endif
	s->woke_epoch = atomic_load(&s->visible_epoch);
	a->detach_wait = 0;

	/* The writers wait for a run, so they read wake only after the store queued one. */
	for (uint32_t i = 0; i < s->writer_count; i++) {
		s->writer_wake = s->writers[i].wake;
		s->writer_wake_ctx = s->writers[i].wake_ctx;
		s->writers[i].wake = kick_cb;
		s->writers[i].wake_ctx = s;
	}

	s->running = true;

	if (!cfg->manual) {
		st = rr_thread_create(&s->thread, store_main, s);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start the store of a group, status %d (group = %u)", (int) st,
		             (unsigned) s->group_id);
		s->running = false;

		for (uint32_t i = 0; i < s->writer_count; i++) {
			s->writers[i].wake = s->writer_wake;
			s->writers[i].wake_ctx = s->writer_wake_ctx;
		}

		return st;
	}

	RR_LOG_DEBUG("store started (group = %u, ring = %u%s)", (unsigned) s->group_id,
	             (unsigned) entries, cfg->manual ? ", manual" : "");
	return RR_OK;
}

/* After the join: what the store did not take goes home. */
static void take_leftovers(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	for (apply_directive_t *d = peek(s); d != NULL; d = peek(s)) {
		pop(s);

		if (d->kind == APPLY_DIRECT_VERDICT) {
			rr_apply_verdict_free(&d->verdict);
		} else if (d->kind == APPLY_DIRECT_CHECKPOINT && d->ckpt == a->ckpt) {
			d->ckpt->status = RR_ERR_IO;
			d->ckpt->done = true;
			d->ckpt->returned = true;
		} else if (d->kind == APPLY_DIRECT_CHECKPOINT) {
			rr_apply_ckpt_free(d->ckpt);
		}
	}

	/* A sync that a stalled writer holds: the apply takes its ack inline from now on. */
	if (s->ckpt != NULL && s->ckpt != a->ckpt) {
		rr_apply_ckpt_free(s->ckpt);
		s->ckpt = NULL;
	}
}

void rr_apply_store_stop(rr_apply_t *a)
{
	if (a == NULL || !a->store.running) {
		return;
	}

	apply_store_t *s = &a->store;

	uint64_t left = 0;

	if (rr_apply_store_settle(a, &left) != RR_OK) {
		RR_LOG_WARN("the store of a group stops after a failure (group = %u)",
		            (unsigned) s->group_id);
	}

	if (!s->manual) {
		atomic_store(&s->stopping, true);
		rr_apply_store_kick(s);

		if (rr_thread_join(&s->thread, NULL) != RR_OK) {
			RR_LOG_ERROR("cannot join the store of a group (group = %u)", (unsigned) s->group_id);
		}
	}

	if (rr_apply_store_take_notes(a) != RR_OK) {
		RR_LOG_WARN("a topic op failed as the store of a group stopped (group = %u)",
		            (unsigned) s->group_id);
	}

	left = atomic_load_explicit(&s->decided, memory_order_relaxed) -
	       atomic_load_explicit(&s->stored, memory_order_acquire);

	if (left > 0) {
		RR_LOG_INFO("the store of a group stops with %llu decided entries not stored: the next "
		            "start stores them from the log (group = %u)",
		            (unsigned long long) left, (unsigned) s->group_id);
	}

	take_leftovers(a);

	/* The writers keep kick_cb: a stalled one may still call it until they stop. */
	s->running = false;
	a->detach_wait = 0;
	RR_LOG_DEBUG("store stopped (group = %u)", (unsigned) s->group_id);
}
