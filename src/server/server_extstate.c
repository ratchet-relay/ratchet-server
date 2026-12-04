#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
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

/* Raft thread. The apply step calls it when the state changes, also during the replay. */
void rr_server_ext_state_cb(void *ctx, rr_apply_ext_state_t state, const char *ext,
                            uint32_t topic_id)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	rr_apply_ext_state_t worst = state; /* the group may not be in the list yet */

	snprintf(g->ext_bad, sizeof(g->ext_bad), "%s", ext);
	g->ext_bad_topic = topic_id;
	g->ext_state = state;

	for (const rr_server_group_t *d = srv->groups; d != NULL; d = d->next) {
		worst = d->ext_state > worst ? d->ext_state : worst;
	}

	atomic_store_explicit(&srv->ext_health, (int) worst, memory_order_release);
	rr_server_ext_sync(g);

	if (state != RR_APPLY_EXT_OK) {
		warn_state(g);
		rr_clock_monotonic_us(&srv->ext_warn_us);
	} else if (worst == RR_APPLY_EXT_OK) {
		RR_LOG_INFO("every enabled extension is loaded: this node is healthy again");
	}
}

void rr_server_ext_sync(rr_server_group_t *g)
{
	if (g->consensus != NULL) {
		rr_consensus_set_electable(g->consensus, g->ext_state == RR_APPLY_EXT_OK);
		rr_consensus_set_apply_enabled(g->consensus, g->ext_state != RR_APPLY_EXT_STOPPED);
	}
}

void rr_srvext_state_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_server_ext_health(srv) == RR_APPLY_EXT_OK || rr_clock_monotonic_us(&now) != RR_OK ||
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
