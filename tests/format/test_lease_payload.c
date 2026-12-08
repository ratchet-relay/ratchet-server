/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/lease.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_lease_row_t row(uint32_t topic, const char *name, uint32_t expected, uint32_t node,
                          uint64_t session)
{
	rr_lease_row_t r;

	memset(&r, 0, sizeof(r));
	r.topic_id = topic;
	r.expected_generation = expected;
	r.owner_node = node;
	r.owner_session = session;
	snprintf(r.name, sizeof(r.name), "%s", name);
	return r;
}

/* An ASSIGN row with the fence flag: it names the generation that it bumps. */
static rr_lease_row_t frow(uint32_t topic, const char *name, uint32_t expected, uint32_t node,
                           uint64_t session)
{
	rr_lease_row_t r = row(topic, name, expected, node, session);

	r.fence = 1;
	return r;
}

static size_t build(uint8_t op, const rr_lease_row_t *rows, uint32_t count, uint8_t *buf,
                    size_t cap)
{
	size_t len = RR_LEASE_HEAD_BYTES;
	size_t n = 0;

	if (rr_lease_head_encode(op, count, buf) != RR_OK) {
		return 0;
	}

	for (uint32_t i = 0; i < count; i++) {
		if (rr_lease_row_encode(op, &rows[i], buf + len, cap - len, &n) != RR_OK) {
			return 0;
		}

		len += n;
	}

	return len;
}

static int test_round_trip(void)
{
	uint8_t buf[1024];
	rr_lease_row_t rows[2] = {frow(1, "billing", 3, 2, 77), row(2, "audit.v2", 0, 2147483647, 9)};
	size_t len = build(RR_LEASE_OP_ASSIGN, rows, 2, buf, sizeof(buf));

	CHECK(len == RR_LEASE_HEAD_BYTES + 2u * RR_LEASE_ROW_FIXED_BYTES + 7u + 8u);

	rr_lease_reader_t r;
	rr_lease_row_t out;

	CHECK(rr_lease_reader_open(buf, len, &r) == RR_OK);
	CHECK(r.op == RR_LEASE_OP_ASSIGN && r.count == 2);
	CHECK(rr_lease_reader_next(&r, &out) == RR_OK);
	CHECK(out.topic_id == 1 && out.expected_generation == 3 && out.owner_node == 2);
	CHECK(out.owner_session == 77 && strcmp(out.name, "billing") == 0 && out.fence == 1);
	CHECK(rr_lease_reader_finish(&r) == RR_ERR_CORRUPT);
	CHECK(rr_lease_reader_next(&r, &out) == RR_OK);
	CHECK(out.owner_node == 2147483647 && strcmp(out.name, "audit.v2") == 0 && out.fence == 0);
	CHECK(rr_lease_reader_finish(&r) == RR_OK);
	CHECK(rr_lease_reader_next(&r, &out) == RR_ERR_CORRUPT);

	rr_lease_row_t rel = row(4, "etl", 0, 3, 12);

	len = build(RR_LEASE_OP_RELEASE, &rel, 1, buf, sizeof(buf));
	CHECK(len > 0);
	CHECK(rr_lease_reader_open(buf, len, &r) == RR_OK && r.op == RR_LEASE_OP_RELEASE);
	CHECK(rr_lease_reader_next(&r, &out) == RR_OK && out.owner_session == 12);
	CHECK(out.fence == 0 && out.expected_generation == 0);
	CHECK(rr_lease_reader_finish(&r) == RR_OK);

	rel = frow(4, "etl", 6, 3, 12);
	len = build(RR_LEASE_OP_RELEASE, &rel, 1, buf, sizeof(buf));
	CHECK(len > 0);
	CHECK(rr_lease_reader_open(buf, len, &r) == RR_OK && r.op == RR_LEASE_OP_RELEASE);
	CHECK(rr_lease_reader_next(&r, &out) == RR_OK && out.owner_session == 12);
	CHECK(out.fence == 1 && out.expected_generation == 6);
	CHECK(rr_lease_reader_finish(&r) == RR_OK);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[256];
	size_t n = 0;
	rr_lease_row_t r = row(1, "ok", 0, 1, 1);

	CHECK(rr_lease_head_encode(0, 1, buf) == RR_ERR_INVALID);
	CHECK(rr_lease_head_encode(3, 1, buf) == RR_ERR_INVALID);
	CHECK(rr_lease_head_encode(RR_LEASE_OP_ASSIGN, 0, buf) == RR_ERR_INVALID);
	CHECK(rr_lease_head_encode(RR_LEASE_OP_ASSIGN, RR_LEASE_ROWS_PER_ENTRY_MAX + 1u, buf) ==
	      RR_ERR_INVALID);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, 4, &n) == RR_ERR_INVALID);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_OK);

	r = row(0, "ok", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 0, 0, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 0, 2147483648u, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 0, 1, 0);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "bad name", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "__internal", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);

	/* The generation rules: a fence needs room to bump and a generation to name, no fence needs 0.
	 */
	r = frow(1, "ok", UINT32_MAX, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = frow(1, "ok", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_OK);
	r = row(1, "ok", 3, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = frow(1, "ok", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_RELEASE, &r, buf, sizeof(buf), &n) == RR_OK);
	r = frow(1, "ok", UINT32_MAX, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_RELEASE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 0, 1, 1);
	r.fence = 2;
	CHECK(rr_lease_row_encode(RR_LEASE_OP_ASSIGN, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 5, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_RELEASE, &r, buf, sizeof(buf), &n) == RR_ERR_INVALID);
	r = row(1, "ok", 0, 1, 1);
	CHECK(rr_lease_row_encode(RR_LEASE_OP_RELEASE, &r, buf, sizeof(buf), &n) == RR_OK);
	return 0;
}

/* Every damaged payload is refused, and so is every cut of a good one. */
static int test_malformed(void)
{
	uint8_t buf[1024];
	uint8_t bad[1024];
	rr_lease_row_t rows[2] = {frow(1, "billing", 3, 2, 77), row(2, "audit", 0, 4, 9)};
	size_t len = build(RR_LEASE_OP_ASSIGN, rows, 2, buf, sizeof(buf));
	rr_lease_reader_t r;
	rr_lease_row_t out;

	CHECK(len > 0);

	for (size_t cut = 0; cut < len; cut++) {
		int ok = rr_lease_reader_open(buf, cut, &r) == RR_OK;

		for (int i = 0; ok && i < 2; i++) {
			ok = rr_lease_reader_next(&r, &out) == RR_OK;
		}

		CHECK(!ok || rr_lease_reader_finish(&r) != RR_OK);
	}

	/* A trailing byte. */
	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_lease_reader_open(bad, len + 1u, &r) == RR_OK);
	CHECK(rr_lease_reader_next(&r, &out) == RR_OK && rr_lease_reader_next(&r, &out) == RR_OK);
	CHECK(rr_lease_reader_finish(&r) == RR_ERR_CORRUPT);

	/* Header: version, operation, reserved, count. */
	memcpy(bad, buf, len);
	bad[0] = 2;
	CHECK(rr_lease_reader_open(bad, len, &r) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[1] = 9;
	CHECK(rr_lease_reader_open(bad, len, &r) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[2] = 1;
	CHECK(rr_lease_reader_open(bad, len, &r) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	rr_put_le32(bad + 4, 0);
	CHECK(rr_lease_reader_open(bad, len, &r) == RR_ERR_CORRUPT);
	rr_put_le32(bad + 4, RR_LEASE_ROWS_PER_ENTRY_MAX + 1u);
	CHECK(rr_lease_reader_open(bad, len, &r) == RR_ERR_CORRUPT);

	/* A row: reserved bytes, name length, owner, session, topic id. */
	size_t first = RR_LEASE_HEAD_BYTES;

	for (int field = 0; field < 7; field++) {
		memcpy(bad, buf, len);

		switch (field) {
			case 0:
				bad[first + 13] = 2;
				break;
			case 1:
				bad[first + 14] = 1;
				break;
			case 2:
				bad[first + 12] = 0;
				break;
			case 3:
				rr_put_le32(bad + first + 8, 0);
				break;
			case 4:
				rr_put_le64(bad + first + 16, 0);
				break;
			case 5:
				rr_put_le32(bad + first, 0);
				break;
			default:
				rr_put_le32(bad + first + 8, 0x80000000u);
				break;
		}

		CHECK(rr_lease_reader_open(bad, len, &r) == RR_OK);
		CHECK(rr_lease_reader_next(&r, &out) == RR_ERR_CORRUPT);
	}

	/* A RELEASE row with an expected generation and no fence. */
	rr_lease_row_t rel = row(4, "etl", 0, 3, 12);

	len = build(RR_LEASE_OP_RELEASE, &rel, 1, buf, sizeof(buf));
	rr_put_le32(buf + RR_LEASE_HEAD_BYTES + 4, 1);
	CHECK(rr_lease_reader_open(buf, len, &r) == RR_OK);
	CHECK(rr_lease_reader_next(&r, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_round_trip() != 0 || test_encode_rejects() != 0 || test_malformed() != 0) {
		return 1;
	}

	puts("lease_payload: ok");
	return 0;
}
