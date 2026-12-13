/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/net/protocol.h"
#include "ratchet/server/server.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

static bool has_name(const rr_net_ext_names_t *n, const char *name)
{
	for (size_t i = 0; i < n->count; i++) {
		if (strcmp(n->name[i], name) == 0) {
			return true;
		}
	}

	return false;
}

/* The index of the report of a node, or extl_count when there is none. */
static size_t find(const struct rr_server *srv, int32_t id)
{
	size_t i = 0;

	while (i < srv->extl_count && srv->extl[i].id != id) {
		i++;
	}

	return i;
}

/* Fill n with the names of the extensions that this node has loaded. */
static bool own_names(rr_net_ext_names_t *n)
{
	const char *names[RR_NET_EXTS_MAX];
	size_t count = rr_hooks_ext_names(names, RR_NET_EXTS_MAX);

	memset(n, 0, sizeof(*n));

	for (size_t i = 0; i < count; i++) {
		if (strlen(names[i]) > RR_NET_EXT_NAME_BYTES) {
			return false;
		}

		memcpy(n->name[i], names[i], strlen(names[i]));
	}

	n->count = (uint8_t) count;
	return true;
}

rr_status_t rr_srvextl_init(struct rr_server *srv)
{
	rr_status_t st = rr_mutex_init(&srv->extl_mu);

	srv->extl_mu_ready = st == RR_OK;
	return st;
}

void rr_srvextl_destroy(struct rr_server *srv)
{
	if (srv->extl_mu_ready) {
		rr_mutex_destroy(&srv->extl_mu);
		srv->extl_mu_ready = false;
	}
}

/* Send the names to the cluster leader when it is new, the names changed or it is time. */
static void report_to(struct rr_server *srv, int32_t leader, uint64_t now)
{
	rr_net_ext_names_t n;
	uint8_t body[RR_NET_EXT_LOADED_MAX_BYTES];
	size_t len = 0;

	if (!own_names(&n)) {
		RR_LOG_WARN("cannot report the loaded extensions to the leader: a name is too long");
		return;
	}

	if (leader == srv->extl_sent_to && n.count == srv->extl_sent_n &&
	    now - srv->extl_sent_us < RR_SRVEXTL_SEND_US) {
		return;
	}

	if (rr_net_ext_loaded_encode(&n, body, &len) != RR_OK) {
		RR_LOG_WARN("cannot report the loaded extensions to the leader: a name is not valid");
		return;
	}

	rr_status_t st = rr_net_peers_send_aux(srv->net, RR_GROUP_CLUSTER_ID, leader,
	                                       RR_NET_FRAME_EXT_LOADED, body, len);

	if (st != RR_OK) {
		RR_LOG_DEBUG("cannot queue the extension list for node %d, status %d", (int) leader,
		             (int) st);
	}

	srv->extl_sent_to = leader;
	srv->extl_sent_n = n.count;
	srv->extl_sent_us = now;
}

void rr_srvextl_tick(struct rr_server *srv)
{
	const rr_consensus_t *cluster = srv->cluster.consensus;
	bool leads = rr_consensus_is_leader(cluster);
	uint64_t now = 0;

	if (!leads) {
		srv->extl_led_us = 0;
		rr_mutex_lock(&srv->extl_mu);
		srv->extl_count = 0;
		rr_mutex_unlock(&srv->extl_mu);
	}

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (leads && srv->extl_led_us == 0) {
		srv->extl_led_us = now;
	}

	if (srv->net == NULL) {
		return;
	}

	int32_t leader = leads ? 0 : rr_consensus_leader_id(cluster);

	if (leader <= 0) {
		srv->extl_sent_to = 0;
	} else {
		report_to(srv, leader, now);
	}
}

rr_status_t rr_srvextl_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                size_t len)
{
	struct rr_server *srv = ctx;
	rr_net_ext_names_t n;
	uint64_t now = 0;

	if (type != RR_NET_FRAME_EXT_LOADED || rr_net_ext_loaded_decode(body, len, &n) != RR_OK) {
		RR_LOG_WARN("node %d sent a bad extension list frame", (int) from);
		return RR_ERR_INVALID;
	}

	if (!rr_consensus_is_leader(srv->cluster.consensus) || rr_srvclock_us(&now) != RR_OK) {
		return RR_OK;
	}

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, from);

	if (i == srv->extl_count && i < RR_CONSENSUS_MEMBERS_MAX) {
		srv->extl_count++;
	}

	if (i < srv->extl_count) {
		srv->extl[i].id = from;
		srv->extl[i].us = now;
		srv->extl[i].names = n;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return RR_OK;
}

rr_extl_state_t rr_srvextl_state(struct rr_server *srv, int32_t node, const char *name)
{
	if (node == (int32_t) srv->cfg.global.node_id) {
		bool apply = false;

		return rr_hooks_ext_loaded(name, &apply) ? RR_EXTL_HAS : RR_EXTL_LACKS;
	}

	rr_extl_state_t state = RR_EXTL_UNKNOWN;
	uint64_t now = 0;

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->extl_count && rr_srvclock_us(&now) == RR_OK &&
	    now - srv->extl[i].us <= RR_SRVEXTL_STALE_US) {
		state = has_name(&srv->extl[i].names, name) ? RR_EXTL_HAS : RR_EXTL_LACKS;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return state;
}

/* Fill gap with the first node that lacks a name, else with the first that is not known. */
static bool find_gap(const int32_t *nodes, size_t node_count, const char *const *names,
                     size_t name_count, rr_server_ext_state_fn state, void *ctx,
                     rr_server_ext_gap_t *gap)
{
	bool miss = false;

	for (size_t n = 0; n < node_count; n++) {
		for (size_t i = 0; i < name_count; i++) {
			int s = state(ctx, nodes[n], names[i]);

			if (s == 1 || (miss && s != 0)) {
				continue;
			}

			gap->node = nodes[n];
			gap->name = names[i];
			gap->state = s == 0 ? 0 : -1;

			if (s == 0) {
				return true;
			}

			miss = true;
		}
	}

	return miss;
}

rr_status_t rr_server_ext_precheck(const int32_t *nodes, size_t node_count,
                                   const char *const *names, size_t name_count, bool force,
                                   rr_server_ext_state_fn state, void *ctx,
                                   rr_server_ext_gap_t *gap)
{
	if (state == NULL || (node_count != 0 && nodes == NULL) || (name_count != 0 && names == NULL)) {
		return RR_ERR_INVALID;
	}

	rr_server_ext_gap_t found = {0};

	if (!find_gap(nodes, node_count, names, name_count, state, ctx, &found)) {
		return RR_OK;
	}

	if (gap != NULL) {
		*gap = found;
	}

	return force ? RR_OK : RR_ERR_EXT_MISSING;
}

/* Raft thread: a peer may not have reported yet, so its silence is not a lack. */
static bool new_leader(const struct rr_server *srv)
{
	uint64_t now = 0;

	if (srv->extl_led_us == 0) {
		return true;
	}

	return rr_srvclock_us(&now) == RR_OK && now - srv->extl_led_us < RR_SRVEXTL_STALE_US;
}

static int state_of(void *ctx, int32_t node, const char *name)
{
	return rr_server_ext_node_state(ctx, node, name);
}

rr_status_t rr_srvextl_precheck(struct rr_server *srv, const char *const *names, size_t count,
                                bool force)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	int32_t nodes[RR_CONSENSUS_MEMBERS_MAX];
	size_t total =
	    rr_server_group_members(srv, RR_GROUP_CLUSTER_ID, members, RR_CONSENSUS_MEMBERS_MAX);
	rr_server_ext_gap_t gap = {0};

	if (total > RR_CONSENSUS_MEMBERS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < total; i++) {
		nodes[i] = members[i].id;
	}

	rr_status_t st = rr_server_ext_precheck(nodes, total, names, count, force, state_of, srv, &gap);
	bool wait = st == RR_ERR_EXT_MISSING && gap.state != 0 && new_leader(srv);

	if (gap.name != NULL) {
		RR_LOG_WARN("extension %s: node %d %s%s", gap.name, (int) gap.node,
		            gap.state == 0 ? "does not have it loaded"
		            : wait         ? "has not reported to this new cluster leader yet: try again"
		                           : "is not known",
		            force ? " (forced)" : "");
	}

	return wait ? RR_ERR_TIMEOUT : st;
}

int rr_server_ext_node_state(rr_server_t *srv, int32_t node, const char *name)
{
	switch (rr_srvextl_state(srv, node, name)) {
		case RR_EXTL_HAS:
			return 1;
		case RR_EXTL_LACKS:
			return 0;
		default:
			return -1;
	}
}
