/* SPDX-License-Identifier: AGPL-3.0-only */

#include "net_client_internal.h"

static bool take(rr_net_clients_t *cl, int pool)
{
	uint32_t used = atomic_load(&cl->used[pool]);

	while (used < atomic_load(&cl->limits[pool])) {
		if (atomic_compare_exchange_weak(&cl->used[pool], &used, used + 1u)) {
			return true;
		}
	}

	return false;
}

bool rr_net_clients_claim(rr_net_clients_t *cl, rr_net_client_slot_t *s)
{
	if (take(cl, RR_NET_POOL_NORMAL)) {
		s->pool = RR_NET_POOL_NORMAL;
		return true;
	}

	if (cl->hooks.classify == NULL || (atomic_load(&cl->limits[RR_NET_POOL_MONITOR]) == 0 &&
	                                   atomic_load(&cl->limits[RR_NET_POOL_ADMIN]) == 0)) {
		return false;
	}

	int cls = cl->hooks.classify(cl->hooks.ctx, s->principal);

	if (cls == RR_NET_CLASS_ADMIN && take(cl, RR_NET_POOL_ADMIN)) {
		s->pool = RR_NET_POOL_ADMIN;
		return true;
	}

	if (cls >= RR_NET_CLASS_MONITOR && take(cl, RR_NET_POOL_MONITOR)) {
		s->pool = RR_NET_POOL_MONITOR;
		return true;
	}

	return false;
}

void rr_net_clients_release(rr_net_clients_t *cl, rr_net_client_slot_t *s)
{
	if (s->pool >= 0) {
		atomic_fetch_sub(&cl->used[s->pool], 1u);
		s->pool = -1;
	}
}
