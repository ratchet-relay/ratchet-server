/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/founding_payload.h"
#include "ratchet/format/txlog_entry.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void largest(rr_founding_t *f)
{
	memset(f, 0, sizeof(*f));
	f->base_index = 0x0102030405060708ull;

	for (uint8_t i = 0; i < RR_GROUP_MEMBERS_MAX; i++) {
		f->members.ids[i] = 0x7ffffff0u + i;
	}

	f->members.count = RR_GROUP_MEMBERS_MAX;
	f->members.voters = 0x8001;
}

static int test_round_trip(void)
{
	static uint8_t buf[RR_FOUNDING_MAX_BYTES];
	rr_founding_t f;
	rr_founding_t back;
	size_t len = 0;

	largest(&f);
	CHECK(rr_founding_encode(&f, buf, &len) == RR_OK && len == RR_FOUNDING_MAX_BYTES);
	CHECK(buf[0] == RR_FOUNDING_VERSION && buf[1] == 16 && buf[2] == 0 && buf[3] == 0);
	CHECK(rr_get_le64(buf + 4) == f.base_index && rr_get_le32(buf + 12) == 0x7ffffff0u);
	CHECK(buf[16] == 1 && buf[21] == 0);
	CHECK(rr_founding_decode(buf, len, &back) == RR_OK);
	CHECK(back.base_index == f.base_index && back.members.count == 16);
	CHECK(back.members.voters == f.members.voters);
	CHECK(memcmp(back.members.ids, f.members.ids, sizeof(f.members.ids)) == 0);

	/* One founder: the smallest list. */
	memset(&f, 0, sizeof(f));
	f.members.ids[0] = 1;
	f.members.count = 1;
	f.members.voters = 1;
	CHECK(rr_founding_encode(&f, buf, &len) == RR_OK && len == 17u);
	CHECK(rr_founding_decode(buf, len, &back) == RR_OK && back.members.ids[0] == 1);
	CHECK(rr_founding_decode(buf, len + 1u, &back) == RR_ERR_CORRUPT);
	return 0;
}

static int test_refused(void)
{
	static uint8_t buf[RR_FOUNDING_MAX_BYTES];
	static uint8_t copy[RR_FOUNDING_MAX_BYTES];
	rr_founding_t f;
	rr_founding_t back;
	size_t len = 0;

	/* The encoder refuses no member, no voter and ids out of order. */
	memset(&f, 0, sizeof(f));
	CHECK(rr_founding_encode(&f, buf, &len) == RR_ERR_INVALID);
	f.members.ids[0] = 1;
	f.members.count = 1;
	CHECK(rr_founding_encode(&f, buf, &len) == RR_ERR_INVALID);
	largest(&f);
	f.members.ids[3] = f.members.ids[2];
	CHECK(rr_founding_encode(&f, buf, &len) == RR_ERR_INVALID);

	largest(&f);
	CHECK(rr_founding_encode(&f, buf, &len) == RR_OK);

	/* Each damaged byte: version, count, reserved, member flag, id order, no voter left. */
	size_t damage[][2] = {
	    {0, 2}, {1, 17}, {1, 0}, {2, 1}, {3, 1}, {16, 2}, {17, 0xef},
	};

	for (size_t i = 0; i < sizeof(damage) / sizeof(damage[0]); i++) {
		memcpy(copy, buf, len);
		copy[damage[i][0]] = (uint8_t) damage[i][1];
		CHECK(rr_founding_decode(copy, len, &back) == RR_ERR_CORRUPT);
	}

	memcpy(copy, buf, len);
	copy[16] = 0;
	copy[16 + 15 * RR_GROUP_MEMBER_BYTES] = 0;
	CHECK(rr_founding_decode(copy, len, &back) == RR_ERR_CORRUPT);

	/* Every length but the right one. */
	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_founding_decode(buf, cut, &back) == RR_ERR_CORRUPT);
	}

	return 0;
}

/* The log entry decoder takes the FOUNDING_LIST kind and refuses the next one. */
static int test_entry_kind(void)
{
	uint8_t payload[RR_FOUNDING_MAX_BYTES];
	uint8_t body[RR_TXLOG_ENTRY_FIXED_BYTES + 17u];
	rr_founding_t f = {.members = {.ids = {1}, .count = 1, .voters = 1}};
	rr_txlog_entry_t e = {.kind = RR_TXLOG_FOUNDING_LIST, .payload = payload};
	rr_txlog_entry_t back;
	size_t len = 0;

	CHECK(rr_founding_encode(&f, payload, &len) == RR_OK && len == 17u);
	e.payload_len = (uint32_t) len;
	CHECK(rr_txlog_entry_body_len(&e) == sizeof(body));
	rr_txlog_entry_encode(&e, body);
	CHECK(rr_txlog_entry_decode(body, sizeof(body), &back) == RR_OK);
	CHECK(back.kind == RR_TXLOG_FOUNDING_LIST && back.payload_len == 17u);
	body[0] = RR_TXLOG_FOUNDING_LIST + 1u;
	CHECK(rr_txlog_entry_decode(body, sizeof(body), &back) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_round_trip() != 0 || test_refused() != 0 || test_entry_kind() != 0) {
		return 1;
	}

	printf("founding_payload: ok\n");
	return 0;
}
