/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/detach_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_detach_t good(void)
{
	rr_detach_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = 3;
	d.first_seq = 500;
	d.part_count = 3;
	d.floors[0] = 100;
	d.floors[1] = 0;
	d.floors[2] = 1ull << 40;
	return d;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_DETACH_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_detach_t in = good();
	rr_detach_t out;

	CHECK(rr_detach_encode(&in, buf, &len) == RR_OK && len == RR_DETACH_HEAD_BYTES + 24u);
	CHECK(rr_detach_decode(buf, len, &out) == RR_OK);
	CHECK(out.topic_id == 3 && out.first_seq == 500 && out.part_count == 3);
	CHECK(out.floors[0] == 100 && out.floors[1] == 0 && out.floors[2] == (1ull << 40));

	in.part_count = RR_TOPIC_PARTITIONS_MAX;
	CHECK(rr_detach_encode(&in, buf, &len) == RR_OK && len == RR_DETACH_PAYLOAD_MAX_BYTES);
	CHECK(rr_detach_decode(buf, len, &out) == RR_OK && out.part_count == RR_TOPIC_PARTITIONS_MAX);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_DETACH_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_detach_t d = good();

	d.topic_id = 0;
	CHECK(rr_detach_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.first_seq = 0;
	CHECK(rr_detach_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.part_count = 0;
	CHECK(rr_detach_encode(&d, buf, &len) == RR_ERR_INVALID);
	d.part_count = RR_TOPIC_PARTITIONS_MAX + 1;
	CHECK(rr_detach_encode(&d, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_DETACH_PAYLOAD_MAX_BYTES + 1];
	uint8_t bad[RR_DETACH_PAYLOAD_MAX_BYTES + 1];
	size_t len = 0;
	rr_detach_t in = good();
	rr_detach_t out;

	CHECK(rr_detach_encode(&in, buf, &len) == RR_OK);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_detach_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_detach_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	for (size_t i = 0; i < 4; i++) {
		static const size_t at[4] = {0, 1, 2, 20};

		memcpy(bad, buf, len);
		bad[at[i]] = (uint8_t) (bad[at[i]] + 1u);
		CHECK(rr_detach_decode(bad, len, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	memset(bad + 4, 0, 4);
	CHECK(rr_detach_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	memset(bad + 8, 0, 8);
	CHECK(rr_detach_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	memset(bad + 16, 0, 4);
	CHECK(rr_detach_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	return test_round_trip() || test_encode_rejects() || test_decode_rejects();
}
