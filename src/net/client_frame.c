/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/net/client_frame.h"

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/acl.h"
#include "ratchet/net/frame.h"

_Static_assert(RR_NET_TOPIC_NAME_BYTES < 256u, "the name length is one byte");
_Static_assert(RR_NET_ACL_PRINCIPAL_MAX == RR_ACL_PRINCIPAL_MAX,
               "one principal size on both sides");
_Static_assert(RR_NET_ACL_TOPIC_MAX == RR_ACL_TOPIC_MAX, "one topic size on both sides");
_Static_assert(RR_NET_ACL_BATCH_MAX == RR_ACL_BATCH_MAX, "one batch size on both sides");
_Static_assert(RR_NET_ACL_OP_ADD == RR_ACL_OP_ADD && RR_NET_ACL_OP_REMOVE == RR_ACL_OP_REMOVE &&
                   RR_NET_ACL_OP_REMOVE_PRINCIPAL == RR_ACL_OP_REMOVE_PRINCIPAL,
               "one set of operations on both sides");
_Static_assert(RR_NET_ACL_PUBLISH == RR_ACL_PUBLISH && RR_NET_ACL_CONSUME == RR_ACL_CONSUME &&
                   RR_NET_ACL_ADMIN == RR_ACL_ADMIN && RR_NET_ACL_MONITOR == RR_ACL_MONITOR,
               "one action value on both sides");

void rr_net_client_hello_encode(const rr_net_client_hello_t *m, uint8_t *out)
{
	rr_put_le16(out, m->version);
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, m->caps);
}

rr_status_t rr_net_client_hello_decode(const uint8_t *body, size_t len, rr_net_client_hello_t *out)
{
	if (len != RR_NET_CLIENT_HELLO_BYTES || rr_get_le16(body + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->version = rr_get_le16(body);
	out->caps = rr_get_le32(body + 4);
	return RR_OK;
}

void rr_net_server_hello_encode(const rr_net_server_hello_t *m, uint8_t *out)
{
	rr_put_le16(out, m->version);
	rr_put_le16(out + 2, m->flags);
	rr_put_le32(out + 4, m->caps);
	rr_put_le64(out + 8, m->session_id);
	rr_put_le32(out + 16, m->max_message_bytes);
	rr_put_le32(out + 20, m->max_frame_bytes);
	rr_put_le32(out + 24, m->txn_max_bytes);
	rr_put_le32(out + 28, m->txn_max_messages);
	rr_put_le32(out + 32, m->txn_timeout_ms);
	rr_put_le32(out + 36, m->max_in_flight);
	rr_put_le16(out + 40, m->last_version);
	rr_put_le16(out + 42, 0);
}

rr_status_t rr_net_server_hello_decode(const uint8_t *body, size_t len, rr_net_server_hello_t *out)
{
	if (len != RR_NET_SERVER_HELLO_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint16_t flags = rr_get_le16(body + 2);
	uint16_t last = rr_get_le16(body + 40);
	bool deprecated = (flags & RR_NET_SERVER_HELLO_DEPRECATED) != 0;

	if ((flags & ~RR_NET_SERVER_HELLO_DEPRECATED) != 0 || deprecated != (last != 0) ||
	    rr_get_le16(body + 42) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->version = rr_get_le16(body);
	out->flags = flags;
	out->last_version = last;
	out->caps = rr_get_le32(body + 4);
	out->session_id = rr_get_le64(body + 8);
	out->max_message_bytes = rr_get_le32(body + 16);
	out->max_frame_bytes = rr_get_le32(body + 20);
	out->txn_max_bytes = rr_get_le32(body + 24);
	out->txn_max_messages = rr_get_le32(body + 28);
	out->txn_timeout_ms = rr_get_le32(body + 32);
	out->max_in_flight = rr_get_le32(body + 36);
	return RR_OK;
}

rr_status_t rr_net_server_hello_version(const uint8_t *body, size_t len, uint16_t *version)
{
	if (len < 2) {
		return RR_ERR_CORRUPT;
	}

	*version = rr_get_le16(body);
	return RR_OK;
}

/* The first version of the major of v: each 0.y is a major of its own. */
static uint16_t major_of(uint16_t v)
{
	return v < 0x0100u ? v : (uint16_t) (v & 0xFF00u);
}

void rr_net_server_hello_deprecation(uint16_t agreed, uint16_t node, uint16_t *flags,
                                     uint16_t *last_version)
{
	if (major_of(agreed) >= major_of(node)) {
		*flags = 0;
		*last_version = 0;
		return;
	}

	*flags = RR_NET_SERVER_HELLO_DEPRECATED;

	if (agreed >= 0x0100u) {
		*last_version = (uint16_t) (major_of(agreed) + 0x0100u);
	} else {
		/* The last 0.y is the major before 1.0. */
		*last_version = node >= 0x0100u ? 0x0100u : (uint16_t) (agreed + 1u);
	}
}

void rr_net_version_refused_encode(const rr_net_version_refused_t *m,
                                   uint8_t out[RR_NET_VERSION_REFUSED_BYTES])
{
	rr_put_le16(out, m->min);
	rr_put_le16(out + 2, m->max);
}

rr_status_t rr_net_version_refused_decode(const uint8_t *body, size_t len,
                                          rr_net_version_refused_t *out)
{
	if (len != RR_NET_VERSION_REFUSED_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint16_t min = rr_get_le16(body);
	uint16_t max = rr_get_le16(body + 2);

	if (min == 0 || min > max) {
		return RR_ERR_CORRUPT;
	}

	out->min = min;
	out->max = max;
	return RR_OK;
}

void rr_net_error_encode(const rr_net_error_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->code);
	rr_put_le16(out + 6, 0);
}

rr_status_t rr_net_error_decode(const uint8_t *body, size_t len, rr_net_error_t *out)
{
	if (len != RR_NET_ERROR_BYTES || rr_get_le16(body + 6) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->code = rr_get_le16(body + 4);
	return RR_OK;
}

rr_status_t rr_net_redirect_encode(const rr_net_redirect_t *m, uint8_t *out, size_t *len)
{
	size_t host_len = strnlen(m->host, RR_NET_HOST_MAX + 1u);

	if (host_len > RR_NET_HOST_MAX ||
	    (m->role != RR_NET_REDIRECT_LEADER && m->role != RR_NET_REDIRECT_MEMBER)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le64(out + 4, m->term);
	rr_put_le32(out + 12, m->group_id);
	rr_put_le16(out + 16, m->port);
	out[18] = m->role;
	out[19] = (uint8_t) host_len;
	memcpy(out + RR_NET_REDIRECT_FIXED, m->host, host_len);
	*len = RR_NET_REDIRECT_FIXED + host_len;
	return RR_OK;
}

rr_status_t rr_net_redirect_decode(const uint8_t *body, size_t len, rr_net_redirect_t *out)
{
	if (len < RR_NET_REDIRECT_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t host_len = body[19];
	uint8_t role = body[18];

	if (host_len > RR_NET_HOST_MAX || len != RR_NET_REDIRECT_FIXED + host_len ||
	    (role != RR_NET_REDIRECT_LEADER && role != RR_NET_REDIRECT_MEMBER)) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->term = rr_get_le64(body + 4);
	out->group_id = rr_get_le32(body + 12);
	out->port = rr_get_le16(body + 16);
	out->role = role;
	memcpy(out->host, body + RR_NET_REDIRECT_FIXED, host_len);
	out->host[host_len] = '\0';
	return RR_OK;
}

rr_status_t rr_net_topic_create_encode(const rr_net_topic_create_t *m, uint8_t *out, size_t *len)
{
	size_t name_len = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t group_len = strnlen(m->group, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t ext_len = 0;

	if (name_len > RR_NET_TOPIC_NAME_BYTES || group_len > RR_NET_TOPIC_NAME_BYTES ||
	    (m->new_group && group_len == 0)) {
		return RR_ERR_INVALID;
	}

	uint8_t *names = out + RR_NET_TOPIC_CREATE_FIXED;

	if (rr_net_ext_names_encode(&m->exts, names + name_len + group_len, &ext_len) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->partition_count);
	rr_put_le64(out + 8, m->segment_bytes);
	rr_put_le64(out + 16, m->max_message_bytes);
	rr_put_le64(out + 24, m->retention_ms);
	out[32] = m->encryption;
	out[33] = (uint8_t) name_len;
	out[34] = m->exts.count;
	out[35] = (uint8_t) ((m->force ? RR_NET_EXT_FORCE : 0u) |
	                     (m->new_group ? RR_NET_TOPIC_NEW_GROUP : 0u));
	out[36] = (uint8_t) group_len;
	memset(out + 37, 0, 3);
	memcpy(names, m->name, name_len);
	memcpy(names + name_len, m->group, group_len);
	*len = RR_NET_TOPIC_CREATE_FIXED + name_len + group_len + ext_len;
	return RR_OK;
}

rr_status_t rr_net_topic_create_decode(const uint8_t *body, size_t len, rr_net_topic_create_t *out)
{
	if (len < RR_NET_TOPIC_CREATE_FIXED ||
	    (body[35] & ~(RR_NET_EXT_FORCE | RR_NET_TOPIC_NEW_GROUP)) != 0 || body[37] != 0 ||
	    body[38] != 0 || body[39] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t name_len = body[33];
	size_t group_len = body[36];
	size_t fixed = RR_NET_TOPIC_CREATE_FIXED + name_len + group_len;
	size_t used = 0;
	bool new_group = (body[35] & RR_NET_TOPIC_NEW_GROUP) != 0;
	rr_net_ext_names_t exts;

	if (name_len > RR_NET_TOPIC_NAME_BYTES || group_len > RR_NET_TOPIC_NAME_BYTES ||
	    (new_group && group_len == 0) || len < fixed ||
	    rr_net_ext_names_decode(body + fixed, len - fixed, body[34], &exts, &used) != RR_OK ||
	    len != fixed + used) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->partition_count = rr_get_le32(body + 4);
	out->segment_bytes = rr_get_le64(body + 8);
	out->max_message_bytes = rr_get_le64(body + 16);
	out->retention_ms = rr_get_le64(body + 24);
	out->encryption = body[32];
	memcpy(out->name, body + RR_NET_TOPIC_CREATE_FIXED, name_len);
	out->name[name_len] = '\0';
	memcpy(out->group, body + RR_NET_TOPIC_CREATE_FIXED + name_len, group_len);
	out->group[group_len] = '\0';
	out->exts = exts;
	out->force = (body[35] & RR_NET_EXT_FORCE) != 0;
	out->new_group = new_group;
	return RR_OK;
}

void rr_net_topic_create_ok_encode(const rr_net_topic_create_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->topic_id);
	rr_put_le64(out + 8, m->index);
}

rr_status_t rr_net_topic_create_ok_decode(const uint8_t *body, size_t len,
                                          rr_net_topic_create_ok_t *out)
{
	if (len != RR_NET_TOPIC_CREATE_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->topic_id = rr_get_le32(body + 4);
	out->index = rr_get_le64(body + 8);
	return RR_OK;
}

rr_status_t rr_net_acl_change_encode(const rr_net_acl_change_t *m, uint8_t *out, size_t *len)
{
	const rr_acl_change_t *c = &m->change;

	if (c->count == 0 || c->count > RR_NET_ACL_BATCH_MAX) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le64(out + 4, c->expected_version);
	rr_put_le16(out + 12, (uint16_t) c->count);
	rr_put_le16(out + 14, 0);

	size_t at = RR_NET_ACL_CHANGE_FIXED;

	for (uint32_t i = 0; i < c->count; i++) {
		const rr_acl_row_t *r = &c->rows[i];

		if (rr_acl_row_check(r) != RR_OK) {
			return RR_ERR_INVALID;
		}

		size_t plen = strlen(r->rule.principal);
		size_t tlen = strlen(r->rule.topic);

		out[at] = r->op;
		out[at + 1u] = r->rule.actions;
		rr_put_le16(out + at + 2u, (uint16_t) plen);
		rr_put_le16(out + at + 4u, (uint16_t) tlen);
		memcpy(out + at + RR_NET_ACL_ROW_FIXED, r->rule.principal, plen);
		memcpy(out + at + RR_NET_ACL_ROW_FIXED + plen, r->rule.topic, tlen);
		at += RR_NET_ACL_ROW_FIXED + plen + tlen;
	}

	*len = at;
	return RR_OK;
}

static rr_status_t acl_change_decode_into(const uint8_t *body, size_t len, rr_net_acl_change_t *m)
{
	if (len < RR_NET_ACL_CHANGE_FIXED || rr_get_le16(body + 14) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t count = rr_get_le16(body + 12);

	if (count == 0 || count > RR_NET_ACL_BATCH_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(m, 0, sizeof(*m));
	m->request_id = rr_get_le32(body);
	m->change.expected_version = rr_get_le64(body + 4);
	m->change.count = (uint32_t) count;

	size_t at = RR_NET_ACL_CHANGE_FIXED;

	for (size_t i = 0; i < count; i++) {
		if (len - at < RR_NET_ACL_ROW_FIXED) {
			return RR_ERR_CORRUPT;
		}

		rr_acl_row_t *r = &m->change.rows[i];
		size_t plen = rr_get_le16(body + at + 2u);
		size_t tlen = rr_get_le16(body + at + 4u);

		if (plen > RR_NET_ACL_PRINCIPAL_MAX || tlen > RR_NET_ACL_TOPIC_MAX ||
		    len - at - RR_NET_ACL_ROW_FIXED < plen + tlen) {
			return RR_ERR_CORRUPT;
		}

		r->op = body[at];
		r->rule.actions = body[at + 1u];
		memcpy(r->rule.principal, body + at + RR_NET_ACL_ROW_FIXED, plen);
		memcpy(r->rule.topic, body + at + RR_NET_ACL_ROW_FIXED + plen, tlen);

		if (rr_acl_row_check(r) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		at += RR_NET_ACL_ROW_FIXED + plen + tlen;
	}

	if (at != len) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

rr_status_t rr_net_acl_change_decode(const uint8_t *body, size_t len, rr_net_acl_change_t *out)
{
	rr_status_t st = acl_change_decode_into(body, len, out);

	if (st != RR_OK) {
		memset(out, 0, sizeof(*out));
	}

	return st;
}

void rr_net_acl_ok_encode(const rr_net_acl_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le64(out + 4, m->version);
	rr_put_le64(out + 12, m->index);
}

rr_status_t rr_net_acl_ok_decode(const uint8_t *body, size_t len, rr_net_acl_ok_t *out)
{
	if (len != RR_NET_ACL_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->version = rr_get_le64(body + 4);
	out->index = rr_get_le64(body + 12);
	return RR_OK;
}

rr_status_t rr_net_acl_list_encode(const rr_net_acl_list_t *m, uint8_t *out, size_t *len)
{
	size_t plen = strnlen(m->principal, RR_NET_ACL_PRINCIPAL_MAX + 1u);

	if (plen > RR_NET_ACL_PRINCIPAL_MAX || (plen > 0 && !rr_acl_principal_valid(m->principal))) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->index);
	rr_put_le16(out + 8, (uint16_t) plen);
	rr_put_le16(out + 10, 0);
	memcpy(out + RR_NET_ACL_LIST_FIXED, m->principal, plen);
	*len = RR_NET_ACL_LIST_FIXED + plen;
	return RR_OK;
}

rr_status_t rr_net_acl_list_decode(const uint8_t *body, size_t len, rr_net_acl_list_t *out)
{
	if (len < RR_NET_ACL_LIST_FIXED || rr_get_le16(body + 10) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t plen = rr_get_le16(body + 8);

	if (plen > RR_NET_ACL_PRINCIPAL_MAX || len != RR_NET_ACL_LIST_FIXED + plen) {
		return RR_ERR_CORRUPT;
	}

	rr_net_acl_list_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.index = rr_get_le32(body + 4);
	memcpy(m.principal, body + RR_NET_ACL_LIST_FIXED, plen);

	if (plen > 0 && !rr_acl_principal_valid(m.principal)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

rr_status_t rr_net_acl_rule_encode(const rr_net_acl_rule_t *m, uint8_t *out, size_t *len)
{
	size_t plen = strnlen(m->principal, RR_NET_ACL_PRINCIPAL_MAX + 1u);
	size_t tlen = strnlen(m->topic, RR_NET_ACL_TOPIC_MAX + 1u);

	if (plen > RR_NET_ACL_PRINCIPAL_MAX || tlen > RR_NET_ACL_TOPIC_MAX) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le64(out + 4, m->version);
	rr_put_le32(out + 12, m->total);
	rr_put_le32(out + 16, m->index);
	out[20] = m->actions;
	out[21] = 0;
	rr_put_le16(out + 22, (uint16_t) plen);
	rr_put_le16(out + 24, (uint16_t) tlen);
	rr_put_le16(out + 26, 0);
	memcpy(out + RR_NET_ACL_RULE_FIXED, m->principal, plen);
	memcpy(out + RR_NET_ACL_RULE_FIXED + plen, m->topic, tlen);
	*len = RR_NET_ACL_RULE_FIXED + plen + tlen;
	return RR_OK;
}

rr_status_t rr_net_acl_rule_decode(const uint8_t *body, size_t len, rr_net_acl_rule_t *out)
{
	if (len < RR_NET_ACL_RULE_FIXED || body[21] != 0 || rr_get_le16(body + 26) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t plen = rr_get_le16(body + 22);
	size_t tlen = rr_get_le16(body + 24);

	if (plen > RR_NET_ACL_PRINCIPAL_MAX || tlen > RR_NET_ACL_TOPIC_MAX ||
	    len != RR_NET_ACL_RULE_FIXED + plen + tlen) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->version = rr_get_le64(body + 4);
	out->total = rr_get_le32(body + 12);
	out->index = rr_get_le32(body + 16);
	out->actions = body[20];
	memcpy(out->principal, body + RR_NET_ACL_RULE_FIXED, plen);
	out->principal[plen] = '\0';
	memcpy(out->topic, body + RR_NET_ACL_RULE_FIXED + plen, tlen);
	out->topic[tlen] = '\0';
	return RR_OK;
}

size_t rr_net_client_frame_build(uint8_t *out, uint8_t type, const uint8_t *body, size_t len)
{
	if (len > 0) {
		memcpy(out + RR_NET_FRAME_HEADER_BYTES, body, len);
	}

	rr_net_frame_header_encode(out, type, out + RR_NET_FRAME_HEADER_BYTES, (uint32_t) len);
	return RR_NET_FRAME_HEADER_BYTES + len;
}
