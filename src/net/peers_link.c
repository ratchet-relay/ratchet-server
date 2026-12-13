/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

static uint64_t after(uint64_t now, uint32_t ms)
{
	return now + (uint64_t) ms * 1000u;
}

/* Wait for the socket of the link with this interest (0 keeps it with no events). */
static rr_status_t watch(rr_net_link_t *l, const rr_socket_t *s, uint32_t interest)
{
	const rr_evloop_t *ev = &l->loop->ev;
	rr_status_t st = RR_OK;

	if (!l->registered) {
		st = rr_evloop_add(ev, s, interest, l);
		l->registered = st == RR_OK;
	} else if (interest != l->interest) {
		st = rr_evloop_modify(ev, s, interest, l);
	}

	if (st == RR_OK) {
		l->interest = interest;
	} else {
		RR_LOG_ERROR("cannot watch the connection to node %d, status %d", (int) l->id, (int) st);
	}

	return st;
}

/* Take the socket out of the loop. Before every close. */
static void unwatch(rr_net_link_t *l, const rr_socket_t *s)
{
	if (!l->registered) {
		return;
	}

	rr_status_t st = rr_evloop_remove(&l->loop->ev, s);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot stop watching the connection to node %d, status %d", (int) l->id,
		             (int) st);
	}

	l->registered = false;
	l->interest = 0;
}

static void pause_for(rr_net_link_t *l, uint32_t ms, uint64_t now)
{
	l->state = RR_NET_LINK_PAUSE;
	l->deadline_us = after(now, ms);
}

static void dial_failed(rr_net_link_t *l, rr_status_t st, uint64_t now)
{
	if (st == RR_ERR_TIMEOUT) {
		RR_LOG_DEBUG("node %d did not finish the handshake in time (handshake_timeout = %ums)",
		             (int) l->id, (unsigned) l->hs_limit_ms);
	} else {
		RR_LOG_DEBUG("cannot connect to node %d, status %d (host = %s, port = %u)", (int) l->id,
		             (int) st, l->host, (unsigned) l->port);
	}

	pause_for(l, RR_NET_RETRY_MS, now);
}

static void end_handshake(rr_net_link_t *l)
{
	rr_net_hs_end(&l->hs);
	rr_net_tls_ref_release(l->hs_tls);
	l->hs_tls = NULL;
}

static void live(rr_net_link_t *l, uint32_t events, uint64_t now);

static void go_live(rr_net_link_t *l, rr_net_conn_t *c, uint64_t now)
{
	l->state = RR_NET_LINK_LIVE;
	rr_net_live_start(l, c, now);

	/* The record that carried the HELLO may hold the next frame: pump before any wait. */
	live(l, 0, now);
}

/* The live link ended. The dial side pauses longer while each link closes without data. */
static void live_down(rr_net_link_t *l, uint64_t now)
{
	unwatch(l, &l->live.c->sock);

	bool heard = rr_net_live_end(l);

	l->deadline_us = 0;
	l->again = false;

	if (!l->dial) {
		l->state = RR_NET_LINK_IDLE;
		return;
	}

	if (heard) {
		l->pause_ms = RR_NET_RETRY_MS;
		pause_for(l, 0, now);
		return;
	}

	pause_for(l, l->pause_ms, now);
	l->pause_ms = l->pause_ms < RR_NET_REDIAL_MAX_MS / 2 ? l->pause_ms * 2 : RR_NET_REDIAL_MAX_MS;
}

static void live(rr_net_link_t *l, uint32_t events, uint64_t now)
{
	uint32_t interest = 0;
	bool again = false;

	if (!rr_net_live_pump(l, now, events, &interest, &again) ||
	    watch(l, &l->live.c->sock, interest) != RR_OK) {
		live_down(l, now);
		return;
	}

	l->again = again;
	l->deadline_us = after(l->live.last_rx_us, rr_net_live_idle_ms(l->owner) + 1u);
}

static void handshake(rr_net_link_t *l, uint64_t now)
{
	/* A failed step frees the socket, so it leaves the loop first. */
	unwatch(l, &l->hs.conn->sock);

	if (now >= l->deadline_us) {
		end_handshake(l);
		dial_failed(l, RR_ERR_TIMEOUT, now);
		return;
	}

	rr_net_io_t want = RR_NET_IO_DONE;
	rr_status_t st = rr_net_hs_step(&l->hs, &want);

	if (st == RR_OK && want == RR_NET_IO_DONE) {
		rr_net_conn_t *c = rr_net_hs_take(&l->hs);

		end_handshake(l);
		go_live(l, c, now);
		return;
	}

	if (st == RR_OK) {
		st = watch(l, &l->hs.conn->sock,
		           want == RR_NET_IO_WANT_READ ? RR_EVLOOP_READ : RR_EVLOOP_WRITE);

		if (st == RR_OK) {
			return;
		}
	}

	end_handshake(l);
	dial_failed(l, st, now);
}

static void start_handshake(rr_net_link_t *l, uint64_t now)
{
	rr_net_peers_t *p = l->owner;
	rr_socket_t sock = l->dial_sock;
	rr_net_tls_ref_t *tls = rr_net_peers_tls_acquire(p);

	l->dial_sock.fd = -1;

	if (tls == NULL) {
		rr_socket_close(&sock);
		dial_failed(l, RR_ERR_CRYPTO, now);
		return;
	}

	l->hs_limit_ms = atomic_load(&p->handshake_ms);

	rr_status_t st = rr_net_hs_start_dial(&l->hs, &tls->tls, sock, l->host, l->port, l->id,
	                                      (uint32_t) p->node_id, atomic_load(&p->fresh));

	if (st != RR_OK) {
		rr_net_tls_ref_release(tls);
		dial_failed(l, st, now);
		return;
	}

	l->hs_tls = tls;
	l->state = RR_NET_LINK_HANDSHAKE;
	l->deadline_us = after(now, l->hs_limit_ms);
	handshake(l, now);
}

/* Start a connect to the next resolved address. All failed: pause and dial again. */
static void connect_next(rr_net_link_t *l, uint64_t now)
{
	rr_status_t st = RR_ERR_IO;

	while (l->addr_next < l->addrs.n) {
		rr_socket_t s;

		st = rr_socket_connect_start(&l->addrs.addr[l->addr_next++], &s);

		if (st != RR_OK) {
			continue;
		}

		st = watch(l, &s, RR_EVLOOP_WRITE);

		if (st != RR_OK) {
			rr_socket_close(&s);
			continue;
		}

		l->dial_sock = s;
		l->state = RR_NET_LINK_CONNECTING;
		l->deadline_us = after(now, RR_NET_CONNECT_MS);
		return;
	}

	dial_failed(l, st, now);
}

static void connecting(rr_net_link_t *l, uint64_t now)
{
	bool connected = false;
	rr_status_t st = rr_socket_connect_finish(&l->dial_sock, &connected);

	if (st == RR_OK && !connected && now < l->deadline_us) {
		return;
	}

	unwatch(l, &l->dial_sock);

	if (st == RR_OK && connected) {
		start_handshake(l, now);
		return;
	}

	rr_socket_close(&l->dial_sock);
	connect_next(l, now);
}

static void resolved(rr_net_link_t *l, uint64_t now)
{
	l->resolved = false;

	if (l->resolve_st != RR_OK) {
		dial_failed(l, l->resolve_st, now);
		return;
	}

	l->addr_next = 0;
	connect_next(l, now);
}

void rr_net_link_attach(rr_net_link_t *l, uint64_t now)
{
	l->dial_sock.fd = -1;
	l->pause_ms = RR_NET_RETRY_MS;
	l->state = RR_NET_LINK_IDLE;
	l->deadline_us = 0;

	if (l->dial) {
		pause_for(l, 0, now);
	}
}

void rr_net_link_release(rr_net_link_t *l)
{
	switch (l->state) {
		case RR_NET_LINK_CONNECTING:
			unwatch(l, &l->dial_sock);
			rr_socket_close(&l->dial_sock);
			break;
		case RR_NET_LINK_HANDSHAKE:
			unwatch(l, &l->hs.conn->sock);
			end_handshake(l);
			break;
		case RR_NET_LINK_LIVE: {
			unwatch(l, &l->live.c->sock);

			bool heard = rr_net_live_end(l);

			RR_UNUSED(heard);
			break;
		}
		default:
			break;
	}

	l->deadline_us = 0;
	l->again = false;

	/* The resolver still holds a link that is RESOLVING: it stays so until it comes back. */
	if (l->state != RR_NET_LINK_RESOLVING) {
		l->state = RR_NET_LINK_IDLE;
	}
}

static rr_net_conn_t *take_pending(rr_net_link_t *l)
{
	if (rr_mutex_lock(&l->mu) != RR_OK) {
		return NULL;
	}

	rr_net_conn_t *c = l->pending;

	l->pending = NULL;

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
	return c;
}

void rr_net_link_run(rr_net_link_t *l, uint32_t events, uint64_t now)
{
	if (atomic_load(&l->removed)) {
		rr_net_link_release(l);

		if (l->state != RR_NET_LINK_RESOLVING || l->resolved) {
			l->attached = false;
		}

		return;
	}

	if (atomic_exchange(&l->kill, false) && l->state == RR_NET_LINK_LIVE) {
		live_down(l, now);
		events = 0;
	}

	if (!l->dial) {
		rr_net_conn_t *c = take_pending(l);

		if (c != NULL) {
			if (l->state == RR_NET_LINK_LIVE) {
				live_down(l, now);
			}

			go_live(l, c, now);
			return;
		}
	}

	switch (l->state) {
		case RR_NET_LINK_PAUSE:
			if (now >= l->deadline_us) {
				l->deadline_us = 0;
				l->state = RR_NET_LINK_RESOLVING;
				rr_net_resolve_queue(l);
			}

			break;
		case RR_NET_LINK_RESOLVING:
			if (l->resolved) {
				resolved(l, now);
			}

			break;
		case RR_NET_LINK_CONNECTING:
			connecting(l, now);
			break;
		case RR_NET_LINK_HANDSHAKE:
			handshake(l, now);
			break;
		case RR_NET_LINK_LIVE:
			live(l, events, now);
			break;
		default:
			break;
	}
}
