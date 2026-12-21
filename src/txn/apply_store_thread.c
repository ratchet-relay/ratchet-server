/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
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

static void fire(const apply_store_t *s, const apply_hook_pending_t *h, int result)
{
	rr_ext_apply_event_t ev = {0};

	ev.size = (uint32_t) sizeof(ev);
	ev.kind = h->kind;
	ev.messages = h->messages;
	ev.payload_bytes = h->payload_bytes;
	ev.index = h->index;
	ev.term = h->term;
	ev.start_us = h->start_us;
	ev.group_id = s->group_id;
	ev.group_role = h->group_role;
	rr_hooks_after_apply(&ev, result);
}

/* Fire the events of the entries at or below written, oldest first; result 1 for every one. */
static void fire_due(apply_store_t *s, uint64_t written, int result)
{
	while (s->hook_count > 0 && (result != 0 || s->hooks[s->hook_head].index <= written)) {
		fire(s, &s->hooks[s->hook_head], result);
		s->hook_head = (s->hook_head + 1u) % s->hook_cap;
		s->hook_count--;
	}
}

/* Keep the event of an entry until the written index passes it. */
static void hook_add(apply_store_t *s, const apply_hook_pending_t *h)
{
	if (s->hook_count == s->hook_cap) {
		size_t cap = s->hook_cap == 0 ? 64u : s->hook_cap * 2u;
		apply_hook_pending_t *grown = rr_alloc(RR_MEM_TXN, cap * sizeof(*grown));

		/* The event is not lost: it fires early, before its runs are written. */
		if (grown == NULL) {
			fire(s, h, 0);
			return;
		}

		for (size_t i = 0; i < s->hook_count; i++) {
			grown[i] = s->hooks[(s->hook_head + i) % s->hook_cap];
		}

		rr_free(s->hooks);
		s->hooks = grown;
		s->hook_head = 0;
		s->hook_cap = cap;
	}

	s->hooks[(s->hook_head + s->hook_count) % s->hook_cap] = *h;
	s->hook_count++;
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
	fire_due(s, 0, 1);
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

static void store_one(apply_store_t *s, uint64_t index)
{
	const apply_sentry_t *se = &s->ring[index & s->ring_mask];
	apply_directive_t *d = peek(s);
	apply_verdict_t none = {.index = index};
	apply_verdict_t *v = &none;

	RR_ASSERT(d == NULL || d->kind != APPLY_DIRECT_VERDICT || d->index >= index);

	if (d != NULL && d->kind == APPLY_DIRECT_VERDICT && d->index == index) {
		v = &d->verdict;
	}

	rr_txlog_entry_t te = {.index = index,
	                       .term = se->term,
	                       .kind = se->kind,
	                       .group_id = s->group_id,
	                       .payload = se->payload,
	                       .payload_len = se->payload_len};

	s->role = se->group_role;

	rr_status_t st = rr_apply_store_entry(s, &te, v);

	if (v != &none) {
		rr_apply_verdict_free(v);
		pop(s);
	}

	if (st != RR_OK && !s->gave_up) {
		fail(s, st);
	}

	/* An entry not stored fires at the stop, with the ones behind it. */
	if (se->start_us != 0 && st == RR_OK) {
		apply_hook_pending_t h = {.index = index,
		                          .term = se->term,
		                          .start_us = se->start_us,
		                          .payload_bytes = se->payload_len,
		                          .messages = s->entry_messages,
		                          .kind = se->kind,
		                          .group_role = se->group_role};

		hook_add(s, &h);
	}

	if (st == RR_OK) {
		atomic_store_explicit(&s->stored, index, memory_order_release);
	}
}

/* Publish the written index and fire what it passed; wake the server for what moved. */
static void publish(apply_store_t *s)
{
	uint64_t written = rr_apply_writer_written(s);

	atomic_store_explicit(&s->written, written, memory_order_release);
	fire_due(s, written, 0);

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
	    s->applied_index < atomic_load_explicit(&s->pushed, memory_order_acquire)) {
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
	do {
		for (;;) {
			/* Read before run_due: what must run before an entry is queued before its push. */
			uint64_t pushed = atomic_load_explicit(&s->pushed, memory_order_acquire);

			run_due(s);
#ifdef RR_TEST_HOOKS

			if (s->test_step != NULL) {
				s->test_step(s->wake_ctx, 0);
			}
#endif

			if (s->failed || s->gave_up || s->applied_index >= pushed) {
				break;
			}

			store_one(s, s->applied_index + 1u);
			poll_writers(s);
			publish(s);
		}

		poll_writers(s);
		run_due(s);

		if (s->failed) {
			fail(s, RR_ERR_IO);
		}
#ifdef RR_TEST_HOOKS

		if (s->test_step != NULL) {
			s->test_step(s->wake_ctx, 1);
		}
#endif
	} while (!answer_drain(s));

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
			st = rr_cond_wait(&s->cv, &s->mu);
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
	atomic_store(&s->pushed, s->applied_index);
	atomic_store(&s->stored, s->applied_index);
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

	rr_free(s->hooks);
	s->hooks = NULL;
	s->hook_head = 0;
	s->hook_count = 0;
	s->hook_cap = 0;
}

void rr_apply_store_stop(rr_apply_t *a)
{
	if (a == NULL || !a->store.running) {
		return;
	}

	apply_store_t *s = &a->store;

	if (rr_apply_store_drain(a) != RR_OK) {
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

	uint64_t left = atomic_load_explicit(&s->pushed, memory_order_relaxed) -
	                atomic_load_explicit(&s->stored, memory_order_acquire);

	if (left > 0) {
		RR_LOG_INFO("the store of a group stops with %llu decided entries not stored: the next "
		            "start stores them from the log (group = %u)",
		            (unsigned long long) left, (unsigned) s->group_id);
	}

	fire_due(s, atomic_load_explicit(&s->written, memory_order_acquire), 0);

	if (s->hook_count > 0) {
		RR_LOG_WARN("the store of a group stops with %zu entries not written to the segment "
		            "files: their after_apply events report a failure (group = %u)",
		            s->hook_count, (unsigned) s->group_id);
		fire_due(s, 0, 1);
	}

	/* Decided entries the store left: their events report a failure, in log order. */
	for (uint64_t i = s->applied_index + 1u; i <= atomic_load(&s->pushed); i++) {
		const apply_sentry_t *se = &s->ring[i & s->ring_mask];

		if (se->start_us != 0) {
			apply_hook_pending_t h = {.index = i,
			                          .term = se->term,
			                          .start_us = se->start_us,
			                          .payload_bytes = se->payload_len,
			                          .kind = se->kind,
			                          .group_role = se->group_role};

			fire(s, &h, 1);
		}
	}

	take_leftovers(a);

	/* The writers keep kick_cb: a stalled one may still call it until they stop. */
	s->running = false;
	a->detach_wait = 0;
	RR_LOG_DEBUG("store stopped (group = %u)", (unsigned) s->group_id);
}
