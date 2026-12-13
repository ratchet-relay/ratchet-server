/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "consensus_internal.h"
#include "raft_private.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/config_payload.h"
#include "ratchet/format/txlog_entry.h"

static int peer_index(const rr_consensus_t *c, int32_t id)
{
	for (size_t i = 0; i < c->peer_count; i++) {
		if (c->peers[i] == id) {
			return (int) i;
		}
	}

	return -1;
}

rr_status_t rr_cons_peer_add(rr_consensus_t *c, int32_t id)
{
	if (peer_index(c, id) >= 0) {
		return RR_OK;
	}

	if (c->peer_count == RR_CONSENSUS_PEERS_MAX || c->peers == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_cons_inflight_add(c, c->peer_count);

	if (st != RR_OK) {
		return st;
	}

	c->peers[c->peer_count] = id;
	c->peer_count++;

	return RR_OK;
}

void rr_cons_peer_remove(rr_consensus_t *c, int32_t id)
{
	int at = peer_index(c, id);

	if (at < 0) {
		return;
	}

	rr_cons_inflight_drop(c, (size_t) at);
	rr_cons_snap_forget(c, id);
	memmove(&c->peers[at], &c->peers[at + 1],
	        (c->peer_count - (size_t) at - 1) * sizeof(*c->peers));
	c->peer_count--;
}

void rr_cons_member_event(rr_consensus_t *c, int added, const rr_consensus_member_t *m)
{
	if (c->ops.member_event != NULL) {
		c->ops.member_event(c->ops.ctx, added, m);
	}
}

static int member_index(const rr_consensus_t *c, int32_t id)
{
	for (size_t i = 0; i < c->member_count; i++) {
		if (c->members[i].id == id) {
			return (int) i;
		}
	}

	return -1;
}

rr_status_t rr_cons_members_init(rr_consensus_t *c, const rr_consensus_config_t *cfg)
{
	c->member_count = 0;

	if (cfg->member_count > 0) {
		if (cfg->member_count > RR_CONSENSUS_MEMBERS_MAX || cfg->members == NULL) {
			return RR_ERR_INVALID;
		}

		memcpy(c->members, cfg->members, cfg->member_count * sizeof(*c->members));
		c->member_count = cfg->member_count;

		return member_index(c, cfg->node_id) >= 0 ? RR_OK : RR_ERR_INVALID;
	}

	if (cfg->peer_count + 1 > RR_CONSENSUS_MEMBERS_MAX) {
		return RR_ERR_INVALID;
	}

	c->members[c->member_count].id = cfg->node_id;
	c->members[c->member_count++].voting = 1;

	for (size_t i = 0; i < cfg->peer_count; i++) {
		c->members[c->member_count].id = cfg->peers[i];
		c->members[c->member_count++].voting = 1;
	}

	return RR_OK;
}

rr_status_t rr_cons_members_apply(rr_consensus_t *c, const rr_config_change_t *ch)
{
	int at = member_index(c, ch->node_id);

	if (ch->op == RR_CONFIG_REMOVE) {
		if (ch->node_id == c->self_id) {
			return RR_ERR_DENIED;
		}

		if (at >= 0) {
			memmove(&c->members[at], &c->members[at + 1],
			        (c->member_count - (size_t) at - 1) * sizeof(*c->members));
			c->member_count--;
		}

		return RR_OK;
	}

	if (at < 0) {
		if (c->member_count == RR_CONSENSUS_MEMBERS_MAX) {
			return RR_ERR_NOMEM;
		}

		at = (int) c->member_count++;
		memset(&c->members[at], 0, sizeof(c->members[at]));
		c->members[at].id = ch->node_id;
	}

	if (ch->op == RR_CONFIG_ADD_NONVOTING) {
		c->members[at].port = ch->port;
		c->members[at].read_only = ch->read_only ? 1u : 0u;
		snprintf(c->members[at].host, sizeof(c->members[at].host), "%s", ch->host);
	} else {
		c->members[at].voting = 1;
		c->members[at].read_only = 0;
	}

	return RR_OK;
}

size_t rr_consensus_members(const rr_consensus_t *c, rr_consensus_member_t *out, size_t max)
{
	size_t n = c->member_count < max ? c->member_count : max;

	memcpy(out, c->members, n * sizeof(*out));

	return c->member_count;
}

rr_status_t rr_consensus_member_log_vote(rr_consensus_t *c, uint64_t from, uint64_t *next,
                                         int *vote)
{
	uint64_t last = (uint64_t) raft_get_current_idx(c->raft);

	*vote = -1;
	*next = from;

	for (uint64_t i = from; i <= last; i++) {
		raft_entry_t *e = rr_cons_get(c, i);
		rr_consensus_entry_t view;
		rr_config_change_t ch;

		if (e == NULL) {
			return RR_ERR_IO;
		}

		bool config = rr_cons_entry_view(e, i, &view) && view.kind == RR_TXLOG_CONFIG;
		rr_status_t st =
		    config ? rr_config_payload_decode(view.payload, view.payload_len, &ch) : RR_OK;

		raft_entry_release(e);

		if (st != RR_OK) {
			return st;
		}

		if (config && ch.node_id == c->self_id) {
			*vote = ch.op == RR_CONFIG_PROMOTE ? 1 : 0;
		}

		*next = i + 1;
	}

	return RR_OK;
}

bool rr_consensus_member_known(const rr_consensus_t *c, int32_t id)
{
	return raft_get_node(c->raft, (raft_node_id_t) id) != NULL;
}

rr_status_t rr_consensus_member_admit(rr_consensus_t *c, int32_t id)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	if (id < 0 || raft_get_num_nodes(c->raft) >= (int) RR_CONSENSUS_MEMBERS_MAX) {
		return RR_ERR_INVALID;
	}

	if (rr_consensus_member_known(c, id)) {
		return RR_ERR_EXISTS;
	}

	rr_status_t st = rr_cons_peer_add(c, id);

	if (st != RR_OK) {
		return st;
	}

	raft_node_t *n = raft_add_non_voting_node(c->raft, NULL, (raft_node_id_t) id, 0);

	if (n == NULL) {
		rr_cons_peer_remove(c, id);
		return RR_ERR_NOMEM;
	}

	raft_node_set_addition_committed(n, 1);

	return RR_OK;
}

int rr_consensus_member_caught_up(const rr_consensus_t *c, int32_t id)
{
	raft_node_t *n = raft_get_node(c->raft, (raft_node_id_t) id);

	return n != NULL && raft_is_leader(c->raft) && raft_node_has_sufficient_logs(n) != 0;
}

/* Append one membership entry. The library applies it to its node list at once. */
static rr_status_t propose_change(rr_consensus_t *c, const rr_config_change_t *ch)
{
	uint8_t buf[RR_CONFIG_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_status_t st = rr_config_payload_encode(ch, buf, &len);

	if (st != RR_OK) {
		return st;
	}

	int type = rr_cons_type_for_config(buf, len);
	raft_entry_t *ent = raft_entry_new(len);

	if (ent == NULL) {
		return RR_ERR_NOMEM;
	}

	ent->type = type;
	memcpy(ent->data, buf, len);

	raft_entry_resp_t resp;
	int e = raft_recv_entry(c->raft, ent, &resp);

	raft_entry_release(ent);

	if (e != 0) {
		c->failed = e == RAFT_ERR_SHUTDOWN || e == RAFT_ERR_NOMEM;

		return rr_cons_map_error(e);
	}

	return RR_OK;
}

static rr_status_t precheck(const rr_consensus_t *c, int32_t id, int want_member)
{
	if (c->failed) {
		return RR_ERR_IO;
	}

	if (!raft_is_leader(c->raft)) {
		return RR_ERR_DENIED;
	}

	int is_member = raft_get_node(c->raft, (raft_node_id_t) id) != NULL;

	if (is_member == want_member) {
		return RR_OK;
	}

	return want_member ? RR_ERR_NOT_FOUND : RR_ERR_EXISTS;
}

rr_status_t rr_consensus_member_add(rr_consensus_t *c, int32_t id, const char *host, uint16_t port,
                                    bool read_only, uint64_t follows)
{
	rr_config_change_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.op = RR_CONFIG_ADD_NONVOTING;
	ch.node_id = id;
	ch.follows = follows;
	ch.port = port;
	ch.read_only = read_only;

	if (host == NULL || strlen(host) > RR_NODE_HOST_MAX) {
		return RR_ERR_INVALID;
	}

	snprintf(ch.host, sizeof(ch.host), "%s", host);

	rr_status_t st = precheck(c, id, 0);

	if (st == RR_OK && c->peer_count == RR_CONSENSUS_PEERS_MAX) {
		st = RR_ERR_INVALID;
	}

	return st == RR_OK ? propose_change(c, &ch) : st;
}

rr_status_t rr_consensus_member_promote(rr_consensus_t *c, int32_t id, uint64_t follows)
{
	rr_config_change_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.op = RR_CONFIG_PROMOTE;
	ch.node_id = id;
	ch.follows = follows;

	rr_status_t st = precheck(c, id, 1);

	if (st != RR_OK) {
		return st;
	}

	raft_node_t *n = raft_get_node(c->raft, (raft_node_id_t) id);

	if (raft_node_is_voting(n)) {
		return RR_ERR_EXISTS;
	}

	if (raft_node_has_sufficient_logs(n) == 0) {
		RR_LOG_WARN("node %d cannot be promoted: it has not caught up", (int) id);

		return RR_ERR_INVALID;
	}

	return propose_change(c, &ch);
}

rr_status_t rr_consensus_member_remove(rr_consensus_t *c, int32_t id, uint64_t follows)
{
	rr_config_change_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.op = RR_CONFIG_REMOVE;
	ch.node_id = id;
	ch.follows = follows;

	if (id == c->self_id) {
		return RR_ERR_DENIED;
	}

	rr_status_t st = precheck(c, id, 1);

	return st == RR_OK ? propose_change(c, &ch) : st;
}
