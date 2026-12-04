#include "ratchet/core/log.h"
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
	if (group_id == RR_SERVER_GROUP_ID) {
		return &srv->data;
	}

	if (group_id == RR_SERVER_CLUSTER_GROUP_ID) {
		return &srv->cluster;
	}

	RR_LOG_WARN("a frame of an unknown group is dropped (group = %u, from node = %d)",
	            (unsigned) group_id, (int) from);
	return NULL;
}

static rr_status_t net_recv(void *ctx, uint32_t group_id, int32_t from,
                            const rr_consensus_msg_t *msg)
{
	struct rr_server *srv = ctx;
	rr_server_group_t *g = group_of(srv, group_id, from);

	if (g == NULL) {
		return RR_OK;
	}

#ifdef RR_TEST_HOOKS
	if (atomic_load(&srv->test_cut) == group_id + 1u) {
		return RR_OK;
	}
#endif

	rr_srvheard_note(srv, from);
	return rr_consensus_recv(g->consensus, from, msg);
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
		rr_consensus_leader_alive(srv->data.consensus, ids[i]);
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
	rr_server_group_t *g = group_of(srv, group_id, from);

	if (g == NULL) {
		return RR_OK;
	}

	if (g != &srv->data) {
		RR_LOG_WARN(
		    "an auxiliary frame of the cluster group is dropped (type = %u, from node = %d)",
		    (unsigned) type, (int) from);

		return RR_OK;
	}

	if (type == RR_NET_FRAME_CURSOR_UPDATE) {
		return rr_srvcur_on_frame(ctx, from, type, body, len);
	}

	if (type == RR_NET_FRAME_EXT_LOADED) {
		return rr_srvextl_on_frame(ctx, from, type, body, len);
	}

	if (type == RR_NET_FRAME_NODE_HEALTH) {
		return rr_srvhealth_on_frame(ctx, from, type, body, len);
	}

	return rr_srvlease_on_frame(ctx, from, type, body, len);
}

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
	ncfg.fresh = srv->joiner_mode && rr_consensus_applied_index(srv->data.consensus) == 0;
	srv->fresh_sent = ncfg.fresh;
	ncfg.queue_bytes = g->peer_queue_bytes;
	ncfg.frame_bytes = (uint32_t) g->max_frame_bytes;
	ncfg.wake = net_wake;
	ncfg.ctx = srv;

	rr_net_client_hooks_t hooks = {0};

	rr_server_clients_hooks(srv, &hooks);
	ncfg.clients = &hooks;

	rr_status_t st = rr_net_peers_start(&ncfg, &srv->net);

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
	size_t count = rr_consensus_members(srv->data.consensus, members, RR_CONSENSUS_MEMBERS_MAX);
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
