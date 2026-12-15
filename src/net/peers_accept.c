/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

/* The longest wait when nothing has a deadline: a stop wakes the loop sooner. */
#define WAIT_MAX_MS 60000u
#define FULL_WARN_US 10000000u /* at most one warning per 10 s that all places are in use */
#define FRESH_MAX 32u /* a guess: 32 handshakes of ~1 ms TLS CPU fit the 100 ms handshake floor */
#define FRESH_MS 100u /* a guess: a younger handshake may want CPU, an older one waits on I/O */

static uint64_t after(uint64_t now, uint32_t ms)
{
	return now + (uint64_t) ms * 1000u;
}

static uint64_t now_us(uint64_t last)
{
	uint64_t now = 0;

	/* A handshake deadline waits for real I/O: the monotonic clock. */
	return rr_clock_monotonic_us(&now) == RR_OK && now > last ? now : last;
}

/* Give an accepted link to the loop of its peer. A live link of that peer is closed. */
static void hand_over(rr_net_link_t *l, rr_net_conn_t *c)
{
	rr_net_conn_t *old = NULL;

	if (rr_mutex_lock(&l->mu) != RR_OK) {
		rr_net_conn_free(c);
		return;
	}

	old = l->pending;
	l->pending = c;

	if (l->up) {
		atomic_store(&l->kill, true);
	}

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
	rr_net_loop_post(l);
	rr_net_conn_free(old);
}

static void accept_node(rr_net_peers_t *p, rr_net_conn_t *c)
{
	if (rr_mutex_lock(&p->links_mu) != RR_OK) {
		rr_net_conn_free(c);
		return;
	}

	rr_net_link_t *l = rr_net_find_link(p, c->peer_id);

	/* A peer with a higher id is dialed by this node. It must not dial back. */
	if (l == NULL || l->dial) {
		RR_LOG_WARN("a link from node %d was refused: it is not a peer that dials this node",
		            (int) c->peer_id);
		rr_net_conn_free(c);
	} else if (l->port != c->peer_port || strcmp(l->host, c->peer_host) != 0) {
		RR_LOG_WARN("a link from node %d was refused: its certificate names %s:%u, not %s:%u",
		            (int) c->peer_id, c->peer_host, (unsigned) c->peer_port, l->host,
		            (unsigned) l->port);
		rr_net_conn_free(c);
	} else {
		hand_over(l, c);
	}

	rr_status_t ust = rr_mutex_unlock(&p->links_mu);

	RR_UNUSED(ust);
}

/* Wait for the socket of the handshake with this interest. */
static rr_status_t watch(rr_net_peers_t *p, rr_net_accept_slot_t *s, uint32_t interest)
{
	rr_status_t st = rr_evloop_add(&p->accept_ev, &s->hs.conn->sock, interest, s);

	s->registered = st == RR_OK;

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot watch an accepted connection, status %d", (int) st);
	}

	return st;
}

/* Take the socket out of the loop. Before every step, as a failed step frees it. */
static void unwatch(rr_net_peers_t *p, rr_net_accept_slot_t *s)
{
	if (!s->registered) {
		return;
	}

	rr_status_t st = rr_evloop_remove(&p->accept_ev, &s->hs.conn->sock);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot stop watching an accepted connection, status %d", (int) st);
	}

	s->registered = false;
}

static void slot_free(rr_net_accept_slot_t *s)
{
	rr_net_hs_end(&s->hs);
	rr_net_tls_ref_release(s->tls);
	rr_free(s);
}

/* Run one handshake step. False when the handshake ended: then the slot is freed. */
static bool step(rr_net_peers_t *p, rr_net_accept_slot_t *s, uint64_t now)
{
	unwatch(p, s);

	if (now >= s->deadline_us) {
		RR_LOG_DEBUG("a connection did not finish the handshake in time (handshake_timeout = %ums)",
		             (unsigned) s->limit_ms);
		slot_free(s);
		return false;
	}

	rr_net_io_t want = RR_NET_IO_DONE;
	rr_status_t st = rr_net_hs_step(&s->hs, &want);

	if (st == RR_OK && want == RR_NET_IO_DONE) {
		rr_net_accepted_t *a = &s->accepted;

		a->conn = rr_net_hs_take(&s->hs);

		if (a->kind == RR_NET_ACCEPT_CLIENT) {
			rr_net_clients_adopt(p->clients, a);
		} else {
			accept_node(p, a->conn);
		}

		slot_free(s);
		return false;
	}

	if (st == RR_OK &&
	    watch(p, s, want == RR_NET_IO_WANT_READ ? RR_EVLOOP_READ : RR_EVLOOP_WRITE) == RR_OK) {
		return true;
	}

	RR_LOG_DEBUG("a connection was refused, status %d", (int) st);
	slot_free(s);
	return false;
}

/* Start the handshake of an accepted socket. Takes the socket. */
static void start(rr_net_peers_t *p, rr_socket_t sock, uint64_t now)
{
	rr_net_accept_slot_t *s = RR_NEW(RR_MEM_NET, rr_net_accept_slot_t);

	if (s == NULL) {
		RR_LOG_WARN("no memory for the handshake of an accepted connection");
		rr_socket_close(&sock);
		return;
	}

	s->tls = rr_net_peers_tls_acquire(p);

	if (s->tls == NULL) {
		rr_socket_close(&sock);
		rr_free(s);
		return;
	}

	rr_status_t st =
	    rr_net_hs_start_accept(&s->hs, &s->tls->tls, sock, (uint32_t) p->node_id,
		                       atomic_load(&p->fresh), p->clients != NULL, &s->accepted);

	if (st != RR_OK) {
		RR_LOG_DEBUG("a connection was refused, status %d", (int) st);
		slot_free(s);
		return;
	}

	s->limit_ms = atomic_load(&p->handshake_ms);
	s->deadline_us = after(now, s->limit_ms);
	s->fresh_until_us = after(now, FRESH_MS);

	if (step(p, s, now)) {
		p->accepting[p->accept_count++] = s;
		p->accept_fresh++;
	}
}

/* A burst waits in the listen queue, where its deadlines have not started, not in the loop. */
static bool may_accept(const rr_net_peers_t *p)
{
	return p->accept_count < p->accept_cap && p->accept_fresh < FRESH_MAX;
}

/* Accept what waits, while a place is free and few handshakes are fresh. */
static void accept_waiting(rr_net_peers_t *p, uint64_t now)
{
	while (may_accept(p)) {
		rr_socket_t sock;
		rr_status_t st = rr_socket_accept(&p->listener, 0, &sock);

		if (st == RR_ERR_TIMEOUT) {
			return;
		}

		if (st != RR_OK) {
			RR_LOG_WARN("accept failed, status %d", (int) st);
			p->accept_rest_us = after(now, RR_NET_POLL_MS);
			return;
		}

		start(p, sock, now);
	}

	if (p->accept_count < p->accept_cap) {
		return;
	}

	if (now - p->full_warn_us >= FULL_WARN_US || p->full_warn_us == 0) {
		RR_LOG_WARN(
		    "all %zu handshake places are in use, new connections wait in the listen queue "
		    "(max_connections plus both reserved_*_connections at start, plus %u node links)",
		    p->accept_cap, (unsigned) RR_NET_LINKS_MAX);
		p->full_warn_us = now;
	}
}

/* Step the handshakes with events or a passed deadline; keep the ones still in flight. */
static void run_handshakes(rr_net_peers_t *p, uint64_t now)
{
	size_t kept = 0;

	p->accept_fresh = 0;

	for (size_t i = 0; i < p->accept_count; i++) {
		rr_net_accept_slot_t *s = p->accepting[i];
		bool live = true;

		if (s->events != 0 || now >= s->deadline_us) {
			s->events = 0;
			live = step(p, s, now);
		}

		if (live) {
			p->accepting[kept++] = s;
			p->accept_fresh += now < s->fresh_until_us ? 1u : 0u;
		}
	}

	p->accept_count = kept;
}

/* The listener is in the loop only while it may accept and no error rest is running. */
static void set_listening(rr_net_peers_t *p, uint64_t now)
{
	bool want = may_accept(p) && now >= p->accept_rest_us;

	if (want == p->listening) {
		return;
	}

	rr_status_t st = want ? rr_evloop_add(&p->accept_ev, &p->listener, RR_EVLOOP_READ, p)
	                      : rr_evloop_remove(&p->accept_ev, &p->listener);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot change the watch of the listener, status %d", (int) st);
		p->accept_rest_us = after(now, RR_NET_POLL_MS);
		return;
	}

	p->listening = want;
}

static uint32_t wait_ms(const rr_net_peers_t *p, uint64_t now)
{
	uint64_t next = after(now, WAIT_MAX_MS);

	if (!p->listening && p->accept_rest_us > now && p->accept_rest_us < next) {
		next = p->accept_rest_us;
	}

	for (size_t i = 0; i < p->accept_count; i++) {
		const rr_net_accept_slot_t *s = p->accepting[i];

		if (s->deadline_us < next) {
			next = s->deadline_us;
		}

		/* A handshake that stops being fresh may let the listener back in. */
		if (!p->listening && s->fresh_until_us > now && s->fresh_until_us < next) {
			next = s->fresh_until_us;
		}
	}

	return next <= now ? 0 : (uint32_t) ((next - now + 999u) / 1000u);
}

void *rr_net_accept_main(void *arg)
{
	rr_net_peers_t *p = arg;
	rr_evloop_event_t events[RR_EVLOOP_BATCH_MAX];
	uint64_t now = now_us(0);

	while (!atomic_load(&p->stopping)) {
		bool readable = false;
		bool woken = false;
		size_t n = 0;

		set_listening(p, now);

		rr_status_t st =
		    rr_evloop_wait(&p->accept_ev, wait_ms(p, now), events, RR_EVLOOP_BATCH_MAX, &n, &woken);

		if (st != RR_OK) {
			RR_LOG_ERROR("the listener loop cannot wait, status %d", (int) st);
			rr_clock_sleep_ms(RR_NET_POLL_MS);
		}

		now = now_us(now);

		for (size_t i = 0; i < n; i++) {
			if (events[i].token == p) {
				readable = true;
			} else {
				rr_net_accept_slot_t *s = events[i].token;

				s->events |= events[i].events;
			}
		}

		run_handshakes(p, now);

		if (readable) {
			accept_waiting(p, now);
		}
	}

	for (size_t i = 0; i < p->accept_count; i++) {
		unwatch(p, p->accepting[i]);
		slot_free(p->accepting[i]);
	}

	p->accept_count = 0;
	return NULL;
}
