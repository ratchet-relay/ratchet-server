/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/server/server.h"
#include "server_admit_internal.h"
#include "server_state_internal.h"

/* Messages the Raft thread takes from the network per tick, so timers and commits still run. */
#define NET_DRAIN_MAX 64u

static void net_wake(void *ctx)
{
	rr_server_wake(ctx);
}

/* The group of a frame id, or NULL. A frame of any other group is dropped and logged. */
static rr_server_group_t *group_of(struct rr_server *srv, uint32_t group_id, int32_t from)
{
	rr_server_group_t *g = rr_server_group_find(srv, group_id);

	if (g == NULL) {
		/* A leader sends to a node that has not applied the create entry of the group yet. */
		RR_LOG_DEBUG("a frame of an unknown group is dropped (group = %u, from node = %d)",
		             (unsigned) group_id, (int) from);
	}

	return g;
}

static bool self_votes(const struct rr_server *srv)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < n && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (members[i].id == (int32_t) srv->cfg.global.node_id) {
			return members[i].voting != 0;
		}
	}

	return false;
}

/*
 * Save how far the log was committed when this node joined the group. In the cluster group it
 * replays the older entries, which may list an earlier life of this node as a voter.
 */
static rr_status_t note_join(rr_server_group_t *g, const rr_consensus_msg_t *msg)
{
	struct rr_server *srv = g->srv;
	rr_meta_t *m = &g->replay.meta;
	bool joined = m->join_floor == UINT64_MAX;

	if (msg->leader_commit == 0 || (!joined && m->join_floor != 0)) {
		return RR_OK;
	}

	if (!joined &&
	    (g != &srv->cluster || rr_consensus_applied_index(g->consensus) != 0 || self_votes(srv))) {
		return RR_OK;
	}

	/*
	 * A new leader may not know yet how far the log was committed. It does once it has committed an
	 * entry of its own term. The cluster group cannot wait: the floor must be there before the
	 * first entry is applied.
	 */
	if (g != &srv->cluster && rr_consensus_applied_term(g->consensus) != msg->term) {
		return RR_OK;
	}

	m->join_floor = msg->leader_commit;
	return rr_meta_save(g->dir, m);
}

/*
 * A node that opened a group without its state may have lost a log that it had acknowledged. Its
 * vote could elect a leader without those entries, so it gives none until it has them again.
 */
static bool vote_blocked(const rr_server_group_t *g, const rr_consensus_msg_t *msg)
{
	return msg->type == RR_CONSENSUS_VOTE_REQ &&
	       rr_consensus_applied_index(g->consensus) < g->replay.meta.join_floor;
}

static rr_status_t net_recv(void *ctx, uint32_t group_id, int32_t from,
                            const rr_consensus_msg_t *msg)
{
	struct rr_server *srv = ctx;
	rr_server_group_t *g = group_of(srv, group_id, from);

	/* A refusal would close the link, which the other groups of the node share. */
	if (g == NULL || g->held_out || g->failed != RR_OK) {
		return RR_OK;
	}

#ifdef RR_TEST_HOOKS
	if (atomic_load(&srv->test_cut) == group_id + 1u) {
		return RR_OK;
	}
#endif

	rr_srvheard_note(srv, from);

	rr_status_t st = note_join(g, msg);

	if (st != RR_OK || vote_blocked(g, msg)) {
		return rr_server_group_fail(g, st, true);
	}

	st = rr_srvadmit_sender(g, from, msg);

	if (st != RR_OK) {
		return rr_server_group_fail(g, st, true);
	}

	/* A refusal would close the link, which the other groups of the node share. */
	if (!rr_consensus_member_known(g->consensus, from)) {
		if (g->stranger_warned != from) {
			RR_LOG_WARN("messages of group %u from node %d are dropped: its copy here does not "
			            "list the node",
			            (unsigned) g->id, (int) from);
			g->stranger_warned = from;
		}

		return RR_OK;
	}

	st = rr_consensus_recv(g->consensus, from, msg);

	if (st == RR_ERR_CORRUPT) {
		RR_LOG_ERROR("the copy of group %u here disagrees with node %d (term %llu) on a committed "
		             "log entry (applied %llu), so %s. A cluster node restored from a disk copy is "
		             "not supported: drop the node, wipe it and add it again (group = %u, "
		             "txlog_dir = %s)",
		             (unsigned) g->id, (int) from, (unsigned long long) msg->term,
		             (unsigned long long) rr_consensus_applied_index(g->consensus),
		             g == &srv->cluster ? "this node stops"
		                                : "the group is held out on this node until rrd restarts",
		             (unsigned) g->id, srv->cfg.global.txlog_dir);
	}

	return rr_server_group_fail(g, st, st != RR_ERR_CORRUPT);
}

rr_status_t rr_server_net_pump(struct rr_server *srv)
{
	if (srv->net == NULL) {
		return RR_OK;
	}

	rr_status_t st = rr_net_peers_drain(srv->net, NET_DRAIN_MAX, net_recv, srv);
	int32_t ids[RR_CONSENSUS_MEMBERS_MAX];

	/* A large message is still arriving: its sender is alive, so do not start an election. */
	size_t n = rr_net_peers_take_progress(srv->net, ids, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; st == RR_OK && i < n; i++) {
		for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
			rr_consensus_leader_alive(g->consensus, ids[i]);
		}

		rr_consensus_leader_alive(srv->cluster.consensus, ids[i]);
	}

	return st;
}

int rr_server_net_pending(struct rr_server *srv)
{
	return srv->net != NULL && rr_net_peers_has_inbound(srv->net);
}

/* The auxiliary node frames: cursors, lease consumers and the extension list of a node. */
static rr_status_t aux_frame(void *ctx, uint32_t group_id, int32_t from, uint8_t type,
                             const uint8_t *body, size_t len)
{
	struct rr_server *srv = ctx;

	if (type == RR_NET_FRAME_NODE_HEALTH) {
		return rr_srvhealth_on_frame(srv, group_id, from, body, len);
	}

	if (type == RR_NET_FRAME_MEMBERS_ASK || type == RR_NET_FRAME_MEMBERS) {
		return rr_srvmask_on_frame(srv, group_id, from, type, body, len);
	}

	rr_server_group_t *g = group_of(srv, group_id, from);

	if (g == NULL) {
		return RR_OK;
	}

	if (g == &srv->cluster && type == RR_NET_FRAME_EXT_LOADED) {
		return rr_srvextl_on_frame(ctx, from, type, body, len);
	}

	if ((type == RR_NET_FRAME_READ_INDEX || type == RR_NET_FRAME_READ_INDEX_OK) &&
	    g->consensus != NULL) {
		rr_srvread_on_frame(g, from, type, body, len);
		return RR_OK;
	}

	if (g == &srv->cluster || type == RR_NET_FRAME_EXT_LOADED) {
		RR_LOG_WARN("an auxiliary frame of the wrong group is dropped (type = %u, group = %u, "
		            "from node = %d)",
		            (unsigned) type, (unsigned) group_id, (int) from);

		return RR_OK;
	}

	if (type == RR_NET_FRAME_CURSOR_UPDATE) {
		return rr_srvcur_on_frame(g, from, type, body, len);
	}

	return rr_srvlease_on_frame(g, from, type, body, len);
}

#ifdef RR_TEST_HOOKS
rr_status_t rr_server_test_health_frame(rr_server_t *srv, uint32_t group_id, int32_t from,
                                        const uint8_t *body, size_t len)
{
	return aux_frame(srv, group_id, from, RR_NET_FRAME_NODE_HEALTH, body, len);
}
#endif

rr_status_t rr_server_net_ensure(struct rr_server *srv)
{
	const rr_global_config_t *g = &srv->cfg.global;
	rr_net_peers_config_t ncfg = {0};

	if (srv->net != NULL) {
		return RR_OK;
	}

	ncfg.node_id = (int32_t) g->node_id;
	ncfg.listen_addr = g->listen_addr;
	ncfg.listen_port = g->listen_port;
	ncfg.cert_path = g->tls_cert_path;
	ncfg.key_path = g->tls_key_path;
	ncfg.ca_path = g->tls_ca_path;
	ncfg.peer_ca_path = g->peer_tls_ca_path;
	ncfg.fresh = srv->joiner_mode && rr_consensus_applied_index(srv->cluster.consensus) == 0;
	srv->fresh_sent = ncfg.fresh;
	ncfg.queue_bytes = g->peer_queue_bytes;
	ncfg.frame_bytes = (uint32_t) g->max_frame_bytes;
	ncfg.handshake_timeout_ms = (uint32_t) g->handshake_timeout_ms;
	ncfg.threads = g->node_connection_threads;
	ncfg.wake = net_wake;
	ncfg.ctx = srv;

	rr_net_client_hooks_t hooks = {0};

	rr_server_clients_hooks(srv, &hooks);
	ncfg.clients = &hooks;

	rr_status_t st = rr_srvhealth_init(srv);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot allocate the health report buffer, status %d", (int) st);
		return st;
	}

	st = rr_net_peers_start(&ncfg, &srv->net);

	if (st == RR_OK) {
		rr_net_peers_set_aux(srv->net, aux_frame, srv);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR(
		    "cannot start the peer network, status %d (listen_addr = %s, listen_port = %u, "
		    "tls_cert = %s)",
		    (int) st, g->listen_addr, (unsigned) g->listen_port, g->tls_cert_path);
	}

	return st;
}

rr_status_t rr_server_start_net(struct rr_server *srv)
{
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t count = rr_consensus_members(srv->cluster.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
	rr_status_t st = srv->cfg.global.listener ? rr_server_net_ensure(srv) : RR_OK;

	for (size_t i = 0; i < count && i < RR_CONSENSUS_MEMBERS_MAX && st == RR_OK; i++) {
		if (members[i].id == (int32_t) srv->cfg.global.node_id || members[i].port == 0) {
			continue;
		}

		rr_net_peer_t peer = {
		    .id = members[i].id, .host = members[i].host, .port = members[i].port};

		st = rr_server_net_ensure(srv);

		if (st == RR_OK) {
			st = rr_net_peers_add(srv->net, &peer);
		}
	}

	return st;
}
