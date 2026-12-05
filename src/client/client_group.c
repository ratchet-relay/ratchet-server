#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_ZONE_MAX == RR_NET_ZONE_MAX && RRC_TAGS_MAX == RR_NET_TAGS_MAX &&
                   RRC_TAG_MAX == RR_NET_TAG_MAX,
               "the public filter limits are the wire limits");

#define LIST_ATTEMPTS 5u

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

static rrc_status_t copy_group(const rr_net_group_info_t *r, rrc_group_t *g)
{
	if (r->name[0] == '\0') {
		return RRC_ERR_PROTOCOL;
	}

	memcpy(g->name, r->name, sizeof(g->name));
	g->is_cluster = (r->flags & RR_NET_GROUP_CLUSTER) != 0;
	g->is_default = (r->flags & RR_NET_GROUP_DEFAULT) != 0;
	g->degraded = (r->flags & RR_NET_GROUP_DEGRADED) != 0;
	g->hosted = (r->flags & RR_NET_GROUP_HOSTED) != 0;
	g->leader_id = r->leader;
	g->topic_count = r->topic_count;
	g->txlog_bytes = r->txlog_bytes;
	memcpy(g->zone, r->zone, sizeof(g->zone));
	g->tag_count = r->tag_count;

	for (size_t k = 0; k < r->tag_count; k++) {
		memcpy(g->tags[k], r->tags[k], sizeof(g->tags[k]));
	}

	if (r->member_count == 0) {
		return RRC_OK;
	}

	g->members = rr_zalloc(RR_MEM_CLIENT, r->member_count, sizeof(*g->members));

	if (g->members == NULL) {
		return RRC_ERR_NOMEM;
	}

	g->member_count = r->member_count;

	for (size_t k = 0; k < r->member_count; k++) {
		rrci_node_copy(&r->members[k], &g->members[k]);

		if (r->leader != 0 && r->members[k].id == r->leader) {
			g->leader_port = r->members[k].port;
			memcpy(g->leader_host, r->members[k].host, sizeof(g->leader_host));
		}
	}

	return RRC_OK;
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

	rrc_group_t *list = rr_zalloc(RR_MEM_CLIENT, total, sizeof(*list));

	if (list == NULL) {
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
			rc = copy_group(r, &list[i]);
		}
	}

	if (rc != RRC_OK || *stale) {
		rrc_group_free(list, total);
		return rc;
	}

	*groups = list;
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

void rrc_group_free(rrc_group_t *groups, size_t count)
{
	if (groups == NULL) {
		return;
	}

	for (size_t i = 0; i < count; i++) {
		rr_free(groups[i].members);
	}

	rr_free(groups);
}
