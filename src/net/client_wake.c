/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_client_internal.h"
#include "net_peers_internal.h"
#include "ratchet/net/peers.h"

void rr_net_peers_wake_clients(rr_net_peers_t *p, uint32_t key)
{
	if (p != NULL && p->clients != NULL) {
		rr_net_clients_wake_key(p->clients, key);
	}
}

void rr_net_peers_refuse_clients(rr_net_peers_t *p)
{
	if (p != NULL && p->clients != NULL) {
		atomic_store(&p->clients->refusing, true);
	}
}

void rr_net_peers_set_client_limits(rr_net_peers_t *p, const rr_net_client_limits_t *lim)
{
	if (p != NULL && p->clients != NULL) {
		rr_net_clients_set_limits(p->clients, lim);
	}
}
