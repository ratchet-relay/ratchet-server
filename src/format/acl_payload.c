/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/acl.h"

rr_status_t rr_acl_row_check(const rr_acl_row_t *row)
{
	if (row->op == RR_ACL_OP_ADD || row->op == RR_ACL_OP_REMOVE) {
		return rr_acl_rule_check(&row->rule);
	}

	if (row->op == RR_ACL_OP_REMOVE_PRINCIPAL && row->rule.actions == 0 &&
	    row->rule.topic[0] == '\0' && rr_acl_principal_valid(row->rule.principal)) {
		return RR_OK;
	}

	return RR_ERR_INVALID;
}

rr_status_t rr_acl_payload_encode(const rr_acl_change_t *c, uint8_t *out, size_t *len)
{
	if (c->count == 0 || c->count > RR_ACL_BATCH_MAX) {
		return RR_ERR_INVALID;
	}

	for (uint32_t i = 0; i < c->count; i++) {
		if (rr_acl_row_check(&c->rows[i]) != RR_OK) {
			return RR_ERR_INVALID;
		}
	}

	out[0] = RR_ACL_PAYLOAD_VERSION;
	out[1] = 0;
	rr_put_le16(out + 2, (uint16_t) c->count);
	rr_put_le64(out + 4, c->expected_version);

	size_t at = RR_ACL_PAYLOAD_FIXED_BYTES;

	for (uint32_t i = 0; i < c->count; i++) {
		const rr_acl_row_t *r = &c->rows[i];
		size_t plen = strlen(r->rule.principal);
		size_t tlen = strlen(r->rule.topic);

		out[at] = r->op;
		out[at + 1u] = r->rule.actions;
		rr_put_le16(out + at + 2u, (uint16_t) plen);
		rr_put_le16(out + at + 4u, (uint16_t) tlen);
		memcpy(out + at + RR_ACL_ROW_FIXED_BYTES, r->rule.principal, plen);
		memcpy(out + at + RR_ACL_ROW_FIXED_BYTES + plen, r->rule.topic, tlen);
		at += RR_ACL_ROW_FIXED_BYTES + plen + tlen;
	}

	*len = at;
	return RR_OK;
}

static rr_status_t decode_into(const uint8_t *in, size_t len, rr_acl_change_t *c)
{
	if (len < RR_ACL_PAYLOAD_FIXED_BYTES || in[0] != RR_ACL_PAYLOAD_VERSION || in[1] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t count = rr_get_le16(in + 2);

	if (count == 0 || count > RR_ACL_BATCH_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(c, 0, sizeof(*c));
	c->count = (uint32_t) count;
	c->expected_version = rr_get_le64(in + 4);

	size_t at = RR_ACL_PAYLOAD_FIXED_BYTES;

	for (size_t i = 0; i < count; i++) {
		if (len - at < RR_ACL_ROW_FIXED_BYTES) {
			return RR_ERR_CORRUPT;
		}

		rr_acl_row_t *r = &c->rows[i];
		size_t plen = rr_get_le16(in + at + 2u);
		size_t tlen = rr_get_le16(in + at + 4u);

		if (plen > RR_ACL_PRINCIPAL_MAX || tlen > RR_ACL_TOPIC_MAX ||
		    len - at - RR_ACL_ROW_FIXED_BYTES < plen + tlen) {
			return RR_ERR_CORRUPT;
		}

		r->op = in[at];
		r->rule.actions = in[at + 1u];
		memcpy(r->rule.principal, in + at + RR_ACL_ROW_FIXED_BYTES, plen);
		memcpy(r->rule.topic, in + at + RR_ACL_ROW_FIXED_BYTES + plen, tlen);

		if (rr_acl_row_check(r) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		at += RR_ACL_ROW_FIXED_BYTES + plen + tlen;
	}

	if (at != len) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

rr_status_t rr_acl_payload_decode(const uint8_t *in, size_t len, rr_acl_change_t *out)
{
	rr_status_t st = decode_into(in, len, out);

	if (st != RR_OK) {
		memset(out, 0, sizeof(*out));
	}

	return st;
}
