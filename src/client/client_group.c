/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "client_list_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/platform/clock.h"

_Static_assert(RRC_ZONE_MAX == RR_NET_ZONE_MAX && RRC_TAGS_MAX == RR_NET_TAGS_MAX &&
                   RRC_TAG_MAX == RR_NET_TAG_MAX,
               "the public filter limits are the wire limits");

#define LIST_ATTEMPTS 5u
#define WAIT_POLL_MS 100u

static rrc_status_t read_group(rrc_conn_t *c, uint32_t index, rr_net_group_info_t *out)
{
	rr_net_group_list_t m = {c->next_id++, index};
	uint8_t body[RR_NET_GROUP_LIST_BYTES];
	uint8_t reply[RR_NET_GROUP_INFO_MAX];
	size_t rlen = 0;

	rr_net_group_list_encode(&m, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_GROUP_LIST, body, sizeof(body),
	                               RR_NET_FRAME_GROUP_INFO, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_group_info_decode(reply, rlen, out) != RR_OK || out->request_id != m.request_id ||
	    out->index != index) {
		return RRC_ERR_PROTOCOL;
	}

	return RRC_OK;
}

/* rrc_group_member reads the members through the public part. */
typedef struct group_row {
	rrc_group_t pub;
	const rrc_node_t *members;
} group_row_t;

_Static_assert(offsetof(group_row_t, pub) == 0, "a group row starts with its public part");

struct rrc_group_list {
	size_t count;
	group_row_t *items;
};

static const char EMPTY[] = "";

static group_row_t *group_at(const rrci_block_t *b, size_t i)
{
	return (group_row_t *) (void *) (b->base + rrci_list_items_offset(sizeof(rrc_group_list_t))) +
	       i;
}

/* The tail of a group: name, zone, tag slots and tags, member rows, member hosts. */
static rrc_status_t put_group(const rr_net_group_info_t *r, rrci_block_t *b, size_t i)
{
	size_t off = 0;
	rrc_status_t rc = r->name[0] == '\0' ? RRC_ERR_PROTOCOL : RRC_OK;

	if (rc == RRC_OK) {
		rc = rrci_list_put_str(b, r->name, RRC_TOPIC_NAME_MAX);
	}

	if (rc == RRC_OK) {
		rc = rrci_list_put_str(b, r->zone, RRC_ZONE_MAX);
	}

	if (rc == RRC_OK && r->tag_count > 0) {
		rc = rrci_list_put(b, r->tag_count * sizeof(const char *), &off);
	}

	for (size_t k = 0; rc == RRC_OK && k < r->tag_count; k++) {
		rc = rrci_list_put_str(b, r->tags[k], RRC_TAG_MAX);
	}

	if (rc == RRC_OK && r->member_count > 0) {
		rc = rrci_list_put(b, r->member_count * sizeof(rrc_node_t), &off);
	}

	for (size_t k = 0; rc == RRC_OK && k < r->member_count; k++) {
		rrci_node_copy(&r->members[k], (rrc_node_t *) (void *) (b->base + off) + k);
		rc = rrci_list_put_str(b, r->members[k].host, RRC_NODE_HOST_MAX);
	}

	if (rc != RRC_OK) {
		return rc;
	}

	rrc_group_t *g = &group_at(b, i)->pub;

	g->is_cluster = (r->flags & RR_NET_GROUP_CLUSTER) != 0;
	g->is_default = (r->flags & RR_NET_GROUP_DEFAULT) != 0;
	g->degraded = (r->flags & RR_NET_GROUP_DEGRADED) != 0;
	g->hosted = (r->flags & RR_NET_GROUP_HOSTED) != 0;
	g->transferring = (r->flags & RR_NET_GROUP_TRANSFER) != 0;
	g->leader_id = r->leader;
	g->topic_count = r->topic_count;
	g->txlog_bytes = r->txlog_bytes;
	g->tag_count = r->tag_count;
	g->member_count = r->member_count;
	return RRC_OK;
}

static void link_group(rrci_walk_t *w, group_row_t *row)
{
	rrc_group_t *g = &row->pub;

	g->name = rrci_walk_str(w);
	g->zone = rrci_walk_str(w);
	g->leader_host = EMPTY;

	if (g->tag_count > 0) {
		const char **tags = rrci_walk_take(w, g->tag_count * sizeof(const char *));

		for (size_t k = 0; k < g->tag_count; k++) {
			tags[k] = rrci_walk_str(w);
		}

		g->tags = tags;
	}

	if (g->member_count == 0) {
		return;
	}

	rrc_node_t *members = rrci_walk_take(w, g->member_count * sizeof(rrc_node_t));

	for (size_t k = 0; k < g->member_count; k++) {
		members[k].host = rrci_walk_str(w);

		if (g->leader_id != 0 && members[k].id == g->leader_id) {
			g->leader_port = members[k].port;
			g->leader_host = members[k].host;
		}
	}

	row->members = members;
}

static rrc_group_list_t *link_groups(unsigned char *base, size_t total)
{
	rrc_group_list_t *list = (rrc_group_list_t *) (void *) base;
	size_t items = rrci_list_items_offset(sizeof(*list));
	rrci_walk_t w = {base, items + total * sizeof(group_row_t)};

	list->count = total;
	list->items = (group_row_t *) (void *) (base + items);

	for (size_t i = 0; i < total; i++) {
		link_group(&w, &list->items[i]);
	}

	return list;
}

/* One pass. *stale is set when the count moved during the pass. */
static rrc_status_t list_pass(rrc_conn_t *c, rr_net_group_info_t *r, rrc_group_list_t **out,
                              int *stale)
{
	rrci_block_t b;
	rrc_status_t rc = read_group(c, 0, r);

	if (rc != RRC_OK) {
		return rc;
	}

	uint32_t total = r->count;

	if (total < 2 || total > RR_NET_MAX_GROUPS_MAX + 1u) {
		return RRC_ERR_PROTOCOL;
	}

	rc = rrci_list_begin(&b, sizeof(rrc_group_list_t), total, sizeof(group_row_t));
	*stale = 0;

	for (uint32_t i = 0; i < total && rc == RRC_OK; i++) {
		if (i > 0) {
			rc = read_group(c, i, r);
		}

		if (rc == RRC_OK && r->count != total) {
			*stale = 1;
			break;
		}

		if (rc == RRC_OK) {
			rc = put_group(r, &b, i);
		}
	}

	if (rc != RRC_OK || *stale) {
		rrci_list_drop(&b);
		return rc;
	}

	*out = link_groups(rrci_list_end(&b), total);
	return RRC_OK;
}

rrc_status_t rrc_group_list(rrc_conn_t *c, rrc_group_list_t **out)
{
	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_group_info_t *r = RR_NEW(RR_MEM_CLIENT, rr_net_group_info_t);

	if (r == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t rc = RRC_OK;
	int stale = 1;

	for (unsigned attempt = 0; attempt < LIST_ATTEMPTS && rc == RRC_OK && stale; attempt++) {
		rc = list_pass(c, r, out, &stale);
	}

	rr_free(r);

	if (rc == RRC_OK && stale) {
		c->server_error = RRC_SRV_BUSY;
		return RRC_ERR_SERVER;
	}

	return rc;
}

size_t rrc_group_list_count(const rrc_group_list_t *list)
{
	return list != NULL ? list->count : 0;
}

const rrc_group_t *rrc_group_list_at(const rrc_group_list_t *list, size_t i)
{
	return list != NULL && i < list->count ? &list->items[i].pub : NULL;
}

const rrc_node_t *rrc_group_member(const rrc_group_t *group, size_t i)
{
	if (group == NULL || i >= group->member_count) {
		return NULL;
	}

	return &((const group_row_t *) (const void *) group)->members[i];
}

void rrc_group_list_free(rrc_group_list_t *list)
{
	rr_free(list);
}

/* The index of the named group, or RRC_ERR_SERVER with RRC_SRV_NOT_FOUND. */
static rrc_status_t find_group(rrc_conn_t *c, const char *name, rr_net_group_info_t *r,
                               uint32_t *index)
{
	rrc_status_t rc = read_group(c, 0, r);

	for (uint32_t i = 0; rc == RRC_OK && i < r->count; i++) {
		if (i > 0) {
			rc = read_group(c, i, r);
		}

		if (rc == RRC_OK && strcmp(r->name, name) == 0) {
			*index = i;
			return RRC_OK;
		}
	}

	if (rc == RRC_OK) {
		c->server_error = RRC_SRV_NOT_FOUND;
		rc = RRC_ERR_SERVER;
	}

	return rc;
}

/* The target leads, or no transfer runs and a leader is known. */
static bool transfer_over(const rr_net_group_info_t *r, int32_t node_id)
{
	return r->leader == node_id || (r->leader != 0 && (r->flags & RR_NET_GROUP_TRANSFER) == 0);
}

static rrc_status_t wait_leader(rrc_conn_t *c, const char *group, int32_t node_id,
                                uint32_t timeout_ms, rr_net_group_info_t *r, int32_t *leader_id)
{
	uint64_t start = 0;
	uint64_t now = 0;
	uint32_t index = 0;
	rrc_status_t rc = find_group(c, group, r, &index);

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	while (rc == RRC_OK) {
		*leader_id = r->leader;

		if (transfer_over(r, node_id)) {
			return RRC_OK;
		}

		if (rr_clock_monotonic_us(&now) != RR_OK) {
			return RRC_ERR_IO;
		}

		if (now - start >= (uint64_t) timeout_ms * 1000ull) {
			return RRC_ERR_TIMEOUT;
		}

		rr_clock_sleep_ms(WAIT_POLL_MS);
		rc = read_group(c, index, r);

		if (rc == RRC_OK && strcmp(r->name, group) != 0) {
			rc = find_group(c, group, r, &index);
		}
	}

	return rc;
}

rrc_status_t rrc_group_wait_leader(rrc_conn_t *c, const char *group, int32_t node_id,
                                   uint32_t timeout_ms, int32_t *leader_id)
{
	if (c == NULL || group == NULL || group[0] == '\0' || node_id <= 0 || leader_id == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_group_info_t *r = RR_NEW(RR_MEM_CLIENT, rr_net_group_info_t);

	if (r == NULL) {
		return RRC_ERR_NOMEM;
	}

	*leader_id = 0;

	rrc_status_t rc = wait_leader(c, group, node_id, timeout_ms, r, leader_id);

	rr_free(r);
	return rc;
}
