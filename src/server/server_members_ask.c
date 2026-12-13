/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/log.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/net/peer_members_frame.h"
#include "ratchet/net/peers.h"
#include "ratchet/net/protocol.h"
#include "server_clock_internal.h"
#include "server_state_internal.h"

/* The applied cluster members with an address, but skip. */
static size_t listed(const struct rr_server *srv, int32_t skip, rr_consensus_member_t *out)
{
	rr_consensus_member_t all[RR_CONSENSUS_MEMBERS_MAX];
	size_t total = rr_consensus_members(srv->cluster.consensus, all, RR_CONSENSUS_MEMBERS_MAX);
	size_t n = 0;

	for (size_t i = 0; i < total && i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		if (all[i].id != skip && all[i].port != 0) {
			out[n++] = all[i];
		}
	}

	return n;
}

static uint8_t flags_of(const rr_consensus_member_t *m)
{
	if (m->voting) {
		return RR_NET_MEMBERS_VOTER;
	}

	return m->read_only ? RR_NET_MEMBERS_READ_ONLY : 0;
}

static rr_status_t answer(struct rr_server *srv, int32_t from, const uint8_t *body, size_t len)
{
	rr_consensus_member_t list[RR_CONSENSUS_MEMBERS_MAX];
	rr_net_members_t m;
	uint8_t out[RR_NET_MEMBERS_BODY_MAX];
	size_t out_len = 0;

	if (rr_net_members_ask_decode(body, len, &m.token) != RR_OK) {
		RR_LOG_WARN("a broken MEMBERS_ASK from node %d is refused (%zu bytes)", (int) from, len);
		return RR_ERR_INVALID;
	}

	size_t n = listed(srv, -1, list);

	if (n == 0) {
		return RR_OK;
	}

	m.applied = rr_consensus_applied_index(srv->cluster.consensus);
	m.count = (uint8_t) n;

	for (size_t i = 0; i < n; i++) {
		m.rows[i].id = list[i].id;
		m.rows[i].port = list[i].port;
		m.rows[i].flags = flags_of(&list[i]);
		memcpy(m.rows[i].host, list[i].host, sizeof(m.rows[i].host));
	}

	rr_status_t st = rr_net_members_encode(&m, out, &out_len);

	if (st == RR_OK) {
		st = rr_net_peers_send_aux(srv->net, RR_GROUP_CLUSTER_ID, from, RR_NET_FRAME_MEMBERS, out,
		                           out_len);
	}

	if (st != RR_OK) {
		RR_LOG_WARN("cannot answer node %d with the cluster member list, status %d", (int) from,
		            (int) st);
	}

	return RR_OK;
}

/* Link to and take in, without a vote, one listed member that the cluster group does not know. */
static rr_status_t take_in(struct rr_server *srv, int32_t from, const rr_net_members_row_t *r)
{
	rr_net_peer_t peer = {.id = r->id, .host = r->host, .port = r->port};
	rr_status_t st = rr_server_net_ensure(srv);

	if (st == RR_OK) {
		st = rr_net_peers_add(srv->net, &peer);
	}

	if (st == RR_OK) {
		st = rr_consensus_member_admit(srv->cluster.consensus, r->id);
	}

	if (st == RR_OK) {
		RR_LOG_INFO("the cluster group has no leader here and node %d lists node %d (%s:%u), "
		            "which this node did not know: it is linked and added without a vote",
		            (int) from, (int) r->id, r->host, (unsigned) r->port);
	} else {
		RR_LOG_WARN("cannot take in node %d (%s:%u), listed by node %d, status %d: the next ask "
		            "tries again",
		            (int) r->id, r->host, (unsigned) r->port, (int) from, (int) st);
	}

	return st;
}

static rr_status_t on_members(struct rr_server *srv, int32_t from, const uint8_t *body, size_t len)
{
	rr_net_members_t m;

	if (rr_net_members_decode(body, len, &m) != RR_OK) {
		RR_LOG_WARN("a broken MEMBERS from node %d is refused (%zu bytes)", (int) from, len);
		return RR_ERR_INVALID;
	}

	rr_consensus_t *c = srv->cluster.consensus;
	bool asked = srv->mask_token != 0 && m.token == srv->mask_token && from == srv->mask_to;

	if (!asked || m.applied <= rr_consensus_applied_index(c)) {
		RR_LOG_DEBUG(
		    "a cluster member list from node %d is not used (asked = %d, its index = %llu)",
		    (int) from, (int) asked, (unsigned long long) m.applied);
		return RR_OK;
	}

	srv->mask_token = 0;

	for (size_t i = 0; i < m.count; i++) {
		const rr_net_members_row_t *r = &m.rows[i];

		if (!rr_consensus_member_known(c, r->id) && take_in(srv, from, r) != RR_OK) {
			break;
		}
	}

	return RR_OK;
}

rr_status_t rr_srvmask_on_frame(struct rr_server *srv, uint32_t group_id, int32_t from,
                                uint8_t type, const uint8_t *body, size_t len)
{
	if (group_id != RR_GROUP_CLUSTER_ID) {
		RR_LOG_WARN("a member list frame of a data group from node %d is refused (group = %u)",
		            (int) from, (unsigned) group_id);
		return RR_ERR_INVALID;
	}

	return type == RR_NET_FRAME_MEMBERS_ASK ? answer(srv, from, body, len)
	                                        : on_members(srv, from, body, len);
}

static void send_ask(struct rr_server *srv, uint64_t now)
{
	rr_consensus_member_t list[RR_CONSENSUS_MEMBERS_MAX];
	size_t n = listed(srv, (int32_t) srv->cfg.global.node_id, list);
	uint64_t token = 0;

	srv->mask_sent_us = now;

	if (n == 0) {
		return;
	}

	rr_status_t st = rr_crypto_random(&token, sizeof(token));

	if (st != RR_OK) {
		RR_LOG_WARN("cannot make a token to ask for the cluster member list, status %d", (int) st);
		return;
	}

	const rr_consensus_member_t *to = &list[srv->mask_next % n];
	uint8_t body[RR_NET_MEMBERS_ASK_BYTES];

	srv->mask_next++;
	srv->mask_token = token | 1u;
	srv->mask_to = to->id;
	rr_net_members_ask_encode(srv->mask_token, body);

	st = rr_net_peers_send_aux(srv->net, RR_GROUP_CLUSTER_ID, to->id, RR_NET_FRAME_MEMBERS_ASK,
	                           body, sizeof(body));

	RR_LOG_DEBUG("the cluster group has no leader: node %d is asked for its member list, status %d",
	             (int) to->id, (int) st);
}

void rr_srvmask_tick(struct rr_server *srv)
{
	rr_consensus_t *c = srv->cluster.consensus;

	if (srv->net == NULL || srv->cluster.held_out || rr_consensus_leader_id(c) >= 0) {
		srv->mask_sent_us = 0;
		srv->mask_token = 0;
		return;
	}

	uint64_t now = 0;

	if (rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	if (srv->mask_sent_us == 0) {
		srv->mask_sent_us = now;
		return;
	}

	/* A guess: two drawn election timeouts, so that an election in progress usually ends first. */
	uint64_t wait_us = 2u * 1000u * rr_consensus_election_timer_ms(c);

	if (now - srv->mask_sent_us >= wait_us) {
		send_ask(srv, now);
	}
}
