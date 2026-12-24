/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client_conn_internal.h"
#include "client_list_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_ENC_DEFAULT == RR_NET_ENC_DEFAULT && RRC_ENC_ON == RR_NET_ENC_ON &&
                   RRC_ENC_OFF == RR_NET_ENC_OFF,
               "the public encryption values are the wire values");
_Static_assert((int) RRC_SRV_CURSOR_BEHIND_RETENTION == (int) RR_NET_ERR_CURSOR_BEHIND_RETENTION &&
                   (int) RRC_SRV_TOPIC_DELETED == (int) RR_NET_ERR_TOPIC_DELETED &&
                   (int) RRC_SRV_TOPIC_EXISTS == (int) RR_NET_ERR_TOPIC_EXISTS &&
                   (int) RRC_SRV_TOPIC_VERSION == (int) RR_NET_ERR_TOPIC_VERSION &&
                   (int) RRC_SRV_CONFIRM_REQUIRED == (int) RR_NET_ERR_CONFIRM_REQUIRED &&
                   (int) RRC_SRV_CONFLICT == (int) RR_NET_ERR_CONFLICT,
               "the public error codes are the wire codes");

_Static_assert(RRC_ALTER_RETENTION == RR_NET_ALTER_RETENTION &&
                   RRC_ALTER_MAX_MESSAGE == RR_NET_ALTER_MAX_MESSAGE &&
                   RRC_ALTER_SEGMENT == RR_NET_ALTER_SEGMENT,
               "the public alter mask bits are the wire bits");

_Static_assert((int) RRC_SRV_EXT_MISSING == (int) RR_NET_ERR_EXT_MISSING &&
                   RRC_EXT_NAME_MAX == RR_NET_EXT_NAME_BYTES && RRC_EXTS_MAX == RR_NET_EXTS_MAX,
               "the public extension values are the wire values");

_Static_assert(RRC_TOPIC_NAME_MAX == RR_NET_TOPIC_NAME_BYTES,
               "the public name limit is the wire limit");

_Static_assert(RRC_EXT_TEXT_MAX <= sizeof(((rrci_result_t *) 0)->text) &&
                   RR_NET_TOPIC_NAME_BYTES < sizeof(((rrci_result_t *) 0)->text),
               "the result text holds a group name and an extension text");

rrc_status_t rrc_topic_create(rrc_conn_t *c, const char *name, const rrc_topic_options_t *opts,
                              const rrc_topic_created_t **out)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || name == NULL || !rr_topic_name_valid(name)) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	snprintf(m.name, sizeof(m.name), "%s", name);

	if (opts != NULL) {
		m.partition_count = opts->partitions;
		m.segment_bytes = opts->segment_bytes;
		m.max_message_bytes = opts->max_message_bytes;
		m.retention_ms = opts->retention_ms;
		m.encryption = opts->encryption;
		m.force = opts->force;
		m.new_group = opts->create_group;
		m.exts = opts->exts;
		memcpy(m.group, opts->group, sizeof(m.group));
	}

	if (rr_net_topic_create_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_CREATE, body, len,
	                               RR_NET_FRAME_TOPIC_CREATE_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_topic_create_ok_t ok;

	if (rr_net_topic_create_ok_decode(reply, rlen, &ok) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	c->result.u.created.topic_id = ok.topic_id;
	c->result.u.created.log_index = ok.index;

	if (out != NULL) {
		*out = &c->result.u.created;
	}

	return RRC_OK;
}

#define LIST_ATTEMPTS 5u

static rrc_status_t read_topic(rrc_conn_t *c, const char *pattern, uint32_t index,
                               rr_net_topic_info_t *out)
{
	rr_net_topic_list_t m;
	uint8_t body[RR_NET_TOPIC_LIST_FIXED + RR_NET_ACL_TOPIC_MAX];
	uint8_t reply[RR_NET_TOPIC_INFO_MAX_BYTES];
	size_t len = 0;
	size_t rlen = 0;

	memset(&m, 0, sizeof(m));
	m.request_id = c->next_id++;
	m.index = index;
	snprintf(m.pattern, sizeof(m.pattern), "%s", pattern);

	if (rr_net_topic_list_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_LIST, body, len, RR_NET_FRAME_TOPIC_INFO,
	                               reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	return rr_net_topic_info_decode(reply, rlen, out) == RR_OK ? RRC_OK : RRC_ERR_PROTOCOL;
}

struct rrc_topic_list {
	size_t count;
	rrc_topic_info_t *items;
};

static rrc_topic_info_t *topic_at(const rrci_block_t *b, size_t i)
{
	return (rrc_topic_info_t *) (void *) (b->base +
	                                      rrci_list_items_offset(sizeof(rrc_topic_list_t))) +
	       i;
}

/* The tail of a topic: its name, its group, then the extension slots and names. */
static rrc_status_t put_topic(rrci_block_t *b, size_t i, const rr_net_topic_info_t *r)
{
	size_t slots = 0;
	rrc_status_t rc = rrci_list_put_str(b, r->name, RRC_TOPIC_NAME_MAX);

	if (rc == RRC_OK) {
		rc = rrci_list_put_str(b, r->group, RRC_TOPIC_NAME_MAX);
	}

	if (rc == RRC_OK && r->exts.count > 0) {
		rc = rrci_list_put(b, r->exts.count * sizeof(const char *), &slots);
	}

	for (size_t k = 0; rc == RRC_OK && k < r->exts.count; k++) {
		rc = rrci_list_put_str(b, r->exts.name[k], RRC_EXT_NAME_MAX);
	}

	if (rc != RRC_OK) {
		return rc;
	}

	rrc_topic_info_t *t = topic_at(b, i);

	t->topic_id = r->topic_id;
	t->partitions = r->partition_count;
	t->max_message_bytes = r->max_message_bytes;
	t->segment_bytes = r->segment_bytes;
	t->retention_ms = r->retention_ms;
	t->messages = r->messages;
	t->encrypted = r->encrypted;
	t->settings_version = r->settings_version;
	t->ext_version = r->ext_version;
	t->extension_count = r->exts.count;
	return RRC_OK;
}

static rrc_topic_list_t *link_topics(unsigned char *base, size_t total)
{
	rrc_topic_list_t *list = (rrc_topic_list_t *) (void *) base;
	size_t items = rrci_list_items_offset(sizeof(*list));
	rrci_walk_t w = {base, items + total * sizeof(rrc_topic_info_t)};

	list->count = total;
	list->items = (rrc_topic_info_t *) (void *) (base + items);

	for (size_t i = 0; i < total; i++) {
		rrc_topic_info_t *t = &list->items[i];

		t->name = rrci_walk_str(&w);
		t->group = rrci_walk_str(&w);

		if (t->extension_count > 0) {
			const char **slots = rrci_walk_take(&w, t->extension_count * sizeof(const char *));

			for (size_t k = 0; k < t->extension_count; k++) {
				slots[k] = rrci_walk_str(&w);
			}

			t->extensions = slots;
		}
	}

	return list;
}

/* One pass. *stale is set when the total moved during the pass. */
static rrc_status_t list_pass(rrc_conn_t *c, const char *pattern, rrc_topic_list_t **out,
                              int *stale)
{
	rr_net_topic_info_t r;
	rrci_block_t b;
	rrc_status_t rc = read_topic(c, pattern, 0, &r);

	if (rc != RRC_OK) {
		return rc;
	}

	uint32_t total = r.total;

	rc = rrci_list_begin(&b, sizeof(rrc_topic_list_t), total, sizeof(rrc_topic_info_t));
	*stale = 0;

	for (uint32_t i = 0; rc == RRC_OK && i < total; i++) {
		if (i > 0) {
			rc = read_topic(c, pattern, i, &r);
		}

		if (rc != RRC_OK) {
			break;
		}

		if (r.total != total) {
			*stale = 1;
			break;
		}

		if (r.topic_id == 0 || r.index != i) {
			rc = RRC_ERR_PROTOCOL;
			break;
		}

		rc = put_topic(&b, i, &r);
	}

	if (rc != RRC_OK || *stale) {
		rrci_list_drop(&b);
		return rc;
	}

	*out = link_topics(rrci_list_end(&b), total);
	return RRC_OK;
}

rrc_status_t rrc_topic_list(rrc_conn_t *c, const char *pattern, rrc_topic_list_t **out)
{
	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || out == NULL ||
	    (pattern != NULL && pattern[0] != '\0' && !rr_acl_topic_valid(pattern))) {
		return RRC_ERR_ARG;
	}

	for (unsigned attempt = 0; attempt < LIST_ATTEMPTS; attempt++) {
		int stale = 0;
		rrc_status_t rc = list_pass(c, pattern == NULL ? "" : pattern, out, &stale);

		if (rc != RRC_OK || !stale) {
			return rc;
		}
	}

	c->server_error = RRC_SRV_BUSY;
	return RRC_ERR_SERVER;
}

size_t rrc_topic_list_count(const rrc_topic_list_t *list)
{
	return list != NULL ? list->count : 0;
}

const rrc_topic_info_t *rrc_topic_list_at(const rrc_topic_list_t *list, size_t i)
{
	return list != NULL && i < list->count ? &list->items[i] : NULL;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(((const rrc_topic_info_t *) a)->name, ((const rrc_topic_info_t *) b)->name);
}

void rrc_topic_list_sort_by_name(rrc_topic_list_t *list)
{
	if (list != NULL && list->count > 1) {
		qsort(list->items, list->count, sizeof(*list->items), by_name);
	}
}

void rrc_topic_list_free(rrc_topic_list_t *list)
{
	rr_free(list);
}

rrc_status_t rrc_topic_drop(rrc_conn_t *c, const char *name, int dry_run, int abort_transactions,
                            const rrc_topic_drop_info_t **out)
{
	rr_net_topic_drop_t m = {0};
	uint8_t body[RR_NET_TOPIC_DROP_FIXED + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || name == NULL || !rr_topic_name_valid(name)) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.flags = (uint16_t) ((dry_run ? RR_NET_DROP_DRY_RUN : 0u) |
	                      (abort_transactions ? RR_NET_DROP_ABORT_TXNS : 0u));
	snprintf(m.name, sizeof(m.name), "%s", name);

	if (rr_net_topic_drop_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_DROP, body, len,
	                               RR_NET_FRAME_TOPIC_DROP_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_topic_drop_ok_t ok;

	if (rr_net_topic_drop_ok_decode(reply, rlen, &ok) != RR_OK ||
	    (ok.flags & RR_NET_DROP_DRY_RUN) != (m.flags & RR_NET_DROP_DRY_RUN)) {
		return RRC_ERR_PROTOCOL;
	}

	rrc_topic_drop_info_t *d = &c->result.u.drop;

	snprintf(c->result.text, sizeof(c->result.text), "%s", ok.group);
	d->topic_id = ok.topic_id;
	d->partitions = ok.partitions;
	d->messages = ok.messages;
	d->bytes = ok.bytes;
	d->acl_rules = ok.acl_rules;
	d->consumers = ok.consumers;
	d->cursors = ok.cursors;
	d->staged_txns = ok.staged_txns;
	d->prepared_txns = ok.prepared_txns;
	d->log_index = ok.index;
	d->group = c->result.text;
	d->group_bytes = ok.group_bytes;
	d->not_hosted = (ok.flags & RR_NET_DROP_NOT_HOSTED) != 0;

	if (out != NULL) {
		*out = d;
	}

	return RRC_OK;
}

rrc_status_t rrc_topic_alter(rrc_conn_t *c, const char *name, const rrc_topic_change_t *change,
                             int dry_run, int confirm_reduction, const rrc_topic_alter_info_t **out)
{
	rr_net_topic_alter_t m = {0};
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || name == NULL || change == NULL || !rr_topic_name_valid(name) ||
	    change->expected_version == 0) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.flags = (uint16_t) ((dry_run ? RR_NET_ALTER_DRY_RUN : 0u) |
	                      (confirm_reduction ? RR_NET_ALTER_CONFIRM_REDUCTION : 0u));
	m.mask = change->mask;
	m.expected_version = change->expected_version;

	if ((change->mask & RRC_ALTER_MAX_MESSAGE) != 0) {
		m.max_message_bytes = change->max_message_bytes;
	}

	if ((change->mask & RRC_ALTER_SEGMENT) != 0) {
		m.segment_bytes = change->segment_bytes;
	}

	if ((change->mask & RRC_ALTER_RETENTION) != 0) {
		m.retention_ms = change->retention_ms;
	}

	snprintf(m.name, sizeof(m.name), "%s", name);

	if (rr_net_topic_alter_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_ALTER, body, len,
	                               RR_NET_FRAME_TOPIC_ALTER_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_topic_alter_ok_t ok;

	if (rr_net_topic_alter_ok_decode(reply, rlen, &ok) != RR_OK ||
	    (ok.flags & RR_NET_ALTER_DRY_RUN) != (m.flags & RR_NET_ALTER_DRY_RUN)) {
		return RRC_ERR_PROTOCOL;
	}

	rrc_topic_alter_info_t *a = &c->result.u.alter;

	a->topic_id = ok.topic_id;
	a->settings_version = ok.settings_version;
	a->changed = ok.changed;
	a->reductions = ok.reductions;
	a->old_retention_ms = ok.old_retention_ms;
	a->new_retention_ms = ok.new_retention_ms;
	a->old_max_message_bytes = ok.old_max_message_bytes;
	a->new_max_message_bytes = ok.new_max_message_bytes;
	a->old_segment_bytes = ok.old_segment_bytes;
	a->new_segment_bytes = ok.new_segment_bytes;
	a->detach_files = ok.detach_files;
	a->detach_bytes = ok.detach_bytes;
	a->detach_messages = ok.detach_messages;
	a->log_index = ok.index;
	a->not_hosted = (ok.flags & RR_NET_ALTER_NOT_HOSTED) != 0;

	if (out != NULL) {
		*out = a;
	}

	return RRC_OK;
}

rrc_status_t rrc_topic_ext(rrc_conn_t *c, const char *name, const rrc_topic_ext_change_t *change,
                           int dry_run, const rrc_topic_ext_info_t **out)
{
	rr_net_topic_ext_t m = {0};
	uint8_t body[RR_NET_TOPIC_EXT_MAX_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || name == NULL || change == NULL || !rr_topic_name_valid(name) ||
	    change->expected_version == 0) {
		return RRC_ERR_ARG;
	}

	m.enable = change->enable;
	m.disable = change->disable;
	m.request_id = c->next_id++;
	m.flags = (dry_run ? RR_NET_EXT_DRY_RUN : 0u) | (change->force ? RR_NET_EXT_FORCE : 0u);
	m.expected_version = change->expected_version;
	snprintf(m.name, sizeof(m.name), "%s", name);

	if (rr_net_topic_ext_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_EXT, body, len, RR_NET_FRAME_TOPIC_EXT_OK,
	                               reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_topic_ext_ok_t ok;

	if (rr_net_topic_ext_ok_decode(reply, rlen, &ok) != RR_OK ||
	    (ok.flags & RR_NET_EXT_DRY_RUN) != (m.flags & RR_NET_EXT_DRY_RUN)) {
		return RRC_ERR_PROTOCOL;
	}

	rrc_topic_ext_info_t *e = &c->result.u.ext;

	e->topic_id = ok.topic_id;
	e->ext_version = ok.ext_version;
	e->added = ok.added;
	e->removed = ok.removed;
	e->enabled = ok.enabled;
	e->log_index = ok.index;

	if (out != NULL) {
		*out = e;
	}

	return RRC_OK;
}
