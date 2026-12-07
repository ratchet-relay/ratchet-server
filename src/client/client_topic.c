/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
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

static int fill_names(rr_net_ext_names_t *out, const char *const *in, size_t count)
{
	if (count > RR_NET_EXTS_MAX || (count > 0 && in == NULL)) {
		return 0;
	}

	for (size_t i = 0; i < count; i++) {
		if (in[i] == NULL || strlen(in[i]) > RR_NET_EXT_NAME_BYTES) {
			return 0;
		}

		snprintf(out->name[i], sizeof(out->name[i]), "%s", in[i]);
	}

	out->count = (uint8_t) count;
	return 1;
}

rrc_status_t rrc_topic_create(rrc_conn_t *c, const char *name, const rrc_topic_options_t *opts,
                              rrc_topic_created_t *out)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (c == NULL || name == NULL || !rr_topic_name_valid(name) ||
	    (opts != NULL && opts->encryption > RRC_ENC_OFF)) {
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
		m.force = opts->force != 0;
		m.new_group = opts->create_group != 0;

		if (opts->group != NULL) {
			if (!rr_topic_name_valid(opts->group)) {
				return RRC_ERR_ARG;
			}

			snprintf(m.group, sizeof(m.group), "%s", opts->group);
		}

		if (!fill_names(&m.exts, opts->extensions, opts->extension_count)) {
			return RRC_ERR_ARG;
		}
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

	if (out != NULL) {
		out->topic_id = ok.topic_id;
		out->log_index = ok.index;
	}

	return RRC_OK;
}

#define LIST_ATTEMPTS 5u

static rrc_status_t read_topic(rrc_conn_t *c, const char *pattern, uint32_t index,
                               rr_net_topic_info_t *out)
{
	rr_net_topic_list_t m;
	uint8_t body[RR_NET_TOPIC_LIST_FIXED + RR_NET_ACL_TOPIC_MAX];
	uint8_t reply[RRC_REPLY_MAX];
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

/* One pass. *stale is set when the total moved during the pass. */
static rrc_status_t list_pass(rrc_conn_t *c, const char *pattern, rrc_topic_info_t **topics,
                              size_t *count, int *stale)
{
	rr_net_topic_info_t r;
	rrc_status_t rc = read_topic(c, pattern, 0, &r);

	if (rc != RRC_OK) {
		return rc;
	}

	uint32_t total = r.total;
	rrc_topic_info_t *list = NULL;

	if (total > 0) {
		list = rr_zalloc(RR_MEM_CLIENT, total, sizeof(*list));

		if (list == NULL) {
			return RRC_ERR_NOMEM;
		}
	}

	for (uint32_t i = 0; i < total; i++) {
		if (i > 0) {
			rc = read_topic(c, pattern, i, &r);
		}

		if (rc != RRC_OK) {
			rr_free(list);
			return rc;
		}

		if (r.total != total) {
			rr_free(list);
			*stale = 1;
			return RRC_OK;
		}

		if (r.topic_id == 0 || r.index != i) {
			rr_free(list);
			return RRC_ERR_PROTOCOL;
		}

		snprintf(list[i].name, sizeof(list[i].name), "%s", r.name);
		snprintf(list[i].group, sizeof(list[i].group), "%s", r.group);
		list[i].topic_id = r.topic_id;
		list[i].partitions = r.partition_count;
		list[i].max_message_bytes = r.max_message_bytes;
		list[i].segment_bytes = r.segment_bytes;
		list[i].retention_ms = r.retention_ms;
		list[i].messages = r.messages;
		list[i].encrypted = r.encrypted;
		list[i].settings_version = r.settings_version;
		list[i].ext_version = r.ext_version;
		list[i].extension_count = r.exts.count;

		for (size_t k = 0; k < r.exts.count; k++) {
			snprintf(list[i].extensions[k], sizeof(list[i].extensions[k]), "%s", r.exts.name[k]);
		}
	}

	*stale = 0;
	*topics = list;
	*count = total;
	return RRC_OK;
}

rrc_status_t rrc_topic_list(rrc_conn_t *c, const char *pattern, rrc_topic_info_t **topics,
                            size_t *count)
{
	if (c == NULL || topics == NULL || count == NULL ||
	    (pattern != NULL && pattern[0] != '\0' && !rr_acl_topic_valid(pattern))) {
		return RRC_ERR_ARG;
	}

	for (unsigned attempt = 0; attempt < LIST_ATTEMPTS; attempt++) {
		int stale = 0;
		rrc_status_t rc = list_pass(c, pattern == NULL ? "" : pattern, topics, count, &stale);

		if (rc != RRC_OK || !stale) {
			return rc;
		}
	}

	c->server_error = RRC_SRV_BUSY;
	return RRC_ERR_SERVER;
}

void rrc_topic_free(rrc_topic_info_t *topics)
{
	rr_free(topics);
}

rrc_status_t rrc_topic_drop(rrc_conn_t *c, const char *name, int dry_run,
                            rrc_topic_drop_info_t *out)
{
	rr_net_topic_drop_t m = {0};
	uint8_t body[RR_NET_TOPIC_DROP_FIXED + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (c == NULL || name == NULL || !rr_topic_name_valid(name)) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	m.flags = dry_run ? RR_NET_DROP_DRY_RUN : 0;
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

	if (out != NULL) {
		out->topic_id = ok.topic_id;
		out->partitions = ok.partitions;
		out->messages = ok.messages;
		out->bytes = ok.bytes;
		out->acl_rules = ok.acl_rules;
		out->consumers = ok.consumers;
		out->cursors = ok.cursors;
		out->staged_txns = ok.staged_txns;
		out->prepared_txns = ok.prepared_txns;
		out->log_index = ok.index;
		out->group_bytes = ok.group_bytes;
		memcpy(out->group, ok.group, sizeof(out->group));
		out->not_hosted = (ok.flags & RR_NET_DROP_NOT_HOSTED) != 0;
	}

	return RRC_OK;
}

rrc_status_t rrc_topic_alter(rrc_conn_t *c, const char *name, const rrc_topic_change_t *change,
                             int dry_run, int confirm_reduction, rrc_topic_alter_info_t *out)
{
	rr_net_topic_alter_t m = {0};
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (c == NULL || name == NULL || change == NULL || !rr_topic_name_valid(name)) {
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

	if (out != NULL) {
		out->topic_id = ok.topic_id;
		out->settings_version = ok.settings_version;
		out->changed = ok.changed;
		out->reductions = ok.reductions;
		out->old_retention_ms = ok.old_retention_ms;
		out->new_retention_ms = ok.new_retention_ms;
		out->old_max_message_bytes = ok.old_max_message_bytes;
		out->new_max_message_bytes = ok.new_max_message_bytes;
		out->old_segment_bytes = ok.old_segment_bytes;
		out->new_segment_bytes = ok.new_segment_bytes;
		out->detach_files = ok.detach_files;
		out->detach_bytes = ok.detach_bytes;
		out->detach_messages = ok.detach_messages;
		out->log_index = ok.index;
		out->not_hosted = (ok.flags & RR_NET_ALTER_NOT_HOSTED) != 0;
	}

	return RRC_OK;
}

rrc_status_t rrc_topic_ext(rrc_conn_t *c, const char *name, const rrc_topic_ext_change_t *change,
                           int dry_run, rrc_topic_ext_info_t *out)
{
	rr_net_topic_ext_t m = {0};
	uint8_t body[RR_NET_TOPIC_EXT_MAX_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (c == NULL || name == NULL || change == NULL || !rr_topic_name_valid(name) ||
	    !fill_names(&m.enable, change->enable, change->enable_count) ||
	    !fill_names(&m.disable, change->disable, change->disable_count)) {
		return RRC_ERR_ARG;
	}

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

	if (out != NULL) {
		out->topic_id = ok.topic_id;
		out->ext_version = ok.ext_version;
		out->added = ok.added;
		out->removed = ok.removed;
		out->enabled = ok.enabled;
		out->log_index = ok.index;
	}

	return RRC_OK;
}
