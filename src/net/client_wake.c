#include "net_cert_internal.h"
#include "net_client_internal.h"
#include "net_peers_internal.h"
#include "ratchet/core/macros.h"
#include "ratchet/net/peers.h"

rr_status_t rr_net_clients_wake_add(rr_net_clients_t *cl, const rr_wakeup_t *w)
{
	rr_status_t st = rr_mutex_lock(&cl->wake_mu);

	if (st != RR_OK) {
		return st;
	}

	if (cl->wake_count < cl->cap) {
		cl->wakes[cl->wake_count++] = w;
	} else {
		st = RR_ERR_LIMIT;
	}

	rr_status_t un = rr_mutex_unlock(&cl->wake_mu);

	return st != RR_OK ? st : un;
}

void rr_net_clients_wake_remove(rr_net_clients_t *cl, const rr_wakeup_t *w)
{
	if (rr_mutex_lock(&cl->wake_mu) != RR_OK) {
		return;
	}

	for (size_t i = 0; i < cl->wake_count; i++) {
		if (cl->wakes[i] == w) {
			cl->wakes[i] = cl->wakes[--cl->wake_count];
			break;
		}
	}

	rr_status_t st = rr_mutex_unlock(&cl->wake_mu);

	RR_UNUSED(st);
}

void rr_net_clients_wake(rr_net_clients_t *cl)
{
	if (rr_mutex_lock(&cl->wake_mu) != RR_OK) {
		return;
	}

	for (size_t i = 0; i < cl->wake_count; i++) {
		rr_wakeup_signal(cl->wakes[i]);
	}

	rr_status_t st = rr_mutex_unlock(&cl->wake_mu);

	RR_UNUSED(st);
}

void rr_net_peers_wake_clients(rr_net_peers_t *p)
{
	if (p != NULL && p->clients != NULL) {
		rr_net_clients_wake(p->clients);
	}
}

void rr_net_peers_set_client_limits(rr_net_peers_t *p, const rr_net_client_limits_t *lim)
{
	if (p != NULL && p->clients != NULL) {
		rr_net_clients_set_limits(p->clients, lim);
	}
}

bool rr_net_peers_certs_waiting(rr_net_peers_t *p)
{
	return p != NULL && p->clients != NULL && rr_net_cert_seen_waiting(p->clients->certs);
}

rr_status_t rr_net_peers_take_certs(rr_net_peers_t *p, size_t max, rr_net_cert_fn fn, void *ctx)
{
	if (p == NULL || p->clients == NULL || fn == NULL) {
		return RR_OK;
	}

	return rr_net_cert_seen_take(p->clients->certs, max, fn, ctx);
}
