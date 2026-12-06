/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/cursor.h"

static int row_ok(uint8_t op, const rr_cursor_row_t *r)
{
	if (r->topic_id == 0 || !rr_topic_name_valid(r->name)) {
		return 0;
	}

	if (op == RR_CURSOR_OP_UPDATE) {
		return r->expected_generation == 0;
	}

	return r->expected_generation != UINT32_MAX && r->generation == r->expected_generation + 1u;
}

rr_status_t rr_cursor_head_encode(uint8_t op, uint32_t count, uint8_t *out)
{
	if ((op != RR_CURSOR_OP_UPDATE && op != RR_CURSOR_OP_SET) || count == 0 ||
	    count > RR_CURSOR_ROWS_PER_ENTRY_MAX || (op == RR_CURSOR_OP_SET && count != 1)) {
		return RR_ERR_INVALID;
	}

	out[0] = RR_CURSOR_PAYLOAD_VERSION;
	out[1] = op;
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, count);
	return RR_OK;
}

rr_status_t rr_cursor_row_encode(uint8_t op, const rr_cursor_row_t *r, uint8_t *out, size_t cap,
                                 size_t *len)
{
	size_t name_len = strnlen(r->name, RR_TOPIC_NAME_MAX);

	if ((op != RR_CURSOR_OP_UPDATE && op != RR_CURSOR_OP_SET) || !row_ok(op, r) ||
	    name_len >= RR_TOPIC_NAME_MAX || cap < RR_CURSOR_ROW_FIXED_BYTES + name_len) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, r->topic_id);
	rr_put_le32(out + 4, r->generation);
	rr_put_le32(out + 8, r->expected_generation);
	rr_put_le64(out + 12, r->value);
	out[20] = (uint8_t) name_len;
	out[21] = 0;
	rr_put_le16(out + 22, 0);
	memcpy(out + RR_CURSOR_ROW_FIXED_BYTES, r->name, name_len);
	*len = RR_CURSOR_ROW_FIXED_BYTES + name_len;
	return RR_OK;
}

rr_status_t rr_cursor_reader_open(const uint8_t *in, size_t len, rr_cursor_reader_t *r)
{
	if (len < RR_CURSOR_HEAD_BYTES || len > RR_CURSOR_PAYLOAD_MAX_BYTES ||
	    in[0] != RR_CURSOR_PAYLOAD_VERSION || rr_get_le16(in + 2) != 0 ||
	    (in[1] != RR_CURSOR_OP_UPDATE && in[1] != RR_CURSOR_OP_SET)) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(in + 4);

	if (count == 0 || count > RR_CURSOR_ROWS_PER_ENTRY_MAX ||
	    (in[1] == RR_CURSOR_OP_SET && count != 1)) {
		return RR_ERR_CORRUPT;
	}

	r->in = in;
	r->len = len;
	r->pos = RR_CURSOR_HEAD_BYTES;
	r->op = in[1];
	r->count = count;
	r->left = count;
	return RR_OK;
}

rr_status_t rr_cursor_reader_next(rr_cursor_reader_t *r, rr_cursor_row_t *out)
{
	if (r->left == 0 || r->len - r->pos < RR_CURSOR_ROW_FIXED_BYTES) {
		return RR_ERR_CORRUPT;
	}

	const uint8_t *p = r->in + r->pos;
	size_t name_len = p[20];

	if (p[21] != 0 || rr_get_le16(p + 22) != 0 || name_len == 0 || name_len > RR_CURSOR_NAME_MAX ||
	    r->len - r->pos - RR_CURSOR_ROW_FIXED_BYTES < name_len) {
		return RR_ERR_CORRUPT;
	}

	rr_cursor_row_t row;

	memset(&row, 0, sizeof(row));
	row.topic_id = rr_get_le32(p);
	row.generation = rr_get_le32(p + 4);
	row.expected_generation = rr_get_le32(p + 8);
	row.value = rr_get_le64(p + 12);
	memcpy(row.name, p + RR_CURSOR_ROW_FIXED_BYTES, name_len);

	if (!row_ok(r->op, &row)) {
		return RR_ERR_CORRUPT;
	}

	*out = row;
	r->pos += RR_CURSOR_ROW_FIXED_BYTES + name_len;
	r->left--;
	return RR_OK;
}

rr_status_t rr_cursor_reader_finish(const rr_cursor_reader_t *r)
{
	return r->left == 0 && r->pos == r->len ? RR_OK : RR_ERR_CORRUPT;
}
