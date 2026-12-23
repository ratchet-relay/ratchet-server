/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_client_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

/* How often a loop looks at the timers of its connections. Feeds are pulled only when woken. */
#define SWEEP_MS 100u

/* The longest wait of a loop with no connection: a post or a stop wakes it sooner. */
#define IDLE_WAIT_MS 1000u

static uint64_t now_us(uint64_t last)
{
	uint64_t now = 0;

	/* Timers of connections wait for real I/O: the monotonic clock. */
	return rr_clock_monotonic_us(&now) == RR_OK && now > last ? now : last;
}

/* Post the slot under the mutex. r, when not NULL, is a request of the slot that was completed. */
static void post(rr_net_client_slot_t *s, rr_net_conn_req_t *r)
{
	rr_net_client_loop_t *lp = s->loop;

	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the loop of client session %llu",
		             (unsigned long long) s->session_id);
		return;
	}

	bool wake = lp->ready_head == NULL && !lp->keys_pending;

	if (r != NULL) {
		r->done = true;
		s->completed = true;
	}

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

void rr_net_client_loop_post(rr_net_client_slot_t *s)
{
	post(s, NULL);
}

void rr_net_client_loop_complete(rr_net_conn_req_t *r)
{
	post(r->slot, r);
}

bool rr_net_client_loop_done(const rr_net_conn_req_t *r)
{
	rr_net_client_loop_t *lp = r->slot->loop;

	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the loop of client session %llu",
		             (unsigned long long) r->slot->session_id);
		return false;
	}

	bool done = r->done;
	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
	return done;
}

/* Take the ready list: new connections join the loop, completions are noted. Then run them. */
static void take_ready(rr_net_client_loop_t *lp, uint64_t now)
{
	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock a client loop");
		return;
	}

	rr_net_client_slot_t *list = lp->ready_head;
	size_t taken = 0;
	bool budget = lp->budget_due;

	lp->budget_due = false;

	if (lp->keys_pending) {
		for (size_t i = 0; i < lp->key_count; i++) {
			if (lp->keys[i].pending) {
				lp->keys[i].pending = false;
				lp->taken[taken++] = (uint32_t) i;
			}
		}

		lp->keys_pending = false;
	}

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

	/*
	 * The connections with a feed of a woken key are gathered before any run: a run may end a
	 * connection, which unlinks its feeds, or attach a feed, which may replace keys and taken.
	 */
	size_t woken = 0;

	for (size_t t = 0; t < taken; t++) {
		const rr_net_feed_key_t *k = &lp->keys[lp->taken[t]];
		size_t feeds = 0;

		for (rr_net_feed_ref_t *r = k->head; r != NULL; r = r->next) {
			rr_net_client_slot_t *s = r->slot;

			s->feeds_due = true;
			feeds++;

			if (!s->woken) {
				s->woken = true;
				lp->woken[woken++] = s;
			}
		}

		RR_LOG_DEBUG("client loop %u: feed key %u moved, %zu feeds", (unsigned) lp->index,
		             (unsigned) k->key, feeds);
	}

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

	if (budget) {
		rr_net_budget_run(lp, now);
	}

	/* The woken connections look now; no other connection is touched. */
	for (size_t i = 0; i < woken; i++) {
		rr_net_client_slot_t *s = lp->woken[i];

		s->woken = false;
		rr_net_client_run(s, now);
	}
}

/* Room for one more key entry. False on no memory. Loop thread. */
static bool key_room(rr_net_client_loop_t *lp)
{
	if (lp->key_count < lp->key_cap) {
		return true;
	}

	size_t cap = lp->key_cap == 0 ? 4u : lp->key_cap * 2u;
	rr_net_feed_key_t *keys = rr_zalloc(RR_MEM_NET, cap, sizeof(*keys));
	uint32_t *taken = rr_zalloc(RR_MEM_NET, cap, sizeof(*taken));

	if (keys == NULL || taken == NULL || rr_mutex_lock(&lp->mu) != RR_OK) {
		rr_free(keys);
		rr_free(taken);
		return false;
	}

	/* The waking thread reads the table under the mutex: swap it there. */
	if (lp->key_count > 0) {
		memcpy(keys, lp->keys, lp->key_count * sizeof(*keys));
	}

	rr_net_feed_key_t *old_keys = lp->keys;
	uint32_t *old_taken = lp->taken;

	lp->keys = keys;
	lp->taken = taken;
	lp->key_cap = cap;

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
	rr_free(old_keys);
	rr_free(old_taken);
	return true;
}

bool rr_net_client_loop_link(rr_net_client_slot_t *s, size_t i, uint32_t key)
{
	rr_net_client_loop_t *lp = s->loop;
	size_t e = 0;

	/* Only this thread changes the table, so it reads it without the mutex. */
	while (e < lp->key_count && lp->keys[e].key != key) {
		e++;
	}

	if ((e == lp->key_count && !key_room(lp)) || rr_mutex_lock(&lp->mu) != RR_OK) {
		return false;
	}

	if (e == lp->key_count) {
		lp->keys[e] = (rr_net_feed_key_t) {.key = key};
		lp->key_count++;
	}

	rr_net_feed_key_t *k = &lp->keys[e];

	/* Counted before the first pull: a wake that misses the count is ordered before that pull. */
	k->count++;

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);

	rr_net_feed_ref_t *r = &s->feed_refs[i];

	r->slot = s;
	r->entry = (uint32_t) e;
	r->prev = NULL;
	r->next = k->head;

	if (k->head != NULL) {
		k->head->prev = r;
	}

	k->head = r;
	return true;
}

/* Take the linked feeds in places [from, to) out of the lists of their keys. */
static void unlink_places(rr_net_client_slot_t *s, size_t from, size_t to)
{
	rr_net_client_loop_t *lp = s->loop;
	bool locked = rr_mutex_lock(&lp->mu) == RR_OK;

	for (size_t i = from; i < to; i++) {
		rr_net_feed_ref_t *r = &s->feed_refs[i];

		if (r->slot == NULL) {
			continue;
		}

		rr_net_feed_key_t *k = &lp->keys[r->entry];

		if (r->prev != NULL) {
			r->prev->next = r->next;
		} else {
			k->head = r->next;
		}

		if (r->next != NULL) {
			r->next->prev = r->prev;
		}

		if (locked && k->count > 0) {
			k->count--;
		}

		*r = (rr_net_feed_ref_t) {0};
	}

	if (locked) {
		rr_status_t st = rr_mutex_unlock(&lp->mu);

		RR_UNUSED(st);
	} else {
		RR_LOG_ERROR("cannot lock the loop of client session %llu: its feed keys keep their count",
		             (unsigned long long) s->session_id);
	}
}

void rr_net_client_loop_unlink(rr_net_client_slot_t *s)
{
	if (s->feed_count > 0) {
		unlink_places(s, 0, s->feed_count);
	}
}

void rr_net_client_loop_unlink_feed(rr_net_client_slot_t *s, size_t i)
{
	unlink_places(s, i, i + 1u);
}

/* Let go of the connections that ended. */
static void reap(rr_net_client_loop_t *lp)
{
	if (rr_mutex_lock(&lp->mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock a client loop");
		return;
	}

	size_t kept = 0;
	bool waiting = false;

	for (size_t i = 0; i < lp->conn_count; i++) {
		rr_net_client_slot_t *s = lp->conns[i];

		/* A completion read before take_ready leaves the slot on the ready list: keep it. */
		if (s->phase != RR_NET_PH_DONE || s->on_ready) {
			waiting = waiting || s->phase == RR_NET_PH_DONE;
			lp->conns[kept++] = s;
			continue;
		}

		s->attached = false;
		/* From here the listener may use the slot again. */
		atomic_store(&s->done, true);
	}

	lp->conn_count = kept;
	lp->any_done = waiting;

	rr_status_t st = rr_mutex_unlock(&lp->mu);

	RR_UNUSED(st);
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

		bool sweep = now >= lp->next_sweep_us;
		bool again = lp->any_again;

		if (sweep) {
			lp->next_sweep_us = now + SWEEP_MS * 1000u;
		}

		lp->any_again = false;

		for (size_t i = 0; i < lp->conn_count && (stopping || sweep || again); i++) {
			rr_net_client_slot_t *s = lp->conns[i];

			if (stopping) {
				rr_net_client_stop(s, now);
			} else if (sweep) {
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
		lp->index = (uint32_t) i;
		lp->conns = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*lp->conns));
		lp->woken = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*lp->woken));

		if (lp->conns == NULL || lp->woken == NULL) {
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

		rr_pool_destroy(lp->reqs);
		lp->reqs = NULL;
		rr_free(lp->conns);
		rr_free(lp->woken);
		rr_free(lp->keys);
		rr_free(lp->taken);
	}

	rr_free(cl->loops);
	cl->loops = NULL;
	cl->loop_count = 0;
}

void rr_net_clients_wake_key(rr_net_clients_t *cl, uint32_t key)
{
	for (size_t i = 0; i < cl->loop_count; i++) {
		rr_net_client_loop_t *lp = &cl->loops[i];

		if (!lp->mu_ready || rr_mutex_lock(&lp->mu) != RR_OK) {
			continue;
		}

		bool wake = false;

		for (size_t e = 0; e < lp->key_count; e++) {
			rr_net_feed_key_t *k = &lp->keys[e];

			if (k->key == key) {
				if (k->count > 0 && !k->pending) {
					wake = lp->ready_head == NULL && !lp->keys_pending;
					k->pending = true;
					lp->keys_pending = true;
				}

				break;
			}
		}

		rr_status_t st = rr_mutex_unlock(&lp->mu);

		RR_UNUSED(st);

		if (wake) {
			rr_evloop_wake(&lp->ev);
		}
	}
}
