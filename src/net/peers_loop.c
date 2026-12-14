/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"

/* The longest wait when no link has a deadline: a stop or a post ends it sooner. */
#define WAIT_MAX_MS 60000u

static void push(rr_net_loop_t *lp, rr_net_link_t *l)
{
	if (l->on_ready) {
		return;
	}

	l->ready_next = NULL;
	l->on_ready = true;

	if (lp->ready_tail != NULL) {
		lp->ready_tail->ready_next = l;
	} else {
		lp->ready_head = l;
	}

	lp->ready_tail = l;
}

/* Wakes the loop only when the list was empty: the loop has not taken it since the last wake. */
static void post(rr_net_link_t *l, bool resolved, rr_status_t resolve_st)
{
	rr_net_loop_t *lp = l->loop;

	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the loop of the link to node %d", (int) l->id);
		return;
	}

	bool wake = lp->ready_head == NULL;

	if (resolved) {
		l->resolve_st = resolve_st;
		l->resolve_posted = true;
	}

	push(lp, l);

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);

	if (wake) {
		rr_evloop_wake(&lp->ev);
	}
}

void rr_net_loop_post(rr_net_link_t *l)
{
	post(l, false, RR_OK);
}

void rr_net_loop_post_resolved(rr_net_link_t *l, rr_status_t st)
{
	post(l, true, st);
}

void rr_net_loop_wake_all(rr_net_peers_t *p)
{
	for (size_t i = 0; i < p->loop_count; i++) {
		if (p->loops[i].ev_ready) {
			rr_evloop_wake(&p->loops[i].ev);
		}
	}
}

static uint64_t now_us(uint64_t last)
{
	uint64_t now = 0;

	/* Timers of connections wait for real I/O: the monotonic clock. */
	return rr_clock_monotonic_us(&now) == RR_OK && now > last ? now : last;
}

/* Take the ready list. Links new to this loop are attached, the others are marked to run. */
static void take_ready(rr_net_loop_t *lp, uint64_t now)
{
	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock a loop");
		return;
	}

	for (rr_net_link_t *l = lp->ready_head; l != NULL; l = l->ready_next) {
		l->on_ready = false;
		l->poked = true;

		if (l->resolve_posted) {
			l->resolve_posted = false;
			l->resolved = true;
		}

		/* A link this loop let go waits only for its slot to be freed. */
		if (!l->attached && !atomic_load(&l->done) && lp->link_count < RR_NET_LINKS_MAX) {
			l->attached = true;
			lp->links[lp->link_count++] = l;
			rr_net_link_attach(l, now);
			RR_LOG_DEBUG("connection to node %d on loop %zu of %zu", (int) l->id,
			             (size_t) (lp - lp->owner->loops), lp->owner->loop_count);
		}
	}

	lp->ready_head = NULL;
	lp->ready_tail = NULL;

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
}

static bool due(const rr_net_link_t *l, uint64_t now)
{
	return l->poked || l->events != 0 || l->again ||
	       (l->deadline_us != 0 && now >= l->deadline_us) ||
	       (l->state == RR_NET_LINK_LIVE && l->live.ready != NULL);
}

/* Run the links that have work, then let go of the ones that ended. */
static void run_links(rr_net_loop_t *lp, uint64_t now)
{
	for (size_t i = 0; i < lp->link_count; i++) {
		rr_net_link_t *l = lp->links[i];

		if (due(l, now)) {
			uint32_t events = l->events;

			l->events = 0;
			l->poked = false;
			l->again = false;
			rr_net_link_run(l, events, now);
		}
	}

	size_t kept = 0;

	for (size_t i = 0; i < lp->link_count; i++) {
		rr_net_link_t *l = lp->links[i];

		if (l->attached) {
			lp->links[kept++] = l;
		} else {
			/* Now only take_ready touches l, to take it off the list; then the slot is freed. */
			atomic_store(&l->done, true);
		}
	}

	lp->link_count = kept;
}

static uint32_t wait_ms(const rr_net_loop_t *lp, uint64_t now)
{
	uint64_t next = now + (uint64_t) WAIT_MAX_MS * 1000u;

	for (size_t i = 0; i < lp->link_count; i++) {
		const rr_net_link_t *l = lp->links[i];

		if (l->again || l->poked) {
			return 0;
		}

		if (l->deadline_us != 0 && l->deadline_us < next) {
			next = l->deadline_us;
		}
	}

	return next <= now ? 0 : (uint32_t) ((next - now + 999u) / 1000u);
}

#ifdef RR_TEST_HOOKS
static void park(rr_net_peers_t *p, uint32_t at)
{
	if (atomic_load(&p->test_park_at) != at) {
		return;
	}

	atomic_fetch_add(&p->test_parked[at], 1u);

	while (atomic_load(&p->test_park_at) == at && !atomic_load(&p->stopping)) {
		rr_clock_sleep_ms(1);
	}

	atomic_fetch_sub(&p->test_parked[at], 1u);
}
#endif

static void *loop_main(void *arg)
{
	rr_net_loop_t *lp = arg;
	rr_net_peers_t *p = lp->owner;
	rr_evloop_event_t events[RR_EVLOOP_BATCH_MAX];
	uint64_t now = now_us(0);

	while (!atomic_load(&p->stopping)) {
		size_t n = 0;
		bool woken = false;
		rr_status_t st =
		    rr_evloop_wait(&lp->ev, wait_ms(lp, now), events, RR_EVLOOP_BATCH_MAX, &n, &woken);

		if (st != RR_OK) {
			RR_LOG_ERROR("the node connection loop cannot wait, status %d", (int) st);
			rr_clock_sleep_ms(RR_NET_POLL_MS);
		}

		now = now_us(now);

		for (size_t i = 0; i < n; i++) {
			rr_net_link_t *l = events[i].token;

			l->events |= events[i].events;
		}

		take_ready(lp, now);
#ifdef RR_TEST_HOOKS
		park(p, RR_NET_TEST_PARK_TAKEN);
#endif
		run_links(lp, now);
#ifdef RR_TEST_HOOKS
		park(p, RR_NET_TEST_PARK_RAN);
#endif
	}

	for (size_t i = 0; i < lp->link_count; i++) {
		rr_net_link_release(lp->links[i]);
	}

	lp->link_count = 0;
	return NULL;
}

rr_status_t rr_net_loop_init(rr_net_peers_t *p, rr_net_loop_t *lp)
{
	memset(lp, 0, sizeof(*lp));
	lp->owner = p;

	rr_status_t st = rr_mutex_init(&lp->mu);

	if (st != RR_OK) {
		return st;
	}

	lp->mu_ready = true;
	st = rr_evloop_create(&lp->ev);
	lp->ev_ready = st == RR_OK;
	return st;
}

rr_status_t rr_net_loop_start(rr_net_loop_t *lp)
{
	rr_status_t st = rr_thread_create(&lp->thread, loop_main, lp);

	lp->started = st == RR_OK;
	return st;
}

void rr_net_loop_join(rr_net_loop_t *lp)
{
	if (!lp->started) {
		return;
	}

	rr_status_t st = rr_thread_join(&lp->thread, NULL);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot join a node connection loop, status %d", (int) st);
	}

	lp->started = false;
}

void rr_net_loop_destroy(rr_net_loop_t *lp)
{
	if (lp->ev_ready) {
		rr_evloop_destroy(&lp->ev);
		lp->ev_ready = false;
	}

	if (lp->mu_ready) {
		rr_mutex_destroy(&lp->mu);
		lp->mu_ready = false;
	}
}
