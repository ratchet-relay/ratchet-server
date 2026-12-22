/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "txn_apply_internal.h"

void rr_apply_store_kick(apply_store_t *s)
{
	if (s->manual) {
		return;
	}

	if (rr_mutex_lock(&s->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the store of a group (group = %u)", (unsigned) s->group_id);
		return;
	}

	atomic_fetch_add(&s->kicks, 1u);

	rr_status_t st = rr_cond_broadcast(&s->cv);

	if (rr_mutex_unlock(&s->mu) != RR_OK || st != RR_OK) {
		RR_LOG_ERROR("cannot wake the store of a group (group = %u)", (unsigned) s->group_id);
	}
}

void rr_apply_store_direct(apply_store_t *s, apply_directive_t *d)
{
	atomic_init(&d->next, NULL);
	atomic_store_explicit(&s->dir_tail->next, d, memory_order_release);
	s->dir_tail = d;
}

static bool notes_full(apply_store_t *s)
{
	uint64_t head = atomic_load_explicit(&s->note_head, memory_order_acquire);

	return head - atomic_load_explicit(&s->note_tail, memory_order_relaxed) >= APPLY_STORE_NOTES;
}

/* A slot is written only for an entry within one ring of this value, however stale. */
static uint64_t stored_index(apply_store_t *s)
{
	return atomic_load_explicit(&s->stored, memory_order_acquire);
}

static bool ring_full(apply_store_t *s, uint64_t index)
{
	return index - stored_index(s) > (uint64_t) s->ring_mask + 1u;
}

/* Wait until the entry at index fits the ring, taking the notes the store may wait on. */
static rr_status_t wait_room(apply_store_t *s, uint64_t index)
{
	while (ring_full(s, index)) {
		if (atomic_load_explicit(&s->fail_st, memory_order_acquire) != RR_OK) {
			return RR_ERR_IO;
		}

		if (s->manual) {
			rr_apply_store_run(s, false);
		}

		rr_status_t st = rr_apply_store_take_notes(s->owner);

		if (st != RR_OK) {
			return st;
		}

		if (s->manual || rr_mutex_lock(&s->mu) != RR_OK) {
			continue;
		}

		while (ring_full(s, index) && !notes_full(s) &&
		       atomic_load_explicit(&s->fail_st, memory_order_acquire) == RR_OK) {
			if (rr_cond_wait(&s->raft_cv, &s->mu) != RR_OK) {
				break;
			}
		}

		if (rr_mutex_unlock(&s->mu) != RR_OK) {
			RR_LOG_ERROR("cannot unlock the store of a group (group = %u)", (unsigned) s->group_id);
		}
	}

	return RR_OK;
}

/* The entry at index begins a run of entries that skip the ring: say so, at most once a second. */
static void skip_begins(apply_store_t *s, uint64_t index, const char *reason)
{
	uint64_t now = 0;

	s->cold = true;
	s->cold_log_episodes++;

	if (s->now(&now) != RR_OK) {
		return;
	}

	s->cold_started_us = now;

	if (s->cold_told && now - s->cold_logged_us < APPLY_COLD_LOG_US) {
		return;
	}

	RR_LOG_INFO("the store of a group is behind: entries are stored from the log (group = %u, "
	            "reason = %s, decided = %llu, stored = %llu, episodes = %llu, entries read from "
	            "the log = %llu)",
	            (unsigned) s->group_id, reason, (unsigned long long) index,
	            (unsigned long long) stored_index(s), (unsigned long long) s->cold_log_episodes,
	            (unsigned long long) s->cold_log_entries);
	s->cold_log_episodes = 0;
	s->cold_log_entries = 0;
	s->cold_logged_us = now;
	s->cold_told = true;
}

rr_status_t rr_apply_store_push(apply_store_t *s, const rr_txlog_entry_t *e, apply_verdict_t *v,
                                uint8_t group_role, bool may_keep, bool *kept)
{
	*kept = false;

	if (s->cold && stored_index(s) == atomic_load_explicit(&s->decided, memory_order_relaxed)) {
		s->cold = false;
	}

	bool full = !s->cold && ring_full(s, e->index);
	bool skip = s->cold_read != NULL && (s->cold || full || !may_keep);

	if (!rr_apply_verdict_empty(v) || (skip && group_role != s->role_told)) {
		apply_directive_t *d = rr_zalloc(RR_MEM_TXN, 1, sizeof(*d));

		if (d == NULL) {
			rr_apply_verdict_free(v);
			return RR_ERR_NOMEM;
		}

		d->index = e->index;
		d->kind = (uint8_t) APPLY_DIRECT_VERDICT;
		d->group_role = group_role;
		d->verdict = *v;
		memset(v, 0, sizeof(*v));
		rr_apply_store_direct(s, d);
	}

	s->role_told = group_role;

	if (skip) {
		s->cold_log_entries++;

		if (!s->cold) {
			skip_begins(s, e->index, full ? "ring full" : "pin budget");
		}
	} else {
		rr_status_t st = full ? wait_room(s, e->index) : RR_OK;

		if (st != RR_OK) {
			return st;
		}

		s->ring[e->index & s->ring_mask] =
		    (apply_sentry_t) {.index = e->index,
			                  .term = e->term,
			                  .payload = e->payload,
			                  .payload_len = (uint32_t) e->payload_len,
			                  .kind = e->kind,
			                  .group_role = group_role};
		*kept = true;
	}

	atomic_store_explicit(&s->decided, e->index, memory_order_release);
	rr_apply_store_kick(s);
	return RR_OK;
}
