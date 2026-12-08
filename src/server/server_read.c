/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/net/peers.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "server_state_internal.h"

/* An ask that got no answer goes out again after this long. */
#define READ_RESEND_US 50000ull

enum { READ_IDLE, READ_RUNNING, READ_CONFIRMED, READ_REFUSED };

static int32_t self_id(const rr_server_group_t *g)
{
	return (int32_t) g->srv->cfg.global.node_id;
}

/* Leader: note the newest token of a node. A full table drops it, and the node asks again. */
static void want(rr_server_group_t *g, int32_t node, uint64_t token)
{
	rr_srvread_peer_t *slot = NULL;

	for (size_t i = 0; i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		rr_srvread_peer_t *p = &g->rd_peers[i];

		if (p->node == node) {
			slot = p;
			break;
		}

		if (p->node == 0 && slot == NULL) {
			slot = p;
		}
	}

	if (slot != NULL) {
		slot->node = node;
		slot->want = token;
	}
}

static void answered(rr_server_group_t *g, uint64_t token, uint64_t index)
{
	/* A token of an earlier start of this node has another upper half. */
	if (token >> 32 != g->rd_token >> 32 || token > g->rd_token) {
		return;
	}

	g->rd_done = token > g->rd_done ? token : g->rd_done;
	g->rd_index = index > g->rd_index ? index : g->rd_index;
}

static void send_ask(rr_server_group_t *g)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) == RR_OK) {
		g->rd_sent_us = now;
	}

	if (rr_consensus_is_leader(g->consensus)) {
		want(g, self_id(g), g->rd_token);
		return;
	}

	int32_t leader = rr_consensus_leader_id(g->consensus);

	if (g->srv->net != NULL && leader > 0) {
		uint8_t body[RR_NET_READ_INDEX_BYTES];

		rr_put_le64(body, g->rd_token);

		rr_status_t st = rr_net_peers_send_aux(g->srv->net, g->id, leader, RR_NET_FRAME_READ_INDEX,
		                                       body, sizeof(body));

		if (st != RR_OK) {
			RR_LOG_DEBUG("a read index request was not queued, status %d (group = %u)", (int) st,
			             (unsigned) g->id);
		}
	}
}

rr_status_t rr_srvread_ask(rr_server_group_t *g, uint64_t *token)
{
	if (g->rd_token == 0) {
		uint32_t start = 0;
		rr_status_t st = rr_crypto_random(&start, sizeof(start));

		if (st != RR_OK) {
			return st;
		}

		g->rd_token = (uint64_t) start << 32;
	}

	/* The lower half never wraps into the upper one in the life of a process. */
	g->rd_token++;
	*token = g->rd_token;
	send_ask(g);
	return RR_OK;
}

bool rr_srvread_answered(const rr_server_group_t *g, uint64_t token)
{
	return g->rd_done >= token;
}

bool rr_srvread_current(const rr_server_group_t *g, uint64_t token)
{
	return g->rd_done >= token && rr_consensus_applied_index(g->consensus) >= g->rd_index;
}

static void confirmed(void *ctx, bool ok)
{
	rr_server_group_t *g = ctx;

	g->rd_state = ok ? READ_CONFIRMED : READ_REFUSED;
}

static void answer(rr_server_group_t *g, const rr_srvread_peer_t *p, uint64_t index)
{
	if (p->node == self_id(g)) {
		answered(g, p->asked, index);
		return;
	}

	uint8_t body[RR_NET_READ_INDEX_OK_BYTES];

	rr_put_le64(body, p->asked);
	rr_put_le64(body + 8, index);

	if (g->srv->net != NULL) {
		rr_status_t st = rr_net_peers_send_aux(g->srv->net, g->id, p->node,
		                                       RR_NET_FRAME_READ_INDEX_OK, body, sizeof(body));

		if (st != RR_OK) {
			RR_LOG_DEBUG("a read index answer was not queued, status %d (group = %u)", (int) st,
			             (unsigned) g->id);
		}
	}
}

/* Leader: answer the nodes of the confirmation that ended, then start one for the new tokens. */
static void serve(rr_server_group_t *g)
{
	if (g->rd_state == READ_RUNNING) {
		return;
	}

	bool ok = g->rd_state == READ_CONFIRMED;
	uint64_t index = rr_consensus_applied_index(g->consensus);
	bool more = false;

	g->rd_state = READ_IDLE;

	for (size_t i = 0; i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		rr_srvread_peer_t *p = &g->rd_peers[i];

		if (p->node == 0) {
			continue;
		}

		if (ok && p->asked != 0) {
			answer(g, p, index);
		}

		if (p->asked == p->want || !rr_consensus_is_leader(g->consensus)) {
			memset(p, 0, sizeof(*p));
		} else {
			p->asked = 0;
			more = true;
		}
	}

	if (!more) {
		return;
	}

	rr_status_t st = rr_consensus_read_confirm(g->consensus, confirmed, g);

	if (st != RR_OK) {
		RR_LOG_DEBUG("a read confirmation did not start, status %d (group = %u)", (int) st,
		             (unsigned) g->id);
		return;
	}

	g->rd_state = READ_RUNNING;

	for (size_t i = 0; i < RR_CONSENSUS_MEMBERS_MAX; i++) {
		g->rd_peers[i].asked = g->rd_peers[i].want;
	}
}

void rr_srvread_tick(rr_server_group_t *g, bool waiting)
{
	uint64_t now = 0;

	serve(g);

	if (waiting && g->rd_done < g->rd_token && rr_clock_monotonic_us(&now) == RR_OK &&
	    now >= g->rd_sent_us + READ_RESEND_US) {
		send_ask(g);
	}
}

void rr_srvread_on_frame(rr_server_group_t *g, int32_t from, uint8_t type, const uint8_t *body,
                         size_t len)
{
	if (type == RR_NET_FRAME_READ_INDEX && len == RR_NET_READ_INDEX_BYTES) {
		if (from > 0 && rr_consensus_is_leader(g->consensus)) {
			want(g, from, rr_get_le64(body));
		}

		return;
	}

	if (type == RR_NET_FRAME_READ_INDEX_OK && len == RR_NET_READ_INDEX_OK_BYTES) {
		answered(g, rr_get_le64(body), rr_get_le64(body + 8));
		return;
	}

	RR_LOG_WARN(
	    "a read index frame is dropped: bad length (type = %u, length = %zu, from node = %d)",
	    (unsigned) type, len, (int) from);
}
