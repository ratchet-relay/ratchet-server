/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

/* Wait on the link condition. Returns when signalled, on a timeout or when the node stops. */
static void rest(rr_net_link_t *l, uint32_t ms)
{
	if (rr_mutex_lock(&l->mu) != RR_OK) {
		return;
	}

	if (!atomic_load(&l->owner->stopping) && !atomic_load(&l->removed) && l->pending == NULL) {
		rr_status_t st = rr_cond_timedwait(&l->cv, &l->mu, ms);

		RR_UNUSED(st);
	}

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
}

static rr_net_conn_t *take_pending(rr_net_link_t *l)
{
	rr_net_conn_t *c = NULL;

	if (rr_mutex_lock(&l->mu) != RR_OK) {
		return NULL;
	}

	c = l->pending;
	l->pending = NULL;

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
	return c;
}

static rr_net_conn_t *dial_once(rr_net_link_t *l)
{
	rr_net_peers_t *p = l->owner;
	rr_net_conn_t *c = NULL;
	rr_net_tls_ref_t *tls = rr_net_peers_tls_acquire(p);

	if (tls == NULL) {
		rest(l, RR_NET_RETRY_MS);
		return NULL;
	}

	uint32_t limit_ms = atomic_load(&p->handshake_ms);
	rr_status_t st =
	    rr_net_conn_dial(&tls->tls, l->host, l->port, l->id, (uint32_t) p->node_id,
		                 atomic_load(&p->fresh), RR_NET_CONNECT_MS, limit_ms, &p->stopping, &c);

	rr_net_tls_ref_release(tls);

	if (st == RR_OK) {
		return c;
	}

	if (st == RR_ERR_TIMEOUT) {
		RR_LOG_DEBUG("node %d did not finish the handshake in time (handshake_timeout = %ums)",
		             (int) l->id, (unsigned) limit_ms);
	} else {
		RR_LOG_DEBUG("cannot connect to node %d, status %d (host = %s, port = %u)", (int) l->id,
		             (int) st, l->host, (unsigned) l->port);
	}
	rest(l, RR_NET_RETRY_MS);
	return NULL;
}

void *rr_net_link_main(void *arg)
{
	rr_net_link_t *l = arg;
	uint32_t pause_ms = RR_NET_RETRY_MS;

	while (!atomic_load(&l->owner->stopping) && !atomic_load(&l->removed)) {
		rr_net_conn_t *c = NULL;

		if (l->dial) {
			c = dial_once(l);
		} else {
			c = take_pending(l);

			if (c == NULL) {
				rest(l, RR_NET_POLL_MS);
			}
		}

		if (c == NULL) {
			continue;
		}

		if (rr_net_link_serve(l, c)) {
			pause_ms = RR_NET_RETRY_MS;
			continue;
		}

		/* A peer that closes each link at once is dialed less and less often. */
		rest(l, pause_ms);
		pause_ms = pause_ms < RR_NET_REDIAL_MAX_MS / 2 ? pause_ms * 2 : RR_NET_REDIAL_MAX_MS;
	}

	atomic_store(&l->done, true);

	return NULL;
}
