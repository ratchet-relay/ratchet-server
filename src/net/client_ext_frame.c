/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "ratchet/abi/rr_ext.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/net/client_frame.h"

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

_Static_assert(RR_NET_EXT_COMMAND_BODY_MAX == RR_EXT_CMD_BODY_MAX,
               "the wire limit is the API limit");
_Static_assert(RR_NET_EXT_OP_BYTES == RR_EXT_CMD_OP_MAX, "the wire op is the API op");
_Static_assert(RR_NET_EXT_TEXT_BYTES == RR_EXT_VERDICT_TEXT_MAX, "the wire text is the API text");

static bool op_valid(const char *op, size_t n)
{
	if (n == 0 || n > RR_NET_EXT_OP_BYTES) {
		return false;
	}

	for (size_t i = 0; i < n; i++) {
		bool ok = (op[i] >= 'a' && op[i] <= 'z') || (op[i] >= '0' && op[i] <= '9') || op[i] == '_';

		if (!ok) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_net_ext_command_encode(const rr_net_ext_command_t *m, uint8_t *out, size_t cap,
                                      size_t *len)
{
	size_t en = strnlen(m->ext, RR_NET_EXT_NAME_BYTES + 1u);
	size_t on = strnlen(m->op, RR_NET_EXT_OP_BYTES + 1u);
	size_t tn = strnlen(m->topic, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (en > RR_NET_EXT_NAME_BYTES || !rr_ext_name_valid(m->ext) || !op_valid(m->op, on) ||
	    tn > RR_NET_TOPIC_NAME_BYTES || (tn != 0 && !rr_topic_name_valid(m->topic)) ||
	    m->body_len > RR_NET_EXT_COMMAND_BODY_MAX || (m->body_len != 0 && m->body == NULL) ||
	    cap < RR_NET_EXT_COMMAND_FIXED + en + on + tn + m->body_len) {
		return RR_ERR_INVALID;
	}

	size_t p = RR_NET_EXT_COMMAND_FIXED;

	rr_put_le32(out, m->request_id);
	out[4] = (uint8_t) en;
	out[5] = (uint8_t) on;
	rr_put_le16(out + 6, (uint16_t) tn);
	rr_put_le32(out + 8, (uint32_t) m->body_len);
	memcpy(out + p, m->ext, en);
	p += en;
	memcpy(out + p, m->op, on);
	p += on;
	memcpy(out + p, m->topic, tn);
	p += tn;

	if (m->body_len != 0) {
		memcpy(out + p, m->body, m->body_len);
	}

	*len = p + m->body_len;
	return RR_OK;
}

rr_status_t rr_net_ext_command_decode(const uint8_t *body, size_t len, rr_net_ext_command_t *out)
{
	if (len < RR_NET_EXT_COMMAND_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t en = body[4];
	size_t on = body[5];
	size_t tn = rr_get_le16(body + 6);
	size_t bn = rr_get_le32(body + 8);

	if (en == 0 || en > RR_NET_EXT_NAME_BYTES || on > RR_NET_EXT_OP_BYTES ||
	    tn > RR_NET_TOPIC_NAME_BYTES || bn > RR_NET_EXT_COMMAND_BODY_MAX ||
	    len != RR_NET_EXT_COMMAND_FIXED + en + on + tn + bn) {
		return RR_ERR_CORRUPT;
	}

	rr_net_ext_command_t m;
	size_t p = RR_NET_EXT_COMMAND_FIXED;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	memcpy(m.ext, body + p, en);
	p += en;
	memcpy(m.op, body + p, on);
	p += on;
	memcpy(m.topic, body + p, tn);
	p += tn;
	m.body = bn != 0 ? body + p : NULL;
	m.body_len = bn;

	if (!rr_ext_name_valid(m.ext) || !op_valid(m.op, on) ||
	    (tn != 0 && !rr_topic_name_valid(m.topic))) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

void rr_net_ext_command_ok_head_encode(uint32_t request_id, uint32_t code, size_t text_len,
                                       size_t reply_len, uint8_t out[RR_NET_EXT_COMMAND_OK_FIXED])
{
	rr_put_le32(out, request_id);
	rr_put_le32(out + 4, code);
	rr_put_le16(out + 8, (uint16_t) text_len);
	rr_put_le16(out + 10, 0);
	rr_put_le32(out + 12, (uint32_t) reply_len);
}

rr_status_t rr_net_ext_command_ok_encode(const rr_net_ext_command_ok_t *m, uint8_t *out, size_t cap,
                                         size_t *len)
{
	size_t tn = strnlen(m->text, RR_NET_EXT_TEXT_BYTES);

	if (tn >= RR_NET_EXT_TEXT_BYTES || m->reply_len > RR_NET_EXT_COMMAND_BODY_MAX ||
	    (m->reply_len != 0 && m->reply == NULL) || (m->code == 0 && tn != 0) ||
	    (m->code != 0 && m->reply_len != 0) ||
	    cap < RR_NET_EXT_COMMAND_OK_FIXED + tn + m->reply_len) {
		return RR_ERR_INVALID;
	}

	rr_net_ext_command_ok_head_encode(m->request_id, m->code, tn, m->reply_len, out);
	memcpy(out + RR_NET_EXT_COMMAND_OK_FIXED, m->text, tn);

	if (m->reply_len != 0) {
		memcpy(out + RR_NET_EXT_COMMAND_OK_FIXED + tn, m->reply, m->reply_len);
	}

	*len = RR_NET_EXT_COMMAND_OK_FIXED + tn + m->reply_len;
	return RR_OK;
}

rr_status_t rr_net_ext_command_ok_decode(const uint8_t *body, size_t len,
                                         rr_net_ext_command_ok_t *out)
{
	if (len < RR_NET_EXT_COMMAND_OK_FIXED || rr_get_le16(body + 10) != 0) {
		return RR_ERR_CORRUPT;
	}

	uint32_t code = rr_get_le32(body + 4);
	size_t tn = rr_get_le16(body + 8);
	size_t rn = rr_get_le32(body + 12);

	if (tn >= RR_NET_EXT_TEXT_BYTES || rn > RR_NET_EXT_COMMAND_BODY_MAX ||
	    len != RR_NET_EXT_COMMAND_OK_FIXED + tn + rn || (code == 0 && tn != 0) ||
	    (code != 0 && rn != 0)) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->code = code;
	memcpy(out->text, body + RR_NET_EXT_COMMAND_OK_FIXED, tn);
	out->reply = rn != 0 ? body + RR_NET_EXT_COMMAND_OK_FIXED + tn : NULL;
	out->reply_len = rn;
	return RR_OK;
}

rr_status_t rr_net_ext_rejected_encode(const rr_net_ext_rejected_t *m, uint8_t *out, size_t *len)
{
	size_t en = strnlen(m->ext, RR_NET_EXT_NAME_BYTES + 1u);
	size_t tn = strnlen(m->text, RR_NET_EXT_TEXT_BYTES);

	if (m->code == 0 || en > RR_NET_EXT_NAME_BYTES || !rr_ext_name_valid(m->ext) ||
	    tn >= RR_NET_EXT_TEXT_BYTES) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->code);
	out[8] = (uint8_t) en;
	out[9] = 0;
	rr_put_le16(out + 10, (uint16_t) tn);
	memcpy(out + RR_NET_EXT_REJECTED_FIXED, m->ext, en);
	memcpy(out + RR_NET_EXT_REJECTED_FIXED + en, m->text, tn);
	*len = RR_NET_EXT_REJECTED_FIXED + en + tn;
	return RR_OK;
}

rr_status_t rr_net_ext_rejected_decode(const uint8_t *body, size_t len, rr_net_ext_rejected_t *out)
{
	if (len < RR_NET_EXT_REJECTED_FIXED || body[9] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t en = body[8];
	size_t tn = rr_get_le16(body + 10);
	uint32_t code = rr_get_le32(body + 4);

	if (code == 0 || en == 0 || en > RR_NET_EXT_NAME_BYTES || tn >= RR_NET_EXT_TEXT_BYTES ||
	    len != RR_NET_EXT_REJECTED_FIXED + en + tn) {
		return RR_ERR_CORRUPT;
	}

	rr_net_ext_rejected_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.code = code;
	memcpy(m.ext, body + RR_NET_EXT_REJECTED_FIXED, en);
	memcpy(m.text, body + RR_NET_EXT_REJECTED_FIXED + en, tn);

	if (!rr_ext_name_valid(m.ext)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}
