/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/consensus/consensus.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/mutex.h"
#include "server_state_internal.h"

/* The led entry of a group in a report; the led list is ascending by group id. */
static const rr_net_node_led_t *led_find(const rr_health_place_t *pl, uint32_t group_id)
{
	size_t lo = 0;
	size_t hi = pl->led_count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2u;

		if (pl->led[mid].group_id == group_id) {
			return &pl->led[mid];
		}

		if (pl->led[mid].group_id < group_id) {
			lo = mid + 1u;
		} else {
			hi = mid;
		}
	}

	return NULL;
}

bool rr_srvhealth_group_leader(struct rr_server *srv, uint32_t group_id, int32_t *node,
                               uint64_t *term, uint64_t *age_us)
{
	const rr_server_group_t *g = rr_server_group_find(srv, group_id);
	bool found = false;
	uint64_t now = 0;

	*node = 0;
	*term = 0;
	*age_us = 0;

	if (g != NULL && g->consensus != NULL && rr_consensus_leader_id(g->consensus) > 0) {
		*node = rr_consensus_leader_id(g->consensus);
		*term = rr_consensus_term(g->consensus);
		found = true;
	}

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return found;
	}

	rr_mutex_lock(&srv->extl_mu);

	for (size_t i = 0; i < srv->hnode_count; i++) {
		const rr_health_peer_t *p = &srv->hnodes[i];
		const rr_net_node_led_t *e = p->place != NULL ? led_find(p->place, group_id) : NULL;

		if (e == NULL) {
			continue;
		}

		uint64_t age = now >= p->us ? now - p->us : 0;

		if (!found || e->term > *term || (e->term == *term && age < *age_us)) {
			*node = p->id;
			*term = e->term;
			*age_us = age;
			found = true;
		}
	}

	rr_mutex_unlock(&srv->extl_mu);
	return found;
}
