/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "client_list_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_ACL_PUBLISH == RR_NET_ACL_PUBLISH && RRC_ACL_CONSUME == RR_NET_ACL_CONSUME &&
                   RRC_ACL_ADMIN == RR_NET_ACL_ADMIN && RRC_ACL_MONITOR == RR_NET_ACL_MONITOR,
               "the public action bits are the wire bits");
_Static_assert(RRC_ACL_PRINCIPAL_MAX == RR_NET_ACL_PRINCIPAL_MAX &&
                   RRC_ACL_TOPIC_MAX == RR_NET_ACL_TOPIC_MAX &&
                   RRC_ACL_BATCH_MAX == RR_NET_ACL_BATCH_MAX,
               "the public limits are the wire limits");
_Static_assert(RRC_ACL_ADD == RR_NET_ACL_OP_ADD && RRC_ACL_REMOVE == RR_NET_ACL_OP_REMOVE &&
                   RRC_ACL_REMOVE_PRINCIPAL == RR_NET_ACL_OP_REMOVE_PRINCIPAL,
               "the public operations are the wire operations");
_Static_assert((int) RRC_SRV_ACL_VERSION == (int) RR_NET_ERR_ACL_VERSION,
               "the public error codes are the wire codes");

#define LIST_ATTEMPTS 5u

static rrc_status_t read_rule(rrc_conn_t *c, const char *principal, uint32_t index,
                              rr_net_acl_rule_t *out)
{
	rr_net_acl_list_t m;
	uint8_t body[RR_NET_ACL_LIST_FIXED + RR_NET_ACL_PRINCIPAL_MAX];
	uint8_t reply[RR_NET_CLIENT_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	memset(&m, 0, sizeof(m));
	m.request_id = c->next_id++;
	m.index = index;
	snprintf(m.principal, sizeof(m.principal), "%s", principal);

	if (rr_net_acl_list_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_ACL_LIST, body, len, RR_NET_FRAME_ACL_RULE,
	                               reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	return rr_net_acl_rule_decode(reply, rlen, out) == RR_OK ? RRC_OK : RRC_ERR_PROTOCOL;
}

struct rrc_acl_list {
	size_t count;
	rrc_acl_rule_t *items;
};

static rrc_acl_rule_t *rule_at(const rrci_block_t *b, size_t i)
{
	return (rrc_acl_rule_t *) (void *) (b->base + rrci_list_items_offset(sizeof(rrc_acl_list_t))) +
	       i;
}

static rrc_acl_list_t *link_rules(unsigned char *base, size_t total)
{
	rrc_acl_list_t *list = (rrc_acl_list_t *) (void *) base;
	size_t items = rrci_list_items_offset(sizeof(*list));
	rrci_walk_t w = {base, items + total * sizeof(rrc_acl_rule_t)};

	list->count = total;
	list->items = (rrc_acl_rule_t *) (void *) (base + items);

	for (size_t i = 0; i < total; i++) {
		list->items[i].principal = rrci_walk_str(&w);
		list->items[i].topic = rrci_walk_str(&w);
	}

	return list;
}

/* One pass over the table. *stale is set when the version or the total moved during the pass. */
static rrc_status_t read_pass(rrc_conn_t *c, const char *principal, rrc_acl_list_t **out,
                              uint64_t *version, int *stale)
{
	rr_net_acl_rule_t r;
	rrci_block_t b;
	rrc_status_t rc = read_rule(c, principal, 0, &r);

	if (rc != RRC_OK) {
		return rc;
	}

	uint64_t v = r.version;
	uint32_t total = r.total;

	rc = rrci_list_begin(&b, sizeof(rrc_acl_list_t), total, sizeof(rrc_acl_rule_t));
	*stale = 0;

	for (uint32_t i = 0; rc == RRC_OK && i < total; i++) {
		if (i > 0) {
			rc = read_rule(c, principal, i, &r);
		}

		if (rc != RRC_OK) {
			break;
		}

		if (r.version != v || r.total != total) {
			*stale = 1;
			break;
		}

		if (r.actions == 0 || r.index != i) {
			rc = RRC_ERR_PROTOCOL;
			break;
		}

		rc = rrci_list_put_str(&b, r.principal, RRC_ACL_PRINCIPAL_MAX);

		if (rc == RRC_OK) {
			rc = rrci_list_put_str(&b, r.topic, RRC_ACL_TOPIC_MAX);
		}

		if (rc == RRC_OK) {
			rule_at(&b, i)->actions = r.actions;
		}
	}

	if (rc != RRC_OK || *stale) {
		rrci_list_drop(&b);
		return rc;
	}

	*out = link_rules(rrci_list_end(&b), total);

	if (version != NULL) {
		*version = v;
	}

	return RRC_OK;
}

rrc_status_t rrc_acl_list(rrc_conn_t *c, const char *principal, rrc_acl_list_t **out,
                          uint64_t *version)
{
	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || out == NULL ||
	    (principal != NULL && principal[0] != '\0' && !rr_acl_principal_valid(principal))) {
		return RRC_ERR_ARG;
	}

	for (unsigned attempt = 0; attempt < LIST_ATTEMPTS; attempt++) {
		int stale = 0;
		rrc_status_t rc = read_pass(c, principal == NULL ? "" : principal, out, version, &stale);

		if (rc != RRC_OK || !stale) {
			return rc;
		}
	}

	c->server_error = RRC_SRV_ACL_VERSION;
	return RRC_ERR_SERVER;
}

size_t rrc_acl_list_count(const rrc_acl_list_t *list)
{
	return list != NULL ? list->count : 0;
}

const rrc_acl_rule_t *rrc_acl_list_at(const rrc_acl_list_t *list, size_t i)
{
	return list != NULL && i < list->count ? &list->items[i] : NULL;
}

void rrc_acl_list_free(rrc_acl_list_t *list)
{
	rr_free(list);
}

rrc_status_t rrc_acl_change(rrc_conn_t *c, uint64_t expected_version, const rrc_acl_batch_t *batch,
                            const rrc_acl_changed_t **out)
{
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || batch == NULL || batch->count == 0) {
		return RRC_ERR_ARG;
	}

	rr_net_acl_change_t *m = RR_NEW(RR_MEM_CLIENT, rr_net_acl_change_t);
	uint8_t *body = rr_alloc(RR_MEM_CLIENT, RR_NET_ACL_CHANGE_MAX);
	rrc_status_t rc = RRC_ERR_NOMEM;

	if (m == NULL || body == NULL) {
		goto cleanup;
	}

	m->request_id = c->next_id++;
	m->change.expected_version = expected_version;
	m->change.count = (uint32_t) batch->count;

	for (size_t i = 0; i < batch->count; i++) {
		rr_acl_row_t *r = &m->change.rows[i];
		const rrci_acl_row_t *in = &batch->row[i];

		r->op = in->op;
		r->rule.actions = in->actions;
		snprintf(r->rule.principal, sizeof(r->rule.principal), "%s", in->principal);
		snprintf(r->rule.topic, sizeof(r->rule.topic), "%s", in->topic);
	}

	if (rr_net_acl_change_encode(m, body, &len) != RR_OK) {
		rc = RRC_ERR_ARG;
		goto cleanup;
	}

	rc = rrci_request(c, RR_NET_FRAME_ACL_CHANGE, body, len, RR_NET_FRAME_ACL_OK, reply,
	                  sizeof(reply), &rlen);

	if (rc == RRC_OK) {
		rr_net_acl_ok_t ok;

		if (rr_net_acl_ok_decode(reply, rlen, &ok) != RR_OK) {
			rc = RRC_ERR_PROTOCOL;
		} else {
			c->result.u.acl.version = ok.version;
			c->result.u.acl.log_index = ok.index;

			if (out != NULL) {
				*out = &c->result.u.acl;
			}
		}
	}

cleanup:
	rr_free(m);
	rr_free(body);
	return rc;
}
