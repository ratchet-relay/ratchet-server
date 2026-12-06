/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/format/alter_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_alter_t good(void)
{
	rr_alter_t a;

	memset(&a, 0, sizeof(a));
	a.topic_id = 7;
	a.expected_version = 3;
	a.mask = RR_ALTER_RETENTION | RR_ALTER_MAX_MESSAGE | RR_ALTER_SEGMENT;
	a.max_message_bytes = 4096;
	a.segment_bytes = 1u << 20;
	a.retention_ms = 86400000u;
	strcpy(a.name, "orders.eu");
	return a;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_ALTER_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_alter_t in = good();
	rr_alter_t out;

	CHECK(rr_alter_encode(&in, buf, &len) == RR_OK && len == RR_ALTER_HEAD_BYTES + 9u);
	CHECK(rr_alter_decode(buf, len, &out) == RR_OK);
	CHECK(out.topic_id == 7 && out.expected_version == 3 && out.mask == in.mask);
	CHECK(out.max_message_bytes == 4096 && out.segment_bytes == (1u << 20));
	CHECK(out.retention_ms == 86400000u && strcmp(out.name, "orders.eu") == 0);

	memset(&in, 0, sizeof(in));
	in.topic_id = 1;
	in.expected_version = 1;
	in.mask = RR_ALTER_RETENTION;
	strcpy(in.name, "t");
	CHECK(rr_alter_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_alter_decode(buf, len, &out) == RR_OK && out.retention_ms == 0);

	memset(in.name, 'a', RR_TOPIC_NAME_MAX - 1);
	in.name[RR_TOPIC_NAME_MAX - 1] = '\0';
	CHECK(rr_alter_encode(&in, buf, &len) == RR_OK && len == RR_ALTER_PAYLOAD_MAX_BYTES);
	CHECK(rr_alter_decode(buf, len, &out) == RR_OK && strcmp(out.name, in.name) == 0);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_ALTER_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_alter_t a = good();

	a.topic_id = 0;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.expected_version = 0;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.mask = 0;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.mask |= 8u;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.max_message_bytes = 0;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES + 1u;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.segment_bytes = 0;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.mask = RR_ALTER_RETENTION;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.mask = RR_ALTER_MAX_MESSAGE | RR_ALTER_SEGMENT;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.mask = RR_ALTER_RETENTION | RR_ALTER_SEGMENT;
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	a.name[0] = '\0';
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	strcpy(a.name, "bad/name");
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	a = good();
	memset(a.name, 'a', sizeof(a.name));
	CHECK(rr_alter_encode(&a, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_ALTER_PAYLOAD_MAX_BYTES + 1];
	uint8_t bad[RR_ALTER_PAYLOAD_MAX_BYTES + 1];
	size_t len = 0;
	rr_alter_t in = good();
	rr_alter_t out;

	CHECK(rr_alter_encode(&in, buf, &len) == RR_OK);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_alter_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_alter_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	for (size_t i = 0; i < 3; i++) {
		static const size_t at[3] = {0, 1, 2};

		memcpy(bad, buf, len);
		bad[at[i]] = (uint8_t) (bad[at[i]] + 1u);
		CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	memset(bad + 4, 0, 4);
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	memset(bad + 8, 0, 4);
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	memset(bad + 12, 0, 4);
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[12] = 0x0f;
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	memset(bad + 28, 0, 8);
	bad[12] = RR_ALTER_MAX_MESSAGE | RR_ALTER_SEGMENT;
	CHECK(rr_alter_decode(bad, len, &out) == RR_OK);
	bad[28] = 1;
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_ALTER_HEAD_BYTES] = '/';
	CHECK(rr_alter_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	return test_round_trip() || test_encode_rejects() || test_decode_rejects();
}
