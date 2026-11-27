#include <string.h>

#include "core/endian.h"
#include "format/acl.h"

rr_status_t rr_acl_payload_encode(const rr_acl_change_t *c, uint8_t *out, size_t *len)
{
	if ((c->op != RR_ACL_OP_ADD && c->op != RR_ACL_OP_REMOVE) ||
	    rr_acl_rule_check(&c->rule) != RR_OK) {
		return RR_ERR_INVALID;
	}

	size_t plen = strlen(c->rule.principal);
	size_t tlen = strlen(c->rule.topic);

	out[0] = RR_ACL_PAYLOAD_VERSION;
	out[1] = c->op;
	out[2] = c->rule.actions;
	out[3] = 0;
	rr_put_le16(out + 4, (uint16_t) plen);
	rr_put_le16(out + 6, (uint16_t) tlen);
	rr_put_le64(out + 8, c->expected_version);
	memcpy(out + RR_ACL_PAYLOAD_FIXED_BYTES, c->rule.principal, plen);
	memcpy(out + RR_ACL_PAYLOAD_FIXED_BYTES + plen, c->rule.topic, tlen);
	*len = RR_ACL_PAYLOAD_FIXED_BYTES + plen + tlen;
	return RR_OK;
}

rr_status_t rr_acl_payload_decode(const uint8_t *in, size_t len, rr_acl_change_t *out)
{
	if (len < RR_ACL_PAYLOAD_FIXED_BYTES || in[0] != RR_ACL_PAYLOAD_VERSION || in[3] != 0 ||
	    (in[1] != RR_ACL_OP_ADD && in[1] != RR_ACL_OP_REMOVE)) {
		return RR_ERR_CORRUPT;
	}

	size_t plen = rr_get_le16(in + 4);
	size_t tlen = rr_get_le16(in + 6);

	if (plen > RR_ACL_PATTERN_MAX || tlen > RR_ACL_PATTERN_MAX ||
	    len != RR_ACL_PAYLOAD_FIXED_BYTES + plen + tlen) {
		return RR_ERR_CORRUPT;
	}

	rr_acl_change_t c;

	memset(&c, 0, sizeof(c));
	c.op = in[1];
	c.rule.actions = in[2];
	c.expected_version = rr_get_le64(in + 8);
	memcpy(c.rule.principal, in + RR_ACL_PAYLOAD_FIXED_BYTES, plen);
	memcpy(c.rule.topic, in + RR_ACL_PAYLOAD_FIXED_BYTES + plen, tlen);

	if (rr_acl_rule_check(&c.rule) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = c;
	return RR_OK;
}
