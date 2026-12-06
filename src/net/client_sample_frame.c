/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client_frame.h"

rr_status_t rr_net_sample_encode(const rr_net_sample_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->name, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (nlen > RR_NET_TOPIC_NAME_BYTES || !rr_topic_name_valid(m->name)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, 0);
	rr_put_le16(out + 6, (uint16_t) nlen);
	rr_put_le32(out + 8, m->budget);
	memcpy(out + RR_NET_SAMPLE_FIXED, m->name, nlen);
	*len = RR_NET_SAMPLE_FIXED + nlen;
	return RR_OK;
}

rr_status_t rr_net_sample_decode(const uint8_t *body, size_t len, rr_net_sample_t *out)
{
	if (len < RR_NET_SAMPLE_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 6);

	if (nlen == 0 || nlen > RR_NET_TOPIC_NAME_BYTES || len != RR_NET_SAMPLE_FIXED + nlen ||
	    rr_get_le16(body + 4) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_net_sample_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.budget = rr_get_le32(body + 8);
	memcpy(m.name, body + RR_NET_SAMPLE_FIXED, nlen);

	if (!rr_topic_name_valid(m.name)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

static bool record_plain(const rr_record_t *r)
{
	return r->offset_delta == 0 && r->seq_delta == 0 && r->ts_delta_us == 0;
}

/* The rules of a count of 1, shared by the encoder and the decoder. */
static bool entry_valid(const rr_net_sample_ok_t *m)
{
	bool omitted = (m->flags & RR_NET_SAMPLE_VALUE_OMITTED) != 0;

	if (!record_plain(&m->rec)) {
		return false;
	}

	return omitted ? m->rec.value_len == 0 : m->value_size == m->rec.value_len;
}

rr_status_t rr_net_sample_ok_encode(const rr_net_sample_ok_t *m, uint8_t *out, size_t cap,
                                    size_t *len)
{
	if (m->count > 1 || (m->flags & ~RR_NET_SAMPLE_VALUE_OMITTED) != 0 ||
	    (m->count == 0 && m->flags != 0) || (m->count == 1 && !entry_valid(m))) {
		return RR_ERR_INVALID;
	}

	if (cap < RR_NET_SAMPLE_OK_FIXED) {
		return RR_ERR_NOMEM;
	}

	rr_put_le32(out, m->request_id);
	out[4] = m->count;
	out[5] = m->flags;
	rr_put_le16(out + 6, 0);
	*len = RR_NET_SAMPLE_OK_FIXED;

	if (m->count == 0) {
		return RR_OK;
	}

	if (cap - RR_NET_SAMPLE_OK_FIXED < RR_NET_SAMPLE_ENTRY_FIXED) {
		return RR_ERR_NOMEM;
	}

	uint8_t *e = out + RR_NET_SAMPLE_OK_FIXED;
	size_t room = cap - RR_NET_SAMPLE_OK_FIXED - RR_NET_SAMPLE_ENTRY_FIXED;
	size_t used = 0;
	rr_status_t st = rr_record_size(&m->rec, &used);

	if (st != RR_OK) {
		return st;
	}

	if (used > room) {
		return RR_ERR_NOMEM;
	}

	rr_put_le64(e, m->sequence);
	rr_put_le64(e + 8, m->commit_time_us);
	rr_put_le32(e + 16, m->value_size);
	st = rr_record_encode(&m->rec, e + RR_NET_SAMPLE_ENTRY_FIXED, room, &used);

	if (st != RR_OK) {
		return st;
	}

	*len = RR_NET_SAMPLE_OK_FIXED + RR_NET_SAMPLE_ENTRY_FIXED + used;
	return RR_OK;
}

rr_status_t rr_net_sample_ok_decode(const uint8_t *body, size_t len, rr_net_sample_ok_t *out)
{
	if (len < RR_NET_SAMPLE_OK_FIXED || body[4] > 1 || rr_get_le16(body + 6) != 0 ||
	    (body[5] & ~RR_NET_SAMPLE_VALUE_OMITTED) != 0 || (body[4] == 0 && body[5] != 0)) {
		return RR_ERR_CORRUPT;
	}

	rr_net_sample_ok_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	m.count = body[4];
	m.flags = body[5];

	if (m.count == 0) {
		if (len != RR_NET_SAMPLE_OK_FIXED) {
			return RR_ERR_CORRUPT;
		}

		*out = m;
		return RR_OK;
	}

	if (len < RR_NET_SAMPLE_OK_FIXED + RR_NET_SAMPLE_ENTRY_FIXED) {
		return RR_ERR_CORRUPT;
	}

	const uint8_t *e = body + RR_NET_SAMPLE_OK_FIXED;
	size_t used = 0;

	m.sequence = rr_get_le64(e);
	m.commit_time_us = rr_get_le64(e + 8);
	m.value_size = rr_get_le32(e + 16);
	m.record_bytes = e + RR_NET_SAMPLE_ENTRY_FIXED;

	if (rr_record_decode(m.record_bytes, len - RR_NET_SAMPLE_OK_FIXED - RR_NET_SAMPLE_ENTRY_FIXED,
	                     &m.rec, &used) != RR_OK ||
	    RR_NET_SAMPLE_OK_FIXED + RR_NET_SAMPLE_ENTRY_FIXED + used != len || !entry_valid(&m)) {
		return RR_ERR_CORRUPT;
	}

	m.record_len = used;
	*out = m;
	return RR_OK;
}
