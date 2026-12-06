/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"

rr_status_t rr_net_subscribe_encode(const rr_net_subscribe_t *m, uint8_t *out, size_t *len)
{
	size_t name_len = strnlen(m->name, RR_NET_SUB_NAME_BYTES + 1u);
	size_t topic_len = strnlen(m->topic, RR_NET_TOPIC_NAME_BYTES + 1u);

	if (name_len == 0 || name_len > RR_NET_SUB_NAME_BYTES || topic_len == 0 ||
	    topic_len > RR_NET_TOPIC_NAME_BYTES || m->flags != 0) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	out[4] = m->form;
	out[5] = m->start;
	out[6] = (uint8_t) name_len;
	out[7] = (uint8_t) topic_len;
	rr_put_le32(out + 8, m->batch_max_messages);
	rr_put_le32(out + 12, m->batch_max_bytes);
	rr_put_le16(out + 16, 0);
	rr_put_le16(out + 18, 0);
	memcpy(out + RR_NET_SUBSCRIBE_FIXED, m->name, name_len);
	memcpy(out + RR_NET_SUBSCRIBE_FIXED + name_len, m->topic, topic_len);
	*len = RR_NET_SUBSCRIBE_FIXED + name_len + topic_len;
	return RR_OK;
}

rr_status_t rr_net_subscribe_decode(const uint8_t *body, size_t len, rr_net_subscribe_t *out)
{
	if (len < RR_NET_SUBSCRIBE_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t name_len = body[6];
	size_t topic_len = body[7];

	if ((body[4] != RR_NET_SUB_MESSAGE && body[4] != RR_NET_SUB_BATCH) ||
	    (body[5] != RR_NET_START_RESUME && body[5] != RR_NET_START_EARLIEST &&
	     body[5] != RR_NET_START_LATEST) ||
	    name_len == 0 || name_len > RR_NET_SUB_NAME_BYTES || topic_len == 0 ||
	    topic_len > RR_NET_TOPIC_NAME_BYTES || rr_get_le16(body + 16) != 0 ||
	    rr_get_le16(body + 18) != 0 || len != RR_NET_SUBSCRIBE_FIXED + name_len + topic_len) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->flags = 0;
	out->form = body[4];
	out->start = body[5];
	out->batch_max_messages = rr_get_le32(body + 8);
	out->batch_max_bytes = rr_get_le32(body + 12);
	memcpy(out->name, body + RR_NET_SUBSCRIBE_FIXED, name_len);
	out->name[name_len] = '\0';
	memcpy(out->topic, body + RR_NET_SUBSCRIBE_FIXED + name_len, topic_len);
	out->topic[topic_len] = '\0';
	return RR_OK;
}

void rr_net_subscribe_ok_encode(const rr_net_subscribe_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->subscription_id);
	rr_put_le32(out + 8, m->generation);
	rr_put_le64(out + 12, m->cursor);
	rr_put_le32(out + 20, m->batch_max_messages);
	rr_put_le32(out + 24, m->batch_max_bytes);
	rr_put_le16(out + 28, m->flags);
	rr_put_le16(out + 30, 0);
}

rr_status_t rr_net_subscribe_ok_decode(const uint8_t *body, size_t len, rr_net_subscribe_ok_t *out)
{
	if (len != RR_NET_SUBSCRIBE_OK_BYTES || rr_get_le16(body + 28) != 0 ||
	    rr_get_le16(body + 30) != 0) {
		return RR_ERR_CORRUPT;
	}

	out->flags = 0;
	out->request_id = rr_get_le32(body);
	out->subscription_id = rr_get_le32(body + 4);
	out->generation = rr_get_le32(body + 8);
	out->cursor = rr_get_le64(body + 12);
	out->batch_max_messages = rr_get_le32(body + 20);
	out->batch_max_bytes = rr_get_le32(body + 24);
	return RR_OK;
}

void rr_net_ack_encode(const rr_net_ack_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->subscription_id);
	rr_put_le32(out + 8, m->generation);
	rr_put_le64(out + 12, m->sequence);
}

rr_status_t rr_net_ack_decode(const uint8_t *body, size_t len, rr_net_ack_t *out)
{
	if (len != RR_NET_ACK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->subscription_id = rr_get_le32(body + 4);
	out->generation = rr_get_le32(body + 8);
	out->sequence = rr_get_le64(body + 12);
	return RR_OK;
}

void rr_net_ping_encode(uint64_t token, uint8_t *out)
{
	rr_put_le64(out, token);
}

rr_status_t rr_net_ping_decode(const uint8_t *body, size_t len, uint64_t *token)
{
	if (len != RR_NET_PING_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*token = rr_get_le64(body);
	return RR_OK;
}

void rr_net_seek_encode(const rr_net_seek_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->subscription_id);
	out[8] = m->kind;
	out[9] = 0;
	rr_put_le16(out + 10, 0);
	rr_put_le64(out + 12, m->value);
}

rr_status_t rr_net_seek_decode(const uint8_t *body, size_t len, rr_net_seek_t *out)
{
	if (len != RR_NET_SEEK_BYTES || body[9] != 0 || rr_get_le16(body + 10) != 0 ||
	    (body[8] != RR_NET_SEEK_SEQUENCE && body[8] != RR_NET_SEEK_EARLIEST &&
	     body[8] != RR_NET_SEEK_LATEST && body[8] != RR_NET_SEEK_TIME)) {
		return RR_ERR_CORRUPT;
	}

	uint64_t value = rr_get_le64(body + 12);

	if ((body[8] == RR_NET_SEEK_EARLIEST || body[8] == RR_NET_SEEK_LATEST) && value != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->subscription_id = rr_get_le32(body + 4);
	out->kind = body[8];
	out->value = value;
	return RR_OK;
}

void rr_net_seek_ok_encode(const rr_net_seek_ok_t *m, uint8_t *out)
{
	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->generation);
	rr_put_le64(out + 8, m->cursor);
}

rr_status_t rr_net_seek_ok_decode(const uint8_t *body, size_t len, rr_net_seek_ok_t *out)
{
	if (len != RR_NET_SEEK_OK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->generation = rr_get_le32(body + 4);
	out->cursor = rr_get_le64(body + 8);
	return RR_OK;
}

/* A delivered record has no deltas: the sequence and the time are in the frame. */
static rr_status_t record_read(const uint8_t *in, size_t avail, rr_record_t *rec, size_t *used)
{
	if (rr_record_decode(in, avail, rec, used) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	if (rec->offset_delta != 0 || rec->seq_delta != 0 || rec->ts_delta_us != 0) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}

void rr_net_message_head_encode(const rr_net_message_t *m, uint8_t *out)
{
	rr_put_le32(out, m->subscription_id);
	rr_put_le32(out + 4, m->generation);
	out[8] = m->flags;
	out[9] = 0;
	rr_put_le16(out + 10, m->delivery_count);
	rr_put_le64(out + 12, m->sequence);
	rr_put_le64(out + 20, m->commit_time_us);
}

rr_status_t rr_net_message_decode(const uint8_t *body, size_t len, rr_net_message_t *out)
{
	if (len < RR_NET_MESSAGE_FIXED || body[9] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t used = 0;

	if (record_read(body + RR_NET_MESSAGE_FIXED, len - RR_NET_MESSAGE_FIXED, &out->rec, &used) !=
	        RR_OK ||
	    RR_NET_MESSAGE_FIXED + used != len) {
		return RR_ERR_CORRUPT;
	}

	out->subscription_id = rr_get_le32(body);
	out->generation = rr_get_le32(body + 4);
	out->flags = body[8];
	out->delivery_count = rr_get_le16(body + 10);
	out->sequence = rr_get_le64(body + 12);
	out->commit_time_us = rr_get_le64(body + 20);
	out->record_bytes = body + RR_NET_MESSAGE_FIXED;
	out->record_len = used;
	return RR_OK;
}

void rr_net_batch_head_encode(const rr_net_batch_t *m, uint8_t *out)
{
	rr_put_le32(out, m->subscription_id);
	rr_put_le32(out + 4, m->generation);
	out[8] = m->flags;
	out[9] = 0;
	rr_put_le16(out + 10, m->delivery_count);
	rr_put_le64(out + 12, m->first_sequence);
	rr_put_le32(out + 20, m->count);
}

void rr_net_batch_entry_head_encode(const rr_net_batch_entry_t *m, uint8_t *out)
{
	rr_put_le64(out, m->sequence);
	rr_put_le64(out + 8, m->commit_time_us);
	out[16] = m->flags;
	out[17] = 0;
}

rr_status_t rr_net_batch_decode(const uint8_t *body, size_t len, rr_net_batch_t *out,
                                rr_net_batch_iter_t *it)
{
	if (len < RR_NET_BATCH_FIXED || body[9] != 0) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(body + 20);

	if (count == 0 || count > RR_NET_BATCH_COUNT_MAX) {
		return RR_ERR_CORRUPT;
	}

	out->subscription_id = rr_get_le32(body);
	out->generation = rr_get_le32(body + 4);
	out->flags = body[8];
	out->delivery_count = rr_get_le16(body + 10);
	out->first_sequence = rr_get_le64(body + 12);
	out->count = count;
	it->in = body;
	it->len = len;
	it->pos = RR_NET_BATCH_FIXED;
	it->left = count;
	return RR_OK;
}

rr_status_t rr_net_batch_next(rr_net_batch_iter_t *it, rr_net_batch_entry_t *e)
{
	if (it->left == 0 || it->len - it->pos < RR_NET_BATCH_ENTRY_FIXED) {
		return RR_ERR_CORRUPT;
	}

	const uint8_t *p = it->in + it->pos;

	if (p[17] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t start = it->pos + RR_NET_BATCH_ENTRY_FIXED;
	size_t used = 0;

	if (record_read(it->in + start, it->len - start, &e->rec, &used) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	e->sequence = rr_get_le64(p);
	e->commit_time_us = rr_get_le64(p + 8);
	e->flags = p[16];
	e->record_bytes = it->in + start;
	e->record_len = used;
	it->pos = start + used;
	it->left--;
	return RR_OK;
}

rr_status_t rr_net_batch_finish(const rr_net_batch_iter_t *it)
{
	return it->left == 0 && it->pos == it->len ? RR_OK : RR_ERR_CORRUPT;
}
