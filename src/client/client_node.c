/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_HEALTH_UNKNOWN == (int) RR_NET_NODE_STATE_UNKNOWN &&
                   RRC_NODE_HOST_MAX == RR_NET_HOST_MAX &&
                   RRC_NODE_REPORT_NONE == RR_NET_NODE_AGE_NONE,
               "the public node values are the wire values");

_Static_assert(RRC_MAX_FRAME_BYTES_MIN == RR_NET_MAX_FRAME_BYTES_MIN &&
                   RRC_MAX_FRAME_BYTES_MAX == RR_NET_MAX_FRAME_BYTES_MAX &&
                   RRC_MAX_INFLIGHT_APPENDS_MIN == RR_NET_MAX_INFLIGHT_APPENDS_MIN &&
                   RRC_MAX_INFLIGHT_APPENDS_MAX == RR_NET_MAX_INFLIGHT_APPENDS_MAX &&
                   RRC_MIN_VOTERS_MIN == RR_NET_MIN_VOTERS_MIN &&
                   RRC_MIN_VOTERS_MAX == RR_NET_MIN_VOTERS_MAX &&
                   RRC_MAX_GROUPS_MIN == RR_NET_MAX_GROUPS_MIN &&
                   RRC_MAX_GROUPS_MAX == RR_NET_MAX_GROUPS_MAX,
               "the public setting ranges are the wire ranges");

_Static_assert(RRC_SETTING_MAX_FRAME_BYTES == RR_NET_SETTING_MAX_FRAME_BYTES &&
                   RRC_SETTING_MAX_INFLIGHT_APPENDS == RR_NET_SETTING_MAX_INFLIGHT_APPENDS &&
                   RRC_SETTING_MIN_VOTERS == RR_NET_SETTING_MIN_VOTERS &&
                   RRC_SETTING_MAX_GROUPS == RR_NET_SETTING_MAX_GROUPS,
               "the public setting keys are the wire keys");

void rrci_node_copy(const rr_net_node_row_t *r, rrc_node_t *out)
{
	out->id = r->id;
	out->voting = (r->flags & RR_NET_NODE_VOTING) != 0;
	out->leader = (r->flags & RR_NET_NODE_LEADER) != 0;
	out->self = (r->flags & RR_NET_NODE_SELF) != 0;
	out->read_only = (r->flags & RR_NET_NODE_READ_ONLY) != 0;
	out->founded = (r->flags & RR_NET_NODE_FOUNDED) != 0;
	out->group_not_open = (r->flags & RR_NET_NODE_GROUP_NOT_OPEN) != 0;
	out->state = r->state;
	out->reasons = r->reasons;
	out->report_age_ms = r->age_ms;
	out->port = r->port;
	memcpy(out->host, r->host, sizeof(out->host));
}

static rrc_status_t list_request(rrc_conn_t *c, rr_net_node_list_ok_t *ok)
{
	uint8_t body[RR_NET_NODE_LIST_BYTES];
	uint8_t reply[RR_NET_NODE_LIST_OK_MAX];
	size_t rlen = 0;

	rr_net_node_list_encode(c->next_id++, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_NODE_LIST, body, sizeof(body),
	                               RR_NET_FRAME_NODE_LIST_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	return rr_net_node_list_ok_decode(reply, rlen, ok) == RR_OK ? RRC_OK : RRC_ERR_PROTOCOL;
}

static const rrc_cluster_settings_t SETTINGS_DEFAULTS = {
    RR_NET_MAX_FRAME_BYTES_DEFAULT, RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT, RR_NET_MIN_VOTERS_DEFAULT,
    RR_NET_MAX_GROUPS_DEFAULT};

const rrc_cluster_settings_t *rrc_cluster_settings_defaults(void)
{
	return &SETTINGS_DEFAULTS;
}

rrc_status_t rrc_cluster_settings(rrc_conn_t *c, const rrc_cluster_settings_t **out)
{
	rr_net_node_list_ok_t ok;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = list_request(c, &ok);

	if (rc == RRC_OK) {
		rrc_cluster_settings_t *s = &c->result.u.settings;

		s->max_frame_bytes = ok.settings.max_frame_bytes;
		s->max_inflight_appends = ok.settings.max_inflight_appends;
		s->min_voters = ok.settings.min_voters;
		s->max_groups = ok.settings.max_groups;

		if (out != NULL) {
			*out = s;
		}
	}

	return rc;
}

rrc_status_t rrc_node_list(rrc_conn_t *c, rrc_node_t **nodes, size_t *count)
{
	rr_net_node_list_ok_t ok;

	if (c == NULL || nodes == NULL || count == NULL) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = list_request(c, &ok);

	if (rc != RRC_OK) {
		return rc;
	}

	*nodes = NULL;
	*count = ok.count;

	if (ok.count == 0) {
		return RRC_OK;
	}

	rrc_node_t *out = rr_zalloc(RR_MEM_CLIENT, ok.count, sizeof(*out));

	if (out == NULL) {
		return RRC_ERR_NOMEM;
	}

	for (uint32_t i = 0; i < ok.count; i++) {
		rrci_node_copy(&ok.rows[i], &out[i]);
	}

	*nodes = out;
	return RRC_OK;
}

void rrc_node_free(rrc_node_t *nodes)
{
	rr_free(nodes);
}

rrc_status_t rrc_set_setting(rrc_conn_t *c, uint16_t key, uint64_t value, int *restart)
{
	uint8_t body[RR_NET_SETTING_SET_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t rlen = 0;
	uint32_t id;
	uint32_t got = 0;
	uint8_t flags = 0;

	if (c == NULL || key == 0) {
		return RRC_ERR_ARG;
	}

	id = c->next_id++;
	rr_net_setting_set_encode(id, key, value, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_SETTING_SET, body, sizeof(body),
	                               RR_NET_FRAME_SETTING_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	if (rr_net_setting_ok_decode(reply, rlen, &got, &flags) != RR_OK || got != id) {
		return RRC_ERR_PROTOCOL;
	}

	if (restart != NULL) {
		*restart = (flags & RR_NET_SETTING_OK_RESTART) != 0 ? 1 : 0;
	}

	return RRC_OK;
}
