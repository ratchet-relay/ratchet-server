/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

#define WARN_EVERY_US 1000000u

static void warn_state(const rr_server_group_t *g)
{
	if (g->ext_state == RR_APPLY_EXT_STOPPED) {
		RR_LOG_WARN("an enabled extension with apply-path hooks is not loaded: apply is stopped, "
		            "this node is unhealthy and cannot become leader (extension = %s, topic_id = "
		            "%u)",
		            g->ext_bad, (unsigned) g->ext_bad_topic);
	} else {
		RR_LOG_WARN("an enabled extension is not loaded: this node is unhealthy and cannot become "
		            "leader (extension = %s, topic_id = %u)",
		            g->ext_bad, (unsigned) g->ext_bad_topic);
	}
}

/* Store and return the worst state of the groups in the list, and of state. */
static rr_apply_ext_state_t store_health(struct rr_server *srv, rr_apply_ext_state_t state)
{
	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		state = g->ext_state > state ? g->ext_state : state;
	}

	atomic_store_explicit(&srv->ext_health, (int) state, memory_order_release);
	return state;
}

void rr_server_ext_refresh(struct rr_server *srv)
{
	store_health(srv, RR_APPLY_EXT_OK);
}

/* Raft thread. The apply step calls it when the state changes, also during the replay. */
void rr_server_ext_state_cb(void *ctx, rr_apply_ext_state_t state, const char *ext,
                            uint32_t topic_id)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;

	snprintf(g->ext_bad, sizeof(g->ext_bad), "%s", ext);
	g->ext_bad_topic = topic_id;
	g->ext_state = state;

	/* The group may not be in the list yet. */
	rr_apply_ext_state_t worst = store_health(srv, state);

	rr_server_ext_sync(g);

	if (state != RR_APPLY_EXT_OK) {
		warn_state(g);
		rr_srvclock_us(&srv->ext_warn_us);
	} else if (worst == RR_APPLY_EXT_OK) {
		RR_LOG_INFO("every enabled extension is loaded: this node is healthy again");
	}
}

void rr_server_ext_sync(rr_server_group_t *g)
{
	if (g->consensus != NULL) {
		rr_consensus_set_electable(g->consensus, g->ext_state == RR_APPLY_EXT_OK && !g->log_full &&
		                                             !g->seg_full && !g->attach_stuck);
		rr_consensus_set_apply_enabled(g->consensus,
		                               g->ext_state != RR_APPLY_EXT_STOPPED && !g->seg_full);
	}
}

void rr_srvext_state_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_server_ext_health(srv) == RR_APPLY_EXT_OK || rr_srvclock_us(&now) != RR_OK ||
	    now - srv->ext_warn_us < WARN_EVERY_US) {
		return;
	}

	srv->ext_warn_us = now;

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->ext_state != RR_APPLY_EXT_OK) {
			warn_state(g);
		}
	}
}

int rr_server_ext_health(const rr_server_t *srv)
{
	return atomic_load_explicit(&srv->ext_health, memory_order_acquire);
}
