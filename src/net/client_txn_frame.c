/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/net/client_frame.h"

rr_status_t rr_net_begin_encode(const rr_net_begin_t *m, uint8_t *out, size_t *len)
{
	size_t nlen = strnlen(m->topic, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (nlen > RR_NET_TOPIC_NAME_BYTES || !rr_topic_name_valid(m->topic)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le16(out + 4, (uint16_t) nlen);
	rr_put_le16(out + 6, 0);
	memcpy(out + RR_NET_BEGIN_FIXED, m->topic, nlen);
	*len = RR_NET_BEGIN_FIXED + nlen;
	return RR_OK;
}

rr_status_t rr_net_begin_decode(const uint8_t *body, size_t len, rr_net_begin_t *out)
{
	if (len < RR_NET_BEGIN_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t nlen = rr_get_le16(body + 4);

	if (nlen == 0 || nlen > RR_NET_TOPIC_NAME_BYTES || len != RR_NET_BEGIN_FIXED + nlen ||
	    rr_get_le16(body + 6) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_net_begin_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = rr_get_le32(body);
	memcpy(m.topic, body + RR_NET_BEGIN_FIXED, nlen);

	if (!rr_topic_name_valid(m.topic)) {
		return RR_ERR_CORRUPT;
	}

	*out = m;
	return RR_OK;
}

void rr_net_begin_ok_encode(const rr_net_begin_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->timeout_ms);
}

rr_status_t rr_net_begin_ok_decode(const uint8_t *body, size_t len, rr_net_begin_ok_t *out)
{
	if (len != RR_NET_BEGIN_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->timeout_ms = rr_get_le32(body + 4);
	return RR_OK;
}

void rr_net_txn_ref_encode(const rr_net_txn_ref_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	memcpy(out + 4, m->id, RR_NET_TXN_ID_BYTES);
}

rr_status_t rr_net_txn_ref_decode(const uint8_t *body, size_t len, rr_net_txn_ref_t *out)
{
	if (len != RR_NET_COMMIT_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	memcpy(out->id, body + 4, RR_NET_TXN_ID_BYTES);
	return RR_OK;
}

void rr_net_prepare_encode(uint32_t request_id, uint8_t *out)
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_prepare_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_PREPARE_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

void rr_net_prepare_ok_encode(const rr_net_txn_ref_t *m, uint8_t *out)
{
	rr_net_txn_ref_encode(m, out);
}

rr_status_t rr_net_prepare_ok_decode(const uint8_t *body, size_t len, rr_net_txn_ref_t *out)
{
	if (len != RR_NET_PREPARE_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	return rr_net_txn_ref_decode(body, len, out);
}

void rr_net_txn_id_make(uint32_t group_id, uint64_t index, uint8_t id[RR_NET_TXN_ID_BYTES])
{
	rr_put_le32(id, group_id);
	rr_put_le64(id + 4, index);
}

void rr_net_txn_id_split(const uint8_t id[RR_NET_TXN_ID_BYTES], uint32_t *group_id, uint64_t *index)
{
	*group_id = rr_get_le32(id);
	*index = rr_get_le64(id + 4);
}

void rr_net_commit_ok_encode(const rr_net_commit_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le64(out + 4, m->index);
}

rr_status_t rr_net_commit_ok_decode(const uint8_t *body, size_t len, rr_net_commit_ok_t *out)
{
	if (len != RR_NET_COMMIT_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->index = rr_get_le64(body + 4);
	return RR_OK;
}

void rr_net_rollback_ok_encode(uint32_t request_id, uint8_t *out)
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_rollback_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_ROLLBACK_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

void rr_net_publish_head_encode(const rr_net_publish_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	out[4] = m->mode;
	out[5] = m->ack;
	rr_put_le16(out + 6, m->count);
}

rr_status_t rr_net_publish_msg_encode(const char *topic, const rr_record_t *rec, uint8_t *out,
                                      size_t cap, size_t *len)
{
	size_t name_len = strnlen(topic, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (name_len == 0 || name_len > RR_NET_TOPIC_NAME_BYTES || cap < 1u + name_len) {
		return RR_ERR_INVALID;
	}

	size_t rec_len = 0;

	out[0] = (uint8_t) name_len;
	memcpy(out + 1, topic, name_len);

	rr_status_t st = rr_record_encode(rec, out + 1u + name_len, cap - 1u - name_len, &rec_len);

	if (st != RR_OK) {
		return RR_ERR_INVALID;
	}

	*len = 1u + name_len + rec_len;
	return RR_OK;
}

rr_status_t rr_net_publish_decode(const uint8_t *body, size_t len, rr_net_publish_t *out,
                                  rr_net_publish_iter_t *it)
{
	if (len < RR_NET_PUBLISH_FIXED) {
		return RR_ERR_CORRUPT;
	}

	uint16_t count = rr_get_le16(body + 6);

	if ((body[4] != RR_NET_PUBLISH_ALONE && body[4] != RR_NET_PUBLISH_IN_TXN) ||
	    (body[5] != RR_NET_ACK_COMMIT && body[5] != RR_NET_ACK_NONE) || count == 0 ||
	    count > RR_NET_PUBLISH_COUNT_MAX) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->mode = body[4];
	out->ack = body[5];
	out->count = count;
	it->in = body;
	it->len = len;
	it->pos = RR_NET_PUBLISH_FIXED;
	it->left = count;
	return RR_OK;
}

rr_status_t rr_net_publish_next(rr_net_publish_iter_t *it, rr_net_publish_msg_t *m)
{
	if (it->left == 0 || it->pos >= it->len) {
		return RR_ERR_CORRUPT;
	}

	size_t name_len = it->in[it->pos];

	if (name_len == 0 || name_len > RR_NET_TOPIC_NAME_BYTES || it->len - it->pos - 1u < name_len) {
		return RR_ERR_CORRUPT;
	}

	memcpy(m->topic, it->in + it->pos + 1u, name_len);
	m->topic[name_len] = '\0';

	size_t start = it->pos + 1u + name_len;
	size_t used = 0;

	if (rr_record_decode(it->in + start, it->len - start, &m->rec, &used) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	m->record_bytes = it->in + start;
	m->record_len = used;
	it->pos = start + used;
	it->left--;
	return RR_OK;
}

rr_status_t rr_net_publish_finish(const rr_net_publish_iter_t *it)
{
	return it->left == 0 && it->pos == it->len ? RR_OK : RR_ERR_CORRUPT;
}

void rr_net_publish_ok_encode(uint32_t request_id, const uint8_t *statuses, uint16_t count,
                              uint8_t *out, size_t *len)
{
	rr_put_le32(out, request_id);
	rr_put_le16(out + 4, count);
	rr_put_le16(out + 6, 0);
	memcpy(out + RR_NET_PUBLISH_OK_FIXED, statuses, count);
	*len = RR_NET_PUBLISH_OK_FIXED + count;
}

rr_status_t rr_net_publish_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                     uint8_t *statuses, uint16_t *count)
{
	if (len < RR_NET_PUBLISH_OK_FIXED || rr_get_le16(body + 6) != 0) {
		return RR_ERR_CORRUPT;
	}

	uint16_t n = rr_get_le16(body + 4);

	if (n > RR_NET_PUBLISH_COUNT_MAX || len != RR_NET_PUBLISH_OK_FIXED + (size_t) n) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	*count = n;
	memcpy(statuses, body + RR_NET_PUBLISH_OK_FIXED, n);
	return RR_OK;
}
