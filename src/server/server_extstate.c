#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/apply.h"
#include "server_state_internal.h"

#define WARN_EVERY_US 1000000u

static void warn_state(const struct rr_server *srv, int state)
{
	if (state == RR_APPLY_EXT_STOPPED) {
		RR_LOG_WARN("an enabled extension with apply-path hooks is not loaded: apply is stopped, "
		            "this node is unhealthy and cannot become leader (extension = %s, topic_id = "
		            "%u)",
		            srv->ext_bad, (unsigned) srv->ext_bad_topic);
	} else {
		RR_LOG_WARN("an enabled extension is not loaded: this node is unhealthy and cannot become "
		            "leader (extension = %s, topic_id = %u)",
		            srv->ext_bad, (unsigned) srv->ext_bad_topic);
	}
}

/* Raft thread. The apply step calls it when the state changes, also during the replay. */
void rr_server_ext_state_cb(void *ctx, rr_apply_ext_state_t state, const char *ext,
                            uint32_t topic_id)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;

	snprintf(srv->ext_bad, sizeof(srv->ext_bad), "%s", ext);
	srv->ext_bad_topic = topic_id;
	srv->ext_warn_us = 0;
	atomic_store_explicit(&srv->ext_health, (int) state, memory_order_release);
	rr_server_ext_sync(srv);

	if (state == RR_APPLY_EXT_OK) {
		RR_LOG_INFO("every enabled extension is loaded: this node is healthy again");
		return;
	}

	warn_state(srv, (int) state);
	rr_clock_monotonic_us(&srv->ext_warn_us);
}

void rr_server_ext_sync(struct rr_server *srv)
{
	if (srv->data.consensus != NULL) {
		int state = atomic_load_explicit(&srv->ext_health, memory_order_acquire);

		rr_consensus_set_electable(srv->data.consensus, state == RR_APPLY_EXT_OK);
		rr_consensus_set_apply_enabled(srv->data.consensus, state != RR_APPLY_EXT_STOPPED);
	}
}

void rr_srvext_state_tick(struct rr_server *srv)
{
	int state = atomic_load_explicit(&srv->ext_health, memory_order_acquire);
	uint64_t now = 0;

	if (state == RR_APPLY_EXT_OK || rr_clock_monotonic_us(&now) != RR_OK ||
	    now - srv->ext_warn_us < WARN_EVERY_US) {
		return;
	}

	srv->ext_warn_us = now;
	warn_state(srv, state);
}

int rr_server_ext_health(const rr_server_t *srv)
{
	return atomic_load_explicit(&srv->ext_health, memory_order_acquire);
}
