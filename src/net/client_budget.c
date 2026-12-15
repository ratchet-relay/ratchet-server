/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_client_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

/*
 * large_free and large_waiters are seq_cst and publish no other data. A waiter counts itself, then
 * tries once more; a giver adds its bytes, then reads the count. So either the waiter sees the
 * bytes or the giver sees the waiter. A missed wake only delays: a waiter has a request of its own
 * in flight, whose slot coming back makes the frame try again.
 */

bool rr_net_budget_take(rr_net_clients_t *cl, uint64_t bytes)
{
	uint64_t free_now = atomic_load(&cl->large_free);

	while (free_now >= bytes) {
		if (atomic_compare_exchange_weak(&cl->large_free, &free_now, free_now - bytes)) {
			return true;
		}
	}

	return false;
}

void rr_net_budget_give(rr_net_clients_t *cl, uint64_t bytes)
{
	if (bytes == 0) {
		return;
	}

	atomic_fetch_add(&cl->large_free, bytes);

	if (atomic_load(&cl->large_waiters) == 0) {
		return;
	}

	for (size_t i = 0; i < cl->loop_count; i++) {
		rr_net_client_loop_t *lp = &cl->loops[i];

		if (rr_mutex_lock(&lp->mu) != RR_OK) {
			RR_LOG_ERROR("cannot lock client loop %u to wake it", (unsigned) lp->index);
			continue;
		}

		bool wake = !lp->budget_due && lp->ready_head == NULL && !lp->keys_pending;

		lp->budget_due = true;

		rr_status_t st = rr_mutex_unlock(&lp->mu);

		RR_UNUSED(st);

		if (wake) {
			rr_evloop_wake(&lp->ev);
		}
	}
}

static void wait_off(rr_net_client_slot_t *s)
{
	if (s->budget_wait) {
		s->budget_wait = false;
		atomic_fetch_sub(&s->owner->large_waiters, 1u);
	}
}

bool rr_net_budget_reserve(rr_net_client_slot_t *s, rr_net_conn_req_t *r, uint32_t body_len)
{
	rr_net_clients_t *cl = s->owner;

	if (!r->pooled || cl->hooks.large_memory == 0 || body_len <= cl->hooks.large_threshold) {
		return true;
	}

	uint64_t need = rr_net_conn_req_bytes(cl->hooks.req_bytes) + body_len;

	if (s->budget_prepaid == need) {
		r->reserved = need;
		s->budget_prepaid = 0;
		return true;
	}

	rr_net_budget_give(cl, s->budget_prepaid);
	s->budget_prepaid = 0;

	if (rr_net_budget_take(cl, need)) {
		r->reserved = need;
		return true;
	}

	if (!s->budget_wait) {
		s->budget_wait = true;
		atomic_fetch_add(&cl->large_waiters, 1u);
	}

	if (rr_net_budget_take(cl, need)) {
		wait_off(s);
		r->reserved = need;
		return true;
	}

	s->budget_need = need;

	if (!s->budget_listed) {
		rr_net_client_loop_t *lp = s->loop;

		s->budget_listed = true;
		s->budget_next = NULL;

		if (lp->budget_tail != NULL) {
			lp->budget_tail->budget_next = s;
		} else {
			lp->budget_head = s;
		}

		lp->budget_tail = s;
	}

	RR_LOG_DEBUG("client session %llu: a request of %u bytes waits for %llu bytes "
	             "(client_large_publish_memory = %llu)",
	             (unsigned long long) s->session_id, (unsigned) body_len, (unsigned long long) need,
	             (unsigned long long) cl->hooks.large_memory);
	return false;
}

void rr_net_budget_unwait(rr_net_client_slot_t *s)
{
	wait_off(s);
}

void rr_net_budget_leave(rr_net_client_slot_t *s)
{
	rr_net_client_loop_t *lp = s->loop;

	wait_off(s);
	rr_net_budget_give(s->owner, s->budget_prepaid);
	s->budget_prepaid = 0;

	if (!s->budget_listed) {
		return;
	}

	rr_net_client_slot_t *prev = NULL;

	for (rr_net_client_slot_t *p = lp->budget_head; p != NULL; prev = p, p = p->budget_next) {
		if (p != s) {
			continue;
		}

		if (prev != NULL) {
			prev->budget_next = s->budget_next;
		} else {
			lp->budget_head = s->budget_next;
		}

		if (lp->budget_tail == s) {
			lp->budget_tail = prev;
		}

		break;
	}

	s->budget_listed = false;
	s->budget_next = NULL;
}

void rr_net_budget_run(rr_net_client_loop_t *lp, uint64_t now)
{
	while (lp->budget_head != NULL) {
		rr_net_client_slot_t *s = lp->budget_head;

		/* In order: the first that still waits and does not fit stops the rest (FIFO per loop). */
		if (s->budget_wait && !rr_net_budget_take(s->owner, s->budget_need)) {
			return;
		}

		lp->budget_head = s->budget_next;

		if (lp->budget_head == NULL) {
			lp->budget_tail = NULL;
		}

		s->budget_listed = false;
		s->budget_next = NULL;

		if (s->budget_wait) {
			wait_off(s);
			s->budget_prepaid = s->budget_need;
			rr_net_client_run(s, now);
		}
	}
}
