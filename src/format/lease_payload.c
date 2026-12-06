/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/lease.h"

static int row_ok(uint8_t op, const rr_lease_row_t *r)
{
	if (r->topic_id == 0 || !rr_topic_name_valid(r->name) || r->owner_node == 0 ||
	    r->owner_node > INT32_MAX || r->owner_session == 0) {
		return 0;
	}

	if (r->fence > 1u) {
		return 0;
	}

	if (op == RR_LEASE_OP_RELEASE) {
		return r->expected_generation == 0 && r->fence == 0;
	}

	return r->fence != 0 ? r->expected_generation != UINT32_MAX : r->expected_generation == 0;
}

static int op_ok(uint8_t op)
{
	return op == RR_LEASE_OP_ASSIGN || op == RR_LEASE_OP_RELEASE;
}

rr_status_t rr_lease_head_encode(uint8_t op, uint32_t count, uint8_t *out)
{
	if (!op_ok(op) || count == 0 || count > RR_LEASE_ROWS_PER_ENTRY_MAX) {
		return RR_ERR_INVALID;
	}

	out[0] = RR_LEASE_PAYLOAD_VERSION;
	out[1] = op;
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, count);
	return RR_OK;
}

rr_status_t rr_lease_row_encode(uint8_t op, const rr_lease_row_t *r, uint8_t *out, size_t cap,
                                size_t *len)
{
	size_t name_len = strnlen(r->name, RR_TOPIC_NAME_MAX);

	if (!op_ok(op) || !row_ok(op, r) || name_len >= RR_TOPIC_NAME_MAX ||
	    cap < RR_LEASE_ROW_FIXED_BYTES + name_len) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, r->topic_id);
	rr_put_le32(out + 4, r->expected_generation);
	rr_put_le32(out + 8, r->owner_node);
	out[12] = (uint8_t) name_len;
	out[13] = r->fence;
	rr_put_le16(out + 14, 0);
	rr_put_le64(out + 16, r->owner_session);
	memcpy(out + RR_LEASE_ROW_FIXED_BYTES, r->name, name_len);
	*len = RR_LEASE_ROW_FIXED_BYTES + name_len;
	return RR_OK;
}

rr_status_t rr_lease_reader_open(const uint8_t *in, size_t len, rr_lease_reader_t *r)
{
	if (len < RR_LEASE_HEAD_BYTES || len > RR_LEASE_PAYLOAD_MAX_BYTES ||
	    in[0] != RR_LEASE_PAYLOAD_VERSION || rr_get_le16(in + 2) != 0 || !op_ok(in[1])) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(in + 4);

	if (count == 0 || count > RR_LEASE_ROWS_PER_ENTRY_MAX) {
		return RR_ERR_CORRUPT;
	}

	r->in = in;
	r->len = len;
	r->pos = RR_LEASE_HEAD_BYTES;
	r->op = in[1];
	r->count = count;
	r->left = count;
	return RR_OK;
}

rr_status_t rr_lease_reader_next(rr_lease_reader_t *r, rr_lease_row_t *out)
{
	if (r->left == 0 || r->len - r->pos < RR_LEASE_ROW_FIXED_BYTES) {
		return RR_ERR_CORRUPT;
	}

	const uint8_t *p = r->in + r->pos;
	size_t name_len = p[12];

	if (p[13] > 1u || rr_get_le16(p + 14) != 0 || name_len == 0 || name_len > RR_LEASE_NAME_MAX ||
	    r->len - r->pos - RR_LEASE_ROW_FIXED_BYTES < name_len) {
		return RR_ERR_CORRUPT;
	}

	rr_lease_row_t row;

	memset(&row, 0, sizeof(row));
	row.topic_id = rr_get_le32(p);
	row.expected_generation = rr_get_le32(p + 4);
	row.owner_node = rr_get_le32(p + 8);
	row.owner_session = rr_get_le64(p + 16);
	row.fence = p[13];
	memcpy(row.name, p + RR_LEASE_ROW_FIXED_BYTES, name_len);

	if (!row_ok(r->op, &row)) {
		return RR_ERR_CORRUPT;
	}

	*out = row;
	r->pos += RR_LEASE_ROW_FIXED_BYTES + name_len;
	r->left--;
	return RR_OK;
}

rr_status_t rr_lease_reader_finish(const rr_lease_reader_t *r)
{
	return r->left == 0 && r->pos == r->len ? RR_OK : RR_ERR_CORRUPT;
}
