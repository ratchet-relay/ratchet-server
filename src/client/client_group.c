/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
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

_Static_assert(sizeof(rrc_group_t) % _Alignof(rrc_node_t) == 0,
               "the member rows follow the groups in one block");

/* The groups, then the member rows of every group in group order. The block moves as it grows. */
typedef struct group_block {
	rrc_group_t *groups;
	size_t total;
	size_t rows;
	size_t row_cap;
} group_block_t;

static rrc_node_t *block_rows(const group_block_t *b)
{
	return (rrc_node_t *) (void *) (b->groups + b->total);
}

static rrc_status_t reserve_rows(group_block_t *b, size_t more)
{
	if (b->rows + more <= b->row_cap) {
		return RRC_OK;
	}

	size_t cap = b->row_cap * 2 > b->rows + more ? b->row_cap * 2 : b->rows + more;
	void *p = rr_realloc(RR_MEM_CLIENT, b->groups,
	                     b->total * sizeof(rrc_group_t) + cap * sizeof(rrc_node_t));

	if (p == NULL) {
		return RRC_ERR_NOMEM;
	}

	b->groups = p;
	b->row_cap = cap;
	return RRC_OK;
}

static rrc_status_t copy_group(const rr_net_group_info_t *r, group_block_t *b, size_t i)
{
	if (r->name[0] == '\0') {
		return RRC_ERR_PROTOCOL;
	}

	rrc_status_t rc = reserve_rows(b, r->member_count);

	if (rc != RRC_OK) {
		return rc;
	}

	rrc_group_t *g = &b->groups[i];

	memcpy(g->name, r->name, sizeof(g->name));
	g->is_cluster = (r->flags & RR_NET_GROUP_CLUSTER) != 0;
	g->is_default = (r->flags & RR_NET_GROUP_DEFAULT) != 0;
	g->degraded = (r->flags & RR_NET_GROUP_DEGRADED) != 0;
	g->hosted = (r->flags & RR_NET_GROUP_HOSTED) != 0;
	g->transferring = (r->flags & RR_NET_GROUP_TRANSFER) != 0;
	g->leader_id = r->leader;
	g->topic_count = r->topic_count;
	g->txlog_bytes = r->txlog_bytes;
	memcpy(g->zone, r->zone, sizeof(g->zone));
	g->tag_count = r->tag_count;

	for (size_t k = 0; k < r->tag_count; k++) {
		memcpy(g->tags[k], r->tags[k], sizeof(g->tags[k]));
	}

	rrc_node_t *rows = block_rows(b) + b->rows;

	memset(rows, 0, r->member_count * sizeof(*rows));
	g->member_count = r->member_count;
	b->rows += r->member_count;

	for (size_t k = 0; k < r->member_count; k++) {
		rrci_node_copy(&r->members[k], &rows[k]);

		if (r->leader != 0 && r->members[k].id == r->leader) {
			g->leader_port = r->members[k].port;
			memcpy(g->leader_host, r->members[k].host, sizeof(g->leader_host));
		}
	}

	return RRC_OK;
}

static void link_rows(const group_block_t *b)
{
	rrc_node_t *rows = block_rows(b);

	for (size_t i = 0; i < b->total; i++) {
		if (b->groups[i].member_count > 0) {
			b->groups[i].members = rows;
			rows += b->groups[i].member_count;
		}
	}
}

/* One pass. *stale is set when the count moved during the pass. */
static rrc_status_t list_pass(rrc_conn_t *c, rr_net_group_info_t *r, rrc_group_t **groups,
                              size_t *count, int *stale)
{
	rrc_status_t rc = read_group(c, 0, r);

	if (rc != RRC_OK) {
		return rc;
	}

	uint32_t total = r->count;

	if (total < 2 || total > RR_NET_MAX_GROUPS_MAX + 1u) {
		return RRC_ERR_PROTOCOL;
	}

	group_block_t b = {rr_zalloc(RR_MEM_CLIENT, total, sizeof(rrc_group_t)), total, 0, 0};

	if (b.groups == NULL) {
		return RRC_ERR_NOMEM;
	}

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
			rc = copy_group(r, &b, i);
		}
	}

	if (rc != RRC_OK || *stale) {
		rr_free(b.groups);
		return rc;
	}

	link_rows(&b);
	*groups = b.groups;
	*count = total;
	return RRC_OK;
}

rrc_status_t rrc_group_list(rrc_conn_t *c, rrc_group_t **groups, size_t *count)
{
	if (c == NULL || groups == NULL || count == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_group_info_t *r = RR_NEW(RR_MEM_CLIENT, rr_net_group_info_t);

	if (r == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t rc = RRC_OK;
	int stale = 1;

	for (unsigned attempt = 0; attempt < LIST_ATTEMPTS && rc == RRC_OK && stale; attempt++) {
		rc = list_pass(c, r, groups, count, &stale);
	}

	rr_free(r);

	if (rc == RRC_OK && stale) {
		c->server_error = RRC_SRV_BUSY;
		return RRC_ERR_SERVER;
	}

	return rc;
}

void rrc_group_free(rrc_group_t *groups)
{
	rr_free(groups);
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
