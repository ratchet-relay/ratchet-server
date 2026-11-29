#include <stdbool.h>
#include <string.h>

#include "core/endian.h"
#include "core/topic_name.h"
#include "format/ext_payload.h"
#include "net/client_frame.h"

_Static_assert(RR_NET_EXTS_MAX == RR_TOPIC_EXTS_MAX, "the wire limit is the entry limit");
_Static_assert(RR_NET_EXT_NAME_BYTES + 1u == RR_EXT_NAME_BYTES, "the wire name is the entry name");

static bool repeated(const rr_net_ext_names_t *n)
{
	for (size_t i = 0; i < n->count; i++) {
		for (size_t j = i + 1u; j < n->count; j++) {
			if (strcmp(n->name[i], n->name[j]) == 0) {
				return true;
			}
		}
	}

	return false;
}

static bool in_both(const rr_net_ext_names_t *a, const rr_net_ext_names_t *b)
{
	for (size_t i = 0; i < a->count; i++) {
		for (size_t j = 0; j < b->count; j++) {
			if (strcmp(a->name[i], b->name[j]) == 0) {
				return true;
			}
		}
	}

	return false;
}

rr_status_t rr_net_ext_names_encode(const rr_net_ext_names_t *n, uint8_t *out, size_t *len)
{
	size_t p = 0;

	if (n->count > RR_NET_EXTS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < n->count; i++) {
		size_t nlen = strnlen(n->name[i], RR_NET_EXT_NAME_BYTES + 1u);

		if (nlen > RR_NET_EXT_NAME_BYTES || !rr_ext_name_valid(n->name[i])) {
			return RR_ERR_INVALID;
		}

		out[p++] = (uint8_t) nlen;
		memcpy(out + p, n->name[i], nlen);
		p += nlen;
	}

	if (repeated(n)) {
		return RR_ERR_INVALID;
	}

	*len = p;
	return RR_OK;
}

rr_status_t rr_net_ext_names_decode(const uint8_t *in, size_t avail, uint8_t count,
                                    rr_net_ext_names_t *out, size_t *used)
{
	rr_net_ext_names_t n;
	size_t p = 0;

	memset(&n, 0, sizeof(n));

	if (count > RR_NET_EXTS_MAX) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < count; i++) {
		if (p >= avail) {
			return RR_ERR_CORRUPT;
		}

		size_t nlen = in[p++];

		if (nlen == 0 || nlen > RR_NET_EXT_NAME_BYTES || nlen > avail - p) {
			return RR_ERR_CORRUPT;
		}

		memcpy(n.name[i], in + p, nlen);
		p += nlen;

		if (!rr_ext_name_valid(n.name[i])) {
			return RR_ERR_CORRUPT;
		}
	}

	n.count = count;

	if (repeated(&n)) {
		return RR_ERR_CORRUPT;
	}

	*out = n;
	*used = p;
	return RR_OK;
}

rr_status_t rr_net_ext_loaded_encode(const rr_net_ext_names_t *n, uint8_t *out, size_t *len)
{
	size_t used = 0;
	rr_status_t st = rr_net_ext_names_encode(n, out + 1, &used);

	if (st != RR_OK) {
		return st;
	}

	out[0] = n->count;
	*len = 1u + used;
	return RR_OK;
}

rr_status_t rr_net_ext_loaded_decode(const uint8_t *body, size_t len, rr_net_ext_names_t *out)
{
	size_t used = 0;

	if (len < 1u || rr_net_ext_names_decode(body + 1, len - 1u, body[0], out, &used) != RR_OK ||
	    used != len - 1u) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

static bool ext_fields_ok(const rr_net_topic_ext_t *m)
{
	return (m->flags & ~(RR_NET_EXT_DRY_RUN | RR_NET_EXT_FORCE)) == 0 &&
	       m->enable.count + m->disable.count != 0 && !in_both(&m->enable, &m->disable);
}

rr_status_t rr_net_topic_ext_encode(const rr_net_topic_ext_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);
	size_t a = 0;
	size_t b = 0;

	if (nlen > RR_NET_TOPIC_NAME_BYTES || !rr_topic_name_valid(m->name) || !ext_fields_ok(m) ||
	    rr_net_ext_names_encode(&m->enable, out + RR_NET_TOPIC_EXT_FIXED + nlen, &a) != RR_OK ||
	    rr_net_ext_names_encode(&m->disable, out + RR_NET_TOPIC_EXT_FIXED + nlen + a, &b) !=
	        RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, (uint16_t) nlen);
	rr_put_le32(out + 8, m->expected_version);
	out[12] = m->enable.count;
	out[13] = m->disable.count;
	rr_put_le16(out + 14, 0);
	memcpy(out + RR_NET_TOPIC_EXT_FIXED, m->name, nlen);
	*len = RR_NET_TOPIC_EXT_FIXED + nlen + a + b;
	return RR_OK;
}

rr_status_t rr_net_topic_ext_decode(const uint8_t *body, size_t len, rr_net_topic_ext_t *out)
{
	if (len < RR_NET_TOPIC_EXT_FIXED || rr_get_le16(body + 14) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 6);

	if (nlen == 0 || nlen > RR_NET_TOPIC_NAME_BYTES || len < RR_NET_TOPIC_EXT_FIXED + nlen) {
		return RR_ERR_CORRUPT;
	}

	rr_net_topic_ext_t m;
	size_t a = 0;
	size_t b = 0;
	size_t rest = len - RR_NET_TOPIC_EXT_FIXED - nlen;

	memset(&m, 0, sizeof(m));

	if (rr_net_ext_names_decode(body + RR_NET_TOPIC_EXT_FIXED + nlen, rest, body[12], &m.enable,
	                            &a) != RR_OK ||
	    rr_net_ext_names_decode(body + RR_NET_TOPIC_EXT_FIXED + nlen + a, rest - a, body[13],
	                            &m.disable, &b) != RR_OK ||
	    a + b != rest) {
		return RR_ERR_CORRUPT;
	}

	m.request_id = rr_get_le32(body);
	m.flags = rr_get_le16(body + 4);
	m.expected_version = rr_get_le32(body + 8);
	memcpy(m.name, body + RR_NET_TOPIC_EXT_FIXED, nlen);

	if (!rr_topic_name_valid(m.name) || !ext_fields_ok(&m)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

void rr_net_topic_ext_ok_encode(const rr_net_topic_ext_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, m->flags);
	rr_put_le16(out + 6, 0);
	rr_put_le64(out + 8, m->index);
	rr_put_le32(out + 16, m->topic_id);
	rr_put_le32(out + 20, m->ext_version);
	rr_put_le32(out + 24, m->added);
	rr_put_le32(out + 28, m->removed);
	rr_put_le32(out + 32, m->enabled);
	rr_put_le32(out + 36, 0);
}

rr_status_t rr_net_topic_ext_ok_decode(const uint8_t *body, size_t len, rr_net_topic_ext_ok_t *out)
{
	if (len != RR_NET_TOPIC_EXT_OK_BYTES || rr_get_le16(body + 6) != 0 ||
	    rr_get_le32(body + 36) != 0 || (rr_get_le16(body + 4) & ~RR_NET_EXT_DRY_RUN) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->flags = rr_get_le16(body + 4);
	out->index = rr_get_le64(body + 8);
	out->topic_id = rr_get_le32(body + 16);
	out->ext_version = rr_get_le32(body + 20);
	out->added = rr_get_le32(body + 24);
	out->removed = rr_get_le32(body + 28);
	out->enabled = rr_get_le32(body + 32);
	return RR_OK;
}
