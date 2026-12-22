/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/storage/segment.h"
#include "txn_apply_internal.h"

/* Wake the Raft thread: it waits on raft_cv in a push or a drain, or is woken by s->wake. */
static void wake_raft(apply_store_t *s)
{
	if (rr_mutex_lock(&s->mu) == RR_OK) {
		rr_status_t st = rr_cond_broadcast(&s->raft_cv);

		if (rr_mutex_unlock(&s->mu) != RR_OK || st != RR_OK) {
			RR_LOG_ERROR("cannot wake the apply of a group (group = %u)", (unsigned) s->group_id);
		}
	}

	if (s->wake != NULL) {
		s->wake(s->wake_ctx);
	}
}

/* The store waits for room in the notes ring, which the Raft thread makes, or for a stop. */
static void wait_notes(apply_store_t *s, uint64_t head)
{
	wake_raft(s);

	if (rr_mutex_lock(&s->mu) != RR_OK) {
		return;
	}

	while (!atomic_load(&s->stopping) &&
	       head - atomic_load_explicit(&s->note_tail, memory_order_acquire) >= APPLY_STORE_NOTES) {
		if (rr_cond_wait(&s->cv, &s->mu) != RR_OK) {
			break;
		}
	}

	if (rr_mutex_unlock(&s->mu) != RR_OK) {
		RR_LOG_ERROR("cannot unlock the store of a group (group = %u)", (unsigned) s->group_id);
	}
}

void rr_apply_store_note(apply_store_t *s, const apply_note_t *n)
{
	uint64_t head = atomic_load_explicit(&s->note_head, memory_order_relaxed);

	while (head - atomic_load_explicit(&s->note_tail, memory_order_acquire) >= APPLY_STORE_NOTES) {
		/* A stopping Raft thread waits in the join: the store takes the notes in for it. */
		if (!s->manual && !atomic_load(&s->stopping)) {
			wait_notes(s, head);
		} else if (rr_apply_store_take_notes(s->owner) != RR_OK) {
			RR_LOG_WARN("a topic op failed while the store waited for room (group = %u)",
			            (unsigned) s->group_id);
		}
	}

	s->notes[head & (APPLY_STORE_NOTES - 1u)] = *n;
	atomic_store_explicit(&s->note_head, head + 1u, memory_order_release);
	s->woke_notes = true;
}

static rr_status_t take_rolled(rr_apply_t *a, const apply_note_t *n)
{
	rr_status_t st = a->topic_ops.rolled != NULL
	                     ? a->topic_ops.rolled(a->topic_ops.ctx, n->u.roll.sealed, n->u.roll.fresh)
	                     : RR_OK;

	rr_apply_note_sealed(a, n->topic_id, n->part, n->u.roll.sealed, n->first_seq);

	if (st != RR_OK) {
		RR_LOG_ERROR("a rolled topic segment cannot be handed over, status %d, apply stopped "
		             "(group = %u, topic_id = %u, partition = %u)",
		             (int) st, (unsigned) a->ext_group_id, (unsigned) n->topic_id,
		             (unsigned) n->part);
	}

	return st;
}

/* The writers passed a DETACH: delete with the topic's definition as the decide half has it. */
static void take_detach(rr_apply_t *a, apply_detach_t *d)
{
	a->detach_wait--;

	if (d == NULL) {
		return;
	}

	size_t ti = rr_apply_find_topic(a, d->topic_id);

	for (uint32_t p = 0; ti != SIZE_MAX && a->topics[ti].has_def && a->topic_ops.detach != NULL &&
	                     p < d->part_count;
	     p++) {
		if (d->floors[p] == 0) {
			continue;
		}

		rr_status_t st =
		    a->topic_ops.detach(a->topic_ops.ctx, &a->topics[ti].def, p, d->floors[p], d->index);

		if (st != RR_OK) {
			RR_LOG_WARN("cannot delete old topic segments, status %d (topic_id = %u, partition = "
			            "%u)",
			            (int) st, (unsigned) d->topic_id, (unsigned) p);
		}
	}

	rr_free(d);
}

static void take_drop(rr_apply_t *a, apply_drop_t *d)
{
	rr_status_t st = a->topic_ops.drop_files != NULL
	                     ? a->topic_ops.drop_files(a->topic_ops.ctx, &d->def, d->index)
	                     : RR_OK;

	if (st != RR_OK) {
		RR_LOG_WARN("cannot take away the files of a dropped topic, status %d (topic_id = %u)",
		            (int) st, (unsigned) d->topic_id);
	}

	rr_free(d);
}

static void take_ckpt(rr_apply_t *a, apply_ckpt_t *ck)
{
	if (ck == a->ckpt) {
		ck->returned = true;
	} else {
		rr_apply_ckpt_free(ck);
	}
}

static rr_status_t take_note(rr_apply_t *a, const apply_note_t *n)
{
	switch (n->kind) {
		case APPLY_NOTE_ROLLED:
			return take_rolled(a, n);
		case APPLY_NOTE_DETACH:
			take_detach(a, n->u.own);
			return RR_OK;
		case APPLY_NOTE_DROP:
			take_drop(a, n->u.own);
			return RR_OK;
		default:
			take_ckpt(a, n->u.own);
			return RR_OK;
	}
}

rr_status_t rr_apply_store_take_notes(rr_apply_t *a)
{
	apply_store_t *s = &a->store;
	uint64_t head = atomic_load_explicit(&s->note_head, memory_order_acquire);
	uint64_t tail = atomic_load_explicit(&s->note_tail, memory_order_relaxed);
	rr_status_t first = RR_OK;

	if (tail == head) {
		return RR_OK;
	}

	for (; tail < head; tail++) {
		rr_status_t st = take_note(a, &s->notes[tail & (APPLY_STORE_NOTES - 1u)]);

		first = first == RR_OK ? st : first;
	}

	atomic_store_explicit(&s->note_tail, tail, memory_order_release);
	rr_apply_store_kick(s);

	if (first != RR_OK) {
		a->broken = true;
	}

	return first;
}

static rr_status_t store_status(const apply_store_t *s, rr_status_t st)
{
	rr_status_t fail = (rr_status_t) atomic_load_explicit(&s->fail_st, memory_order_acquire);

	return fail != RR_OK ? fail : st;
}

/*
 * The Raft thread, with a running store: a group that gets no more entries leaves the cold state
 * here, and the caught-up line that a behind line owes is printed once no skip began for a while.
 */
static void caught_up(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	if (s->cold &&
	    rr_apply_store_index(a) == atomic_load_explicit(&s->decided, memory_order_relaxed)) {
		s->cold = false;
	}

	if (!s->cold_told || s->cold) {
		return;
	}

	/* After a settle nothing more is decided: the line does not wait. */
	if (!atomic_load(&s->no_cold)) {
		uint64_t now = 0;

		if (s->now(&now) != RR_OK || now - s->cold_started_us < APPLY_COLD_LOG_US) {
			return;
		}
	}

	RR_LOG_INFO("the store of a group caught up (group = %u)", (unsigned) s->group_id);
	s->cold_told = false;
}

rr_status_t rr_apply_store_poll(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	if (!s->running) {
		return rr_apply_writers_poll(a);
	}

	if (s->manual) {
		rr_apply_store_run(s, false);
	}

	rr_status_t st = rr_apply_store_take_notes(a);

	caught_up(a);
	return store_status(s, st != RR_OK || !a->broken ? st : RR_ERR_IO);
}

static bool drain_waits(apply_store_t *s, uint64_t req)
{
	uint64_t head = atomic_load_explicit(&s->note_head, memory_order_acquire);

	return atomic_load_explicit(&s->drained, memory_order_acquire) < req &&
	       head - atomic_load_explicit(&s->note_tail, memory_order_relaxed) < APPLY_STORE_NOTES;
}

rr_status_t rr_apply_store_drain(rr_apply_t *a)
{
	apply_store_t *s = &a->store;

	if (!s->running) {
		return rr_apply_writers_drain(a);
	}

	uint64_t req = atomic_load_explicit(&s->drain_req, memory_order_relaxed) + 1u;
	rr_status_t first = RR_OK;

	atomic_store_explicit(&s->drain_req, req, memory_order_release);

	for (;;) {
		if (s->manual) {
			rr_apply_store_run(s, false);
		} else {
			rr_apply_store_kick(s);
		}

		rr_status_t st = rr_apply_store_take_notes(a);

		first = first == RR_OK ? st : first;

		if (atomic_load_explicit(&s->drained, memory_order_acquire) >= req) {
			break;
		}

		if (s->manual || rr_mutex_lock(&s->mu) != RR_OK) {
			continue;
		}

		while (drain_waits(s, req)) {
			if (rr_cond_wait(&s->raft_cv, &s->mu) != RR_OK) {
				break;
			}
		}

		if (rr_mutex_unlock(&s->mu) != RR_OK) {
			RR_LOG_ERROR("cannot unlock the store of a group (group = %u)", (unsigned) s->group_id);
		}
	}

	rr_status_t st = rr_apply_store_take_notes(a);

	first = first == RR_OK ? st : first;
	first = first == RR_OK ? s->drain_st : first;
	caught_up(a);
	return store_status(s, first);
}

rr_status_t rr_apply_store_settle(rr_apply_t *a, uint64_t *left)
{
	apply_store_t *s = &a->store;

	if (!s->running) {
		*left = a->applied_index - s->applied_index;
		return rr_apply_writers_drain(a);
	}

	atomic_store(&s->no_cold, true);

	rr_status_t st = rr_apply_store_drain(a);

	*left = atomic_load_explicit(&s->decided, memory_order_relaxed) - rr_apply_store_index(a);
	s->behind = *left > 0;
	caught_up(a);
	return st;
}

bool rr_apply_store_behind(const rr_apply_t *a)
{
	return a->store.running ? a->store.behind : a->store.applied_index != a->applied_index;
}

void rr_apply_store_stats(const rr_apply_t *a, rr_apply_store_stats_t *out)
{
	out->cold_entries = atomic_load_explicit(&a->store.cold_entries, memory_order_relaxed);
	out->cold_episodes = atomic_load_explicit(&a->store.cold_episodes, memory_order_relaxed);
}

uint64_t rr_apply_store_index(const rr_apply_t *a)
{
	if (!a->store.running) {
		return a->applied_index;
	}

	return atomic_load_explicit(&a->store.stored, memory_order_acquire);
}
