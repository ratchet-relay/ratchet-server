/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"

void rr_net_resolve_queue(rr_net_link_t *l)
{
	rr_net_peers_t *p = l->owner;

	if (rr_mutex_lock(&p->res_mu) != RR_OK) {
		RR_LOG_ERROR("cannot lock the resolver queue for node %d", (int) l->id);
		rr_net_loop_post_resolved(l, RR_ERR_IO);
		return;
	}

	l->resolve_next = NULL;

	if (p->res_tail != NULL) {
		p->res_tail->resolve_next = l;
	} else {
		p->res_head = l;
	}

	p->res_tail = l;

	rr_status_t st = rr_cond_signal(&p->res_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&p->res_mu);
	RR_UNUSED(st);
}

static rr_net_link_t *next(rr_net_peers_t *p)
{
	rr_net_link_t *l = NULL;

	if (rr_mutex_lock(&p->res_mu) != RR_OK) {
		return NULL;
	}

	while (!atomic_load(&p->stopping) && p->res_head == NULL) {
		if (rr_cond_wait(&p->res_cv, &p->res_mu) != RR_OK) {
			break;
		}
	}

	if (!atomic_load(&p->stopping) && p->res_head != NULL) {
		l = p->res_head;
		p->res_head = l->resolve_next;

		if (p->res_head == NULL) {
			p->res_tail = NULL;
		}
	}

	rr_status_t st = rr_mutex_unlock(&p->res_mu);

	RR_UNUSED(st);
	return l;
}

/* A lookup may block for as long as the system resolver takes: never on a loop thread. */
void *rr_net_resolve_main(void *arg)
{
	rr_net_peers_t *p = arg;

	while (!atomic_load(&p->stopping)) {
		rr_net_link_t *l = next(p);

		if (l == NULL) {
			continue;
		}

		rr_status_t st = rr_socket_resolve(l->host, l->port, &l->addrs);

		rr_net_loop_post_resolved(l, st);
	}

	return NULL;
}

void rr_net_resolve_stop(rr_net_peers_t *p)
{
	if (!p->res_ready || rr_mutex_lock(&p->res_mu) != RR_OK) {
		return;
	}

	rr_status_t st = rr_cond_broadcast(&p->res_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&p->res_mu);
	RR_UNUSED(st);
}
