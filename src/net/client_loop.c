/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_client_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

/* How often a loop looks at the timers and the feeds of its connections. */
#define SWEEP_MS 100u

/* The longest wait of a loop with no connection: a post or a stop wakes it sooner. */
#define IDLE_WAIT_MS 1000u

static uint64_t now_us(uint64_t last)
{
	uint64_t now = 0;

	/* Timers of connections wait for real I/O: the monotonic clock. */
	return rr_clock_monotonic_us(&now) == RR_OK && now > last ? now : last;
}

void rr_net_client_loop_post(rr_net_client_slot_t *s, bool completed)
{
	rr_net_client_loop_t *lp = s->loop;

	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the loop of client session %llu",
		             (unsigned long long) s->session_id);
		return;
	}

	bool wake = lp->ready_head == NULL;

	s->completed = s->completed || completed;

	if (!s->on_ready) {
		s->on_ready = true;
		s->ready_next = NULL;

		if (lp->ready_tail != NULL) {
			lp->ready_tail->ready_next = s;
		} else {
			lp->ready_head = s;
		}

		lp->ready_tail = s;
	}

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);

	if (wake) {
		rr_evloop_wake(&lp->ev);
	}
}

/* Take the ready list: new connections join the loop, completions are noted. Then run them. */
static void take_ready(rr_net_client_loop_t *lp, uint64_t now)
{
	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock a client loop");
		return;
	}

	rr_net_client_slot_t *list = lp->ready_head;

	for (rr_net_client_slot_t *s = list; s != NULL; s = s->ready_next) {
		s->taken_next = s->ready_next;
		s->on_ready = false;
		s->got_completion = s->got_completion || s->completed;
		s->completed = false;
	}

	lp->ready_head = NULL;
	lp->ready_tail = NULL;

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);

	/* A slot posted again while it runs goes on a new list: walk the copy of the links. */
	while (list != NULL) {
		rr_net_client_slot_t *s = list;

		list = s->taken_next;

		if (!s->attached) {
			s->attached = true;
			lp->conns[lp->conn_count++] = s;
		}

		rr_net_client_run(s, now);
	}
}

/* Let go of the connections that ended. */
static void reap(rr_net_client_loop_t *lp)
{
	size_t kept = 0;

	for (size_t i = 0; i < lp->conn_count; i++) {
		rr_net_client_slot_t *s = lp->conns[i];

		if (s->phase != RR_NET_PH_DONE) {
			lp->conns[kept++] = s;
			continue;
		}

		s->attached = false;
		/* From here the listener may use the slot again. */
		atomic_store(&s->done, true);
	}

	lp->conn_count = kept;
	lp->any_done = false;
}

static bool ready_empty(rr_net_client_loop_t *lp)
{
	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		return false;
	}

	bool empty = lp->ready_head == NULL;
	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
	return empty;
}

static uint32_t wait_ms(const rr_net_client_loop_t *lp, uint64_t now)
{
	if (lp->any_again) {
		return 0;
	}

	if (lp->conn_count == 0) {
		return IDLE_WAIT_MS;
	}

	return lp->next_sweep_us <= now ? 0 : (uint32_t) ((lp->next_sweep_us - now + 999u) / 1000u);
}

static void *loop_main(void *arg)
{
	rr_net_client_loop_t *lp = arg;
	rr_net_clients_t *cl = lp->owner;
	rr_evloop_event_t events[RR_EVLOOP_BATCH_MAX];
	uint64_t now = now_us(0);

	lp->next_sweep_us = now + SWEEP_MS * 1000u;

	for (;;) {
		bool stopping = atomic_load(cl->stopping) || atomic_load(&cl->halt);

		if (stopping && lp->conn_count == 0 && ready_empty(lp)) {
			break;
		}

		size_t n = 0;
		bool woken = false;
		rr_status_t st =
		    rr_evloop_wait(&lp->ev, wait_ms(lp, now), events, RR_EVLOOP_BATCH_MAX, &n, &woken);

		if (st != RR_OK) {
			RR_LOG_ERROR("a client connection loop cannot wait, status %d", (int) st);
			rr_clock_sleep_ms(SWEEP_MS);
		}

		now = now_us(now);

		for (size_t i = 0; i < n; i++) {
			rr_net_client_slot_t *s = events[i].token;

			s->events |= events[i].events;
			rr_net_client_run(s, now);
		}

		take_ready(lp, now);

		bool poke = atomic_exchange(&lp->feed_poke, false);
		bool sweep = now >= lp->next_sweep_us;
		bool again = lp->any_again;

		if (sweep) {
			lp->next_sweep_us = now + SWEEP_MS * 1000u;
		}

		lp->any_again = false;

		for (size_t i = 0; i < lp->conn_count && (stopping || poke || sweep || again); i++) {
			rr_net_client_slot_t *s = lp->conns[i];

			if (stopping) {
				rr_net_client_stop(s, now);
			} else if (poke || sweep) {
				rr_net_client_sweep(s, now);
			} else if (s->again) {
				rr_net_client_run(s, now);
			}
		}

		if (lp->any_done) {
			reap(lp);
		}
	}

	return NULL;
}

rr_status_t rr_net_client_loops_start(rr_net_clients_t *cl)
{
	size_t count = cl->hooks.threads != 0 ? cl->hooks.threads : 1u;

	cl->loops = rr_zalloc(RR_MEM_NET, count, sizeof(*cl->loops));

	if (cl->loops == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < count; i++) {
		rr_net_client_loop_t *lp = &cl->loops[i];

		cl->loop_count++;
		lp->owner = cl;
		atomic_init(&lp->feed_poke, false);
		lp->conns = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*lp->conns));

		if (lp->conns == NULL) {
			return RR_ERR_NOMEM;
		}

		rr_status_t st = rr_mutex_init(&lp->mu);

		if (st != RR_OK) {
			return st;
		}

		lp->mu_ready = true;
		st = rr_evloop_create(&lp->ev);
		lp->ev_ready = st == RR_OK;

		if (st != RR_OK) {
			return st;
		}

		st = rr_thread_create(&lp->thread, loop_main, lp);
		lp->started = st == RR_OK;

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

void rr_net_client_loops_stop(rr_net_clients_t *cl)
{
	atomic_store(&cl->halt, true);

	for (size_t i = 0; i < cl->loop_count; i++) {
		if (cl->loops[i].ev_ready) {
			rr_evloop_wake(&cl->loops[i].ev);
		}
	}

	for (size_t i = 0; i < cl->loop_count; i++) {
		rr_net_client_loop_t *lp = &cl->loops[i];

		if (lp->started) {
			rr_status_t st = rr_thread_join(&lp->thread, NULL);

			if (st != RR_OK) {
				RR_LOG_ERROR("cannot join a client connection loop, status %d", (int) st);
			}

			lp->started = false;
		}

		if (lp->ev_ready) {
			rr_evloop_destroy(&lp->ev);
			lp->ev_ready = false;
		}

		if (lp->mu_ready) {
			rr_mutex_destroy(&lp->mu);
			lp->mu_ready = false;
		}

		rr_free(lp->conns);
	}

	rr_free(cl->loops);
	cl->loops = NULL;
	cl->loop_count = 0;
}

void rr_net_clients_wake(rr_net_clients_t *cl)
{
	for (size_t i = 0; i < cl->loop_count; i++) {
		rr_net_client_loop_t *lp = &cl->loops[i];

		if (!atomic_exchange(&lp->feed_poke, true)) {
			rr_evloop_wake(&lp->ev);
		}
	}
}
