/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/cursor.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_cursor_row_t row(uint32_t topic, const char *name, uint32_t gen, uint32_t expected,
                           uint64_t value)
{
	rr_cursor_row_t r;

	memset(&r, 0, sizeof(r));
	r.topic_id = topic;
	r.generation = gen;
	r.expected_generation = expected;
	r.value = value;
	snprintf(r.name, sizeof(r.name), "%s", name);
	return r;
}

static size_t build(uint8_t op, const rr_cursor_row_t *rows, uint32_t count, uint8_t *buf,
                    size_t cap)
{
	size_t len = RR_CURSOR_HEAD_BYTES;
	size_t n = 0;

	if (rr_cursor_head_encode(op, count, buf) != RR_OK) {
		return 0;
	}

	for (uint32_t i = 0; i < count; i++) {
		if (rr_cursor_row_encode(op, &rows[i], buf + len, cap - len, &n) != RR_OK) {
			return 0;
		}

		len += n;
	}

	return len;
}

static int test_update_round_trip(void)
{
	uint8_t buf[1024];
	rr_cursor_row_t rows[2] = {row(1, "billing", 3, 0, 900), row(2, "audit.v2", 0, 0, 0)};
	size_t len = build(RR_CURSOR_OP_UPDATE, rows, 2, buf, sizeof(buf));

	CHECK(len == RR_CURSOR_HEAD_BYTES + 2u * RR_CURSOR_ROW_FIXED_BYTES + 7u + 8u);

	rr_cursor_reader_t r;
	rr_cursor_row_t out;

	CHECK(rr_cursor_reader_open(buf, len, &r) == RR_OK);
	CHECK(r.op == RR_CURSOR_OP_UPDATE && r.count == 2);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_OK);
	CHECK(out.topic_id == 1 && out.generation == 3 && out.expected_generation == 0);
	CHECK(out.value == 900 && strcmp(out.name, "billing") == 0);
	CHECK(rr_cursor_reader_finish(&r) == RR_ERR_CORRUPT);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_OK);
	CHECK(out.topic_id == 2 && strcmp(out.name, "audit.v2") == 0 && out.value == 0);
	CHECK(rr_cursor_reader_finish(&r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_set_round_trip(void)
{
	uint8_t buf[256];
	rr_cursor_row_t rows[1] = {row(4, "etl", 8, 7, 12)};
	size_t len = build(RR_CURSOR_OP_SET, rows, 1, buf, sizeof(buf));

	CHECK(len > 0);

	rr_cursor_reader_t r;
	rr_cursor_row_t out;

	CHECK(rr_cursor_reader_open(buf, len, &r) == RR_OK && r.op == RR_CURSOR_OP_SET);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_OK);
	CHECK(out.generation == 8 && out.expected_generation == 7 && out.value == 12);
	CHECK(rr_cursor_reader_finish(&r) == RR_OK);

	/* A SET must hold the next generation, and has one row. */
	rr_cursor_row_t bad = row(4, "etl", 9, 7, 12);
	size_t n = 0;

	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_SET, &bad, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	bad = row(4, "etl", 1, 0, 12);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &bad, buf, sizeof(buf), &n) == RR_OK);
	bad = row(4, "etl", 1, 5, 12);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &bad, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	bad = row(4, "etl", 0, UINT32_MAX, 12);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_SET, &bad, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	CHECK(rr_cursor_head_encode(RR_CURSOR_OP_SET, 2, buf) == RR_ERR_INVALID);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[256];
	size_t n = 0;
	rr_cursor_row_t r = row(1, "ok", 0, 0, 1);

	CHECK(rr_cursor_head_encode(0, 1, buf) == RR_ERR_INVALID);
	CHECK(rr_cursor_head_encode(RR_CURSOR_OP_UPDATE, 0, buf) == RR_ERR_INVALID);
	CHECK(rr_cursor_head_encode(RR_CURSOR_OP_UPDATE, RR_CURSOR_ROWS_PER_ENTRY_MAX + 1u, buf) ==
	      RR_ERR_INVALID);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, buf, 4, &n) == RR_ERR_INVALID);

	r = row(0, "ok", 0, 0, 1);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "", 0, 0, 1);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "bad name", 0, 0, 1);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "__internal", 0, 0, 1);
	CHECK(rr_cursor_row_encode(RR_CURSOR_OP_UPDATE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	return 0;
}

static int test_malformed(void)
{
	uint8_t buf[1024];
	rr_cursor_row_t rows[2] = {row(1, "billing", 3, 0, 900), row(2, "audit", 1, 0, 5)};
	size_t len = build(RR_CURSOR_OP_UPDATE, rows, 2, buf, sizeof(buf));
	rr_cursor_reader_t r;
	rr_cursor_row_t out;

	/* Every shorter payload fails on the head or on a row. */
	for (size_t cut = 0; cut < len; cut++) {
		rr_status_t st = rr_cursor_reader_open(buf, cut, &r);

		for (uint32_t i = 0; st == RR_OK && i < r.count; i++) {
			st = rr_cursor_reader_next(&r, &out);
		}

		CHECK(st != RR_OK || rr_cursor_reader_finish(&r) != RR_OK);
	}

	CHECK(rr_cursor_reader_open(buf, len + 1, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_OK && rr_cursor_reader_next(&r, &out) == RR_OK);
	CHECK(rr_cursor_reader_finish(&r) == RR_ERR_CORRUPT);

	uint8_t copy[1024];

	memcpy(copy, buf, len);
	copy[0] = 2;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	copy[1] = 3;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	copy[2] = 1;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	rr_put_le32(copy + 4, 0);
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);
	rr_put_le32(copy + 4, RR_CURSOR_ROWS_PER_ENTRY_MAX + 1u);
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);

	/* A SET with two rows. */
	memcpy(copy, buf, len);
	copy[1] = RR_CURSOR_OP_SET;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_ERR_CORRUPT);

	/* Bad fields inside the first row: reserved bytes, name length, topic id, a name. */
	size_t row0 = RR_CURSOR_HEAD_BYTES;

	memcpy(copy, buf, len);
	copy[row0 + 21] = 1;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	copy[row0 + 20] = 0;
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	copy[row0 + 20] = (uint8_t) (RR_TOPIC_NAME_MAX - 1);
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	rr_put_le32(copy + row0, 0);
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	rr_put_le32(copy + row0 + 8, 4);
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	memcpy(copy, buf, len);
	copy[row0 + RR_CURSOR_ROW_FIXED_BYTES] = ' ';
	CHECK(rr_cursor_reader_open(copy, len, &r) == RR_OK);
	CHECK(rr_cursor_reader_next(&r, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_update_round_trip() != 0 || test_set_round_trip() != 0 || test_encode_rejects() != 0 ||
	    test_malformed() != 0) {
		return 1;
	}

	puts("cursor_payload: ok");
	return 0;
}
