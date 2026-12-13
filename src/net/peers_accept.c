/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

/* Give an accepted link to the thread of its peer. A live link of that peer is closed. */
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

	rr_status_t st = rr_cond_signal(&l->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&l->mu);
	RR_UNUSED(st);
	rr_wakeup_signal(&l->wake);
	rr_net_conn_free(old);
}

static void accept_one(rr_net_peers_t *p, rr_socket_t sock)
{
	rr_net_accepted_t a;
	rr_net_tls_ref_t *tls = rr_net_peers_tls_acquire(p);

	if (tls == NULL) {
		rr_socket_close(&sock);
		return;
	}

	uint32_t limit_ms = atomic_load(&p->handshake_ms);
	rr_status_t st =
	    rr_net_conn_accept(&tls->tls, sock, (uint32_t) p->node_id, atomic_load(&p->fresh),
		                   p->clients != NULL, limit_ms, &p->stopping, &a);

	rr_net_tls_ref_release(tls);

	if (st == RR_ERR_TIMEOUT) {
		RR_LOG_DEBUG("a connection did not finish the handshake in time (handshake_timeout = %ums)",
		             (unsigned) limit_ms);
	} else if (st != RR_OK) {
		RR_LOG_DEBUG("a connection was refused, status %d", (int) st);
	}

	if (st != RR_OK) {
		return;
	}

	if (a.kind == RR_NET_ACCEPT_CLIENT) {
		rr_net_clients_adopt(p->clients, &a);
		return;
	}

	rr_net_conn_t *c = a.conn;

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

void *rr_net_accept_main(void *arg)
{
	rr_net_peers_t *p = arg;

	while (!atomic_load(&p->stopping)) {
		rr_socket_t sock;
		rr_status_t st = rr_socket_accept(&p->listener, RR_NET_POLL_MS, &sock);

		if (st == RR_OK) {
			accept_one(p, sock);
		} else if (st != RR_ERR_TIMEOUT) {
			RR_LOG_WARN("accept failed, status %d", (int) st);
		}
	}

	return NULL;
}
