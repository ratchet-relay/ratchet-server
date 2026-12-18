/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>

#include <stdio.h>
#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/txn/apply.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_state_internal.h"

/* A Raft thread that has not ticked for this long is stuck. */
#define TICK_STALE_US (5ull * 1000000ull)

/* Raft thread. Called at the start of each server tick. */
void rr_srvhealth_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) == RR_OK) {
		atomic_store_explicit(&srv->tick_us, now, memory_order_release);
	}
}

/* Any thread. True when the Raft thread ticked before and has not ticked for TICK_STALE_US. */
bool rr_srvhealth_stale(const struct rr_server *srv)
{
	uint64_t last = atomic_load_explicit(&srv->tick_us, memory_order_acquire);
	uint64_t now = 0;

	return last != 0 && rr_clock_monotonic_us(&now) == RR_OK && now > last &&
	       now - last > TICK_STALE_US;
}

/* The health of this node. */
uint8_t rr_srvhealth_local(const struct rr_server *srv, uint32_t *reasons)
{
	int ext = rr_server_ext_health(srv);

	*reasons = srv->haffected_count != 0 ? RR_NET_HEALTH_GROUP_NOT_OPEN : 0u;

	if (srv->cluster.held_out) {
		*reasons |= RR_NET_HEALTH_CLUSTER_HELD_OUT;
	}

	if (ext != RR_APPLY_EXT_OK) {
		*reasons |= RR_NET_HEALTH_EXT_MISSING;
	}

	if (ext == RR_APPLY_EXT_STOPPED) {
		*reasons |= RR_NET_HEALTH_APPLY_STOPPED;
	}

	bool full = srv->cluster.log_full;

	for (const rr_server_group_t *g = srv->groups; g != NULL && !full; g = g->next) {
		full = g->log_full;
	}

	if (full) {
		*reasons |= RR_NET_HEALTH_LOG_FULL;
	}

	bool stalled = false;

	for (const rr_server_group_t *g = srv->groups; g != NULL && !stalled; g = g->next) {
		stalled = g->seg_full;
	}

	if (stalled) {
		*reasons |= RR_NET_HEALTH_SEGMENT_STALLED;
	}

	if (rr_srvidx_stalled(srv)) {
		*reasons |= RR_NET_HEALTH_INDEX_STALLED;
	}

	/* A full log or segment resumes by itself once space is freed; other voters lead its group. */
	if ((*reasons & ~(uint32_t) (RR_NET_HEALTH_GROUP_NOT_OPEN | RR_NET_HEALTH_LOG_FULL |
	                             RR_NET_HEALTH_INDEX_STALLED | RR_NET_HEALTH_SEGMENT_STALLED)) !=
	    0) {
		return RR_NET_HEALTH_STATE_UNHEALTHY;
	}

	return *reasons != 0 ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK;
}

/* Raft thread. The principal needs monitor or admin on "*", unless there is no ACL table to ask. */
void rr_srvhealth_handle(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = 0;

	if (rr_net_health_decode(req->body, req->len, &request_id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!srv->cluster.held_out &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR) &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a health request: it needs monitor or admin");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else {
		rr_net_health_ok_t ok = {request_id, 0, 0};

		ok.state = rr_srvhealth_local(srv, &ok.reasons);
		rr_net_health_ok_encode(&ok, req->reply->body);
		req->reply->type = RR_NET_FRAME_HEALTH_OK;
		req->reply->len = RR_NET_HEALTH_OK_BYTES;
	}

	rr_srvcl_complete(srv, req);
}

static size_t find(const struct rr_server *srv, int32_t id)
{
	size_t i = 0;

	while (i < srv->hnode_count && srv->hnodes[i].id != id) {
		i++;
	}

	return i;
}

_Static_assert(RR_META_GROUPS_MAX <= RR_NET_MAX_GROUPS_MAX, "every data group fits a report");

rr_status_t rr_srvhealth_init(struct rr_server *srv)
{
	if (srv->hbody != NULL) {
		return RR_OK;
	}

	srv->hbody = rr_alloc(RR_MEM_NET, RR_NET_NODE_HEALTH_MAX);
	srv->hbody_len = 0;
	return srv->hbody == NULL ? RR_ERR_NOMEM : RR_OK;
}

void rr_srvhealth_destroy(struct rr_server *srv)
{
	for (size_t i = 0; i < srv->hnode_count; i++) {
		rr_free(srv->hnodes[i].place);
		rr_free(srv->hnodes[i].affected);
		srv->hnodes[i].place = NULL;
		srv->hnodes[i].affected = NULL;
	}

	srv->hnode_count = 0;
	rr_free(srv->hbody);
	srv->hbody = NULL;
	srv->hbody_len = 0;
}

static bool is_member(const rr_consensus_member_t *members, size_t count, int32_t id)
{
	for (size_t i = 0; i < count; i++) {
		if (members[i].id == id) {
			return true;
		}
	}

	return false;
}

/* Free the report of every node that is no longer a member. */
static void prune(struct rr_server *srv, const rr_consensus_member_t *members, size_t count)
{
	rr_mutex_lock(&srv->extl_mu);

	size_t i = 0;

	while (i < srv->hnode_count) {
		if (is_member(members, count, srv->hnodes[i].id)) {
			i++;
			continue;
		}

		RR_LOG_DEBUG("health report of node %d dropped: it left the member list",
		             (int) srv->hnodes[i].id);
		rr_free(srv->hnodes[i].place);
		rr_free(srv->hnodes[i].affected);
		srv->hnode_count--;
		srv->hnodes[i] = srv->hnodes[srv->hnode_count];
		memset(&srv->hnodes[srv->hnode_count], 0, sizeof(srv->hnodes[0]));
	}

	rr_mutex_unlock(&srv->extl_mu);
}

/* The data groups that list this node and are closed or held out here, in ascending id order. */
static void find_affected(struct rr_server *srv)
{
	const rr_apply_t *cl = srv->cluster.replay.apply;
	uint16_t was = srv->haffected_count;
	uint16_t n = 0;

	/* Before it, a joiner's member list is its join-time list, so a row can name it wrongly. */
	size_t rows = rr_srvfounding_applied(srv) ? rr_apply_group_count(cl) : 0;

	for (size_t i = 0; i < rows && n < RR_META_GROUPS_MAX; i++) {
		uint32_t id = rr_apply_group_at(cl, i)->id;
		const rr_server_group_t *g = rr_server_group_find_data_const(srv, id);

		if ((g != NULL && !g->held_out) || !rr_srvmember_listed(srv, id, srv->cfg.global.node_id)) {
			continue;
		}

		uint16_t j = n;

		while (j > 0 && srv->haffected[j - 1] > id) {
			srv->haffected[j] = srv->haffected[j - 1];
			j--;
		}

		srv->haffected[j] = id;
		n++;
	}

	srv->haffected_count = n;

	if (n != 0 && was == 0) {
		RR_LOG_WARN("%u data groups that list this node are not open on it, the first is group %u: "
		            "the node reports degraded",
		            (unsigned) n, (unsigned) srv->haffected[0]);
	} else if (n == 0 && was != 0) {
		RR_LOG_INFO("every data group that lists this node is open on it again");
	}
}

/* The data groups open here, and the ones this node leads: srv->groups is in id order. */
static void fill_groups(struct rr_server *srv, rr_net_node_health_t *m, rr_net_node_led_t *led)
{
	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		RR_ASSERT(m->hosted < RR_NET_MAX_GROUPS_MAX);
		m->hosted++;

		if (g->consensus == NULL || !rr_consensus_is_leader(g->consensus)) {
			continue;
		}

		led[m->led_count].term = rr_consensus_term(g->consensus);
		led[m->led_count].group_id = g->id;
		m->led_count++;
	}
}

static void fill_report(struct rr_server *srv, rr_net_node_health_t *m, rr_net_node_led_t *led)
{
	const rr_global_config_t *cfg = &srv->cfg.global;

	memset(m, 0, sizeof(*m));
	m->state = rr_srvhealth_local(srv, &m->reasons);
	m->affected_count = srv->haffected_count;
	memcpy(m->affected, srv->haffected, (size_t) srv->haffected_count * sizeof(m->affected[0]));
	fill_groups(srv, m, led);
	snprintf(m->zone, sizeof(m->zone), "%s", cfg->zone);
	m->tag_count = (uint8_t) cfg->tag_count;

	for (uint32_t i = 0; i < cfg->tag_count; i++) {
		snprintf(m->tags[i], sizeof(m->tags[i]), "%s", cfg->tags[i]);
	}
}

void rr_srvhealth_report_tick(struct rr_server *srv)
{
	uint64_t now = 0;

	find_affected(srv);

	if (srv->net == NULL || srv->hbody == NULL || rr_srvclock_us(&now) != RR_OK) {
		return;
	}

	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t total =
	    rr_server_group_members(srv, RR_GROUP_CLUSTER_ID, members, RR_CONSENSUS_MEMBERS_MAX);

	total = total < RR_CONSENSUS_MEMBERS_MAX ? total : RR_CONSENSUS_MEMBERS_MAX;
	prune(srv, members, total);

	rr_net_node_health_t report;
	rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t body_len = 0;
	uint64_t period = srv->hperiod_us != 0 ? srv->hperiod_us : RR_SRVHEALTH_SEND_US;
	bool due = srv->hsent_us == 0 || now - srv->hsent_us >= period;

	fill_report(srv, &report, led);

	if (rr_net_node_health_encode(&report, led, body, &body_len) != RR_OK) {
		if (due) {
			RR_LOG_ERROR("cannot encode the health report of this node (zone = %s)", report.zone);
			srv->hsent_us = now;
		}

		return;
	}

	if (!due && body_len == srv->hbody_len && memcmp(body, srv->hbody, body_len) == 0) {
		return;
	}

	for (size_t i = 0; i < total; i++) {
		if (members[i].id == (int32_t) srv->cfg.global.node_id) {
			continue;
		}

		rr_status_t st = rr_net_peers_send_aux(srv->net, RR_GROUP_CLUSTER_ID, members[i].id,
		                                       RR_NET_FRAME_NODE_HEALTH, body, body_len);

		if (st != RR_OK) {
			RR_LOG_DEBUG("cannot queue the health state for node %d, status %d",
			             (int) members[i].id, (int) st);
		}
	}

	memcpy(srv->hbody, body, body_len);
	srv->hbody_len = body_len;
	srv->hsent_us = now;
}

/* Under extl_mu. Make room for count led groups; the old report stays when it cannot. */
static bool place_fit(rr_health_peer_t *p, uint16_t count)
{
	if (p->place != NULL && p->place->led_cap >= count) {
		return true;
	}

	size_t size = sizeof(rr_health_place_t) + (size_t) count * sizeof(rr_net_node_led_t);
	rr_health_place_t *grown = rr_realloc(RR_MEM_NET, p->place, size);

	if (grown == NULL) {
		return false;
	}

	if (p->place == NULL) {
		memset(grown, 0, sizeof(*grown));
	}

	grown->led_cap = count;
	p->place = grown;
	return true;
}

/* Under extl_mu. Make room for count affected groups; the old report stays when it cannot. */
static bool affected_fit(rr_health_peer_t *p, uint16_t count)
{
	if (p->affected_cap >= count) {
		return true;
	}

	uint32_t *grown = rr_realloc(RR_MEM_NET, p->affected, (size_t) count * sizeof(p->affected[0]));

	if (grown == NULL) {
		return false;
	}

	p->affected = grown;
	p->affected_cap = count;
	return true;
}

/* Under extl_mu. The slot of a peer, a new one when there is room, or NULL. */
static rr_health_peer_t *slot_of(struct rr_server *srv, int32_t from)
{
	size_t i = find(srv, from);

	if (i < srv->hnode_count) {
		return &srv->hnodes[i];
	}

	if (srv->hnode_count == RR_CONSENSUS_MEMBERS_MAX) {
		return NULL;
	}

	rr_health_peer_t *p = &srv->hnodes[srv->hnode_count];

	memset(p, 0, sizeof(*p));
	p->id = from;
	return p;
}

/* Log a bad frame from a node once until its next good report; a node with no report each time. */
static void note_bad(struct rr_server *srv, int32_t from, uint32_t group_id, size_t len)
{
	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, from);
	bool quiet = i < srv->hnode_count && srv->hnodes[i].bad_warned;

	if (i < srv->hnode_count) {
		srv->hnodes[i].bad_warned = true;
	}

	rr_mutex_unlock(&srv->extl_mu);

	if (!quiet) {
		RR_LOG_WARN("health frame of node %d dropped: it breaks the NODE_HEALTH rules (group = %u, "
		            "length = %zu); the link stays up",
		            (int) from, (unsigned) group_id, len);
	}
}

rr_status_t rr_srvhealth_on_frame(struct rr_server *srv, uint32_t group_id, int32_t from,
                                  const uint8_t *body, size_t len)
{
	rr_net_node_health_t report;
	rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	uint64_t now = 0;

	if (group_id != RR_GROUP_CLUSTER_ID ||
	    rr_net_node_health_decode(body, len, &report, led) != RR_OK) {
		note_bad(srv, from, group_id, len);
		return RR_OK;
	}

	if (rr_srvclock_us(&now) != RR_OK) {
		return RR_OK;
	}

	rr_mutex_lock(&srv->extl_mu);

	rr_health_peer_t *p = slot_of(srv, from);

	if (p == NULL) {
		RR_LOG_WARN("health report of node %d dropped: %u peer reports are kept already",
		            (int) from, (unsigned) RR_CONSENSUS_MEMBERS_MAX);
	} else if (!place_fit(p, report.led_count) || !affected_fit(p, report.affected_count)) {
		if (!p->nomem_warned) {
			RR_LOG_WARN("health report of node %d dropped: out of memory, the last one stays",
			            (int) from);
		}

		p->nomem_warned = true;
	} else {
		rr_health_place_t *pl = p->place;

		if (p == &srv->hnodes[srv->hnode_count]) {
			srv->hnode_count++;
		}

		p->us = now;
		p->state = report.state;
		p->reasons = report.reasons;
		p->nomem_warned = false;
		p->bad_warned = false;
		pl->hosted = report.hosted;
		pl->led_count = report.led_count;
		pl->tag_count = report.tag_count;
		memcpy(pl->zone, report.zone, sizeof(pl->zone));
		memcpy(pl->tags, report.tags, sizeof(pl->tags));
		memcpy(pl->led, led, (size_t) report.led_count * sizeof(led[0]));
		p->affected_count = report.affected_count;

		if (report.affected_count != 0) {
			memcpy(p->affected, report.affected,
			       (size_t) report.affected_count * sizeof(report.affected[0]));
		}
	}

	rr_mutex_unlock(&srv->extl_mu);
	return RR_OK;
}

static bool listed(const uint32_t *ids, uint16_t count, uint32_t id)
{
	for (uint16_t i = 0; i < count; i++) {
		if (ids[i] == id) {
			return true;
		}
	}

	return false;
}

bool rr_srvhealth_group_not_open(struct rr_server *srv, int32_t node, uint32_t group_id)
{
	uint64_t now = 0;
	bool found = false;

	if (node == (int32_t) srv->cfg.global.node_id) {
		return listed(srv->haffected, srv->haffected_count, group_id);
	}

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->hnode_count && rr_srvclock_us(&now) == RR_OK &&
	    now - srv->hnodes[i].us <= RR_SRVHEALTH_STALE_US) {
		found = listed(srv->hnodes[i].affected, srv->hnodes[i].affected_count, group_id);
	}

	rr_mutex_unlock(&srv->extl_mu);
	return found;
}

/* The report of a peer: 1 and the values when there is one, with its age in ms, else 0. */
static int peer_report(struct rr_server *srv, int32_t node, uint8_t *state, uint32_t *reasons,
                       uint64_t *age_us)
{
	uint64_t now = 0;
	int found = 0;

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->hnode_count && rr_srvclock_us(&now) == RR_OK && now >= srv->hnodes[i].us) {
		*state = srv->hnodes[i].state;
		*reasons = srv->hnodes[i].reasons;
		*age_us = now - srv->hnodes[i].us;
		found = 1;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return found;
}

int rr_server_node_health(rr_server_t *srv, int32_t node, uint8_t *state, uint32_t *reasons)
{
	uint64_t now = 0;
	int known = 0;

	if (node == (int32_t) srv->cfg.global.node_id) {
		*state = rr_srvhealth_local(srv, reasons);
		return 1;
	}

	rr_mutex_lock(&srv->extl_mu);

	size_t i = find(srv, node);

	if (i < srv->hnode_count && rr_srvclock_us(&now) == RR_OK &&
	    now - srv->hnodes[i].us <= RR_SRVHEALTH_STALE_US) {
		*state = srv->hnodes[i].state;
		*reasons = srv->hnodes[i].reasons;
		known = 1;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return known;
}

_Static_assert(RR_NET_NODES_MAX == RR_CONSENSUS_MEMBERS_MAX, "the wire limit is the member limit");
void rr_srvhealth_fill_row(struct rr_server *srv, const rr_consensus_member_t *m, int32_t leader,
                           rr_net_node_row_t *r)
{
	uint64_t age_us = 0;

	r->id = m->id;
	r->port = m->port;
	r->age_ms = RR_NET_NODE_AGE_NONE;
	r->state = RR_NET_NODE_STATE_UNKNOWN;
	snprintf(r->host, sizeof(r->host), "%s", m->host);
	r->flags = (uint8_t) ((m->voting ? RR_NET_NODE_VOTING : 0u) |
	                      (m->id == leader ? RR_NET_NODE_LEADER : 0u) |
	                      (m->read_only ? RR_NET_NODE_READ_ONLY : 0u));

	if (m->id == (int32_t) srv->cfg.global.node_id) {
		r->flags |= RR_NET_NODE_SELF;
		r->state = rr_srvhealth_local(srv, &r->reasons);
		r->age_ms = 0;
	} else if (peer_report(srv, m->id, &r->state, &r->reasons, &age_us) != 0) {
		r->age_ms = age_us / 1000u > 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t) (age_us / 1000u);

		if (age_us > RR_SRVHEALTH_STALE_US) {
			r->state = RR_NET_NODE_STATE_UNKNOWN;
			r->reasons = 0;
		}
	}
}

/* Raft thread. Any node answers from its own table. Needs monitor or admin on "*". */
void rr_srvhealth_node_list(struct rr_server *srv, client_req_t *req)
{
	uint32_t request_id = 0;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	rr_net_node_list_ok_t *ok = NULL;
	uint8_t *buf = NULL;

	if (rr_net_node_list_decode(req->body, req->len, &request_id) != RR_OK) {
		rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len),
		                   RR_NET_ERR_BAD_REQUEST);
	} else if (!rr_server_authorize(srv, req->principal, "*", RR_ACL_MONITOR) &&
	           !rr_server_authorize(srv, req->principal, "*", RR_ACL_ADMIN)) {
		RR_LOG_WARN("a client was denied a node list: it needs monitor or admin");
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_DENIED);
	} else if ((ok = RR_NEW(RR_MEM_NET, rr_net_node_list_ok_t)) == NULL ||
	           (buf = rr_alloc(RR_MEM_NET, RR_NET_NODE_LIST_OK_MAX)) == NULL) {
		rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_BUSY);
	} else {
		size_t total =
		    rr_server_group_members(srv, RR_GROUP_CLUSTER_ID, members, RR_CONSENSUS_MEMBERS_MAX);
		int32_t leader = rr_consensus_leader_id(srv->cluster.consensus);
		size_t len = 0;

		ok->request_id = request_id;
		rr_server_settings_get(srv, &ok->settings);
		ok->count =
		    (uint32_t) (total < RR_CONSENSUS_MEMBERS_MAX ? total : RR_CONSENSUS_MEMBERS_MAX);

		for (uint32_t i = 0; i < ok->count; i++) {
			rr_srvhealth_fill_row(srv, &members[i], leader, &ok->rows[i]);

			if ((ok->rows[i].flags & RR_NET_NODE_SELF) != 0 && rr_srvfounding_applied(srv)) {
				ok->rows[i].flags |= RR_NET_NODE_FOUNDED;
			}
		}

		if (rr_net_node_list_ok_encode(ok, buf, &len) == RR_OK) {
			req->reply->type = RR_NET_FRAME_NODE_LIST_OK;
			req->reply->len = len;
			req->reply->big = buf;
			buf = NULL;
		} else {
			rr_srvcl_set_error(req->reply, request_id, RR_NET_ERR_INTERNAL);
		}
	}

	rr_free(buf);
	rr_free(ok);
	rr_srvcl_complete(srv, req);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_health_period(rr_server_t *srv, uint64_t us)
{
	srv->hperiod_us = us;
}

rr_status_t rr_server_test_peer_report(rr_server_t *srv, int32_t node, rr_server_test_report_t *out)
{
	rr_status_t st = RR_ERR_NOT_FOUND;
	uint64_t now = 0;

	memset(out, 0, sizeof(*out));

	if (rr_srvclock_us(&now) != RR_OK) {
		return RR_ERR_IO;
	}

	rr_mutex_lock(&srv->extl_mu);
	out->stored = srv->hnode_count;

	size_t i = find(srv, node);

	if (i < srv->hnode_count && srv->hnodes[i].place != NULL) {
		const rr_health_peer_t *p = &srv->hnodes[i];
		const rr_health_place_t *pl = p->place;

		out->age_us = now >= p->us ? now - p->us : 0;
		out->led_cap = pl->led_cap;
		out->health.state = p->state;
		out->health.reasons = p->reasons;
		out->health.hosted = pl->hosted;
		out->health.led_count = pl->led_count;
		out->health.tag_count = pl->tag_count;
		memcpy(out->health.zone, pl->zone, sizeof(pl->zone));
		memcpy(out->health.tags, pl->tags, sizeof(pl->tags));
		memcpy(out->led, pl->led, (size_t) pl->led_count * sizeof(pl->led[0]));
		out->health.affected_count = p->affected_count;

		if (p->affected_count != 0) {
			memcpy(out->health.affected, p->affected,
			       (size_t) p->affected_count * sizeof(p->affected[0]));
		}

		st = RR_OK;
	}

	rr_mutex_unlock(&srv->extl_mu);
	return st;
}
#endif
