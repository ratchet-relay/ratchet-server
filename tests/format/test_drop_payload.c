/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/drop_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_drop_t good(void)
{
	rr_drop_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = 7;
	strcpy(d.name, "orders.eu");
	return d;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_DROP_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_drop_t in = good();
	rr_drop_t out;

	CHECK(rr_drop_encode(&in, buf, &len) == RR_OK && len == RR_DROP_HEAD_BYTES + 9u);
	CHECK(rr_drop_decode(buf, len, &out) == RR_OK);
	CHECK(out.topic_id == 7 && strcmp(out.name, "orders.eu") == 0);

	memset(in.name, 'a', RR_TOPIC_NAME_MAX - 1);
	in.name[RR_TOPIC_NAME_MAX - 1] = '\0';
	CHECK(rr_drop_encode(&in, buf, &len) == RR_OK && len == RR_DROP_PAYLOAD_MAX_BYTES);
	CHECK(rr_drop_decode(buf, len, &out) == RR_OK && strcmp(out.name, in.name) == 0);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_DROP_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_drop_t d = good();

	d.topic_id = 0;
	CHECK(rr_drop_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.name[0] = '\0';
	CHECK(rr_drop_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	strcpy(d.name, "__cursors");
	CHECK(rr_drop_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	strcpy(d.name, "bad/name");
	CHECK(rr_drop_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	memset(d.name, 'a', sizeof(d.name));
	CHECK(rr_drop_encode(&d, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_DROP_PAYLOAD_MAX_BYTES + 1];
	uint8_t bad[RR_DROP_PAYLOAD_MAX_BYTES + 1];
	size_t len = 0;
	rr_drop_t in = good();
	rr_drop_t out;

	CHECK(rr_drop_encode(&in, buf, &len) == RR_OK);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_drop_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_drop_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	for (size_t i = 0; i < 3; i++) {
		static const size_t at[3] = {0, 1, 2};

		memcpy(bad, buf, len);
		bad[at[i]] = (uint8_t) (bad[at[i]] + 1u);
		CHECK(rr_drop_decode(bad, len, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	memset(bad + 4, 0, 4);
	CHECK(rr_drop_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_DROP_HEAD_BYTES] = '/';
	CHECK(rr_drop_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_DROP_HEAD_BYTES] = '\0';
	CHECK(rr_drop_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	return test_round_trip() || test_encode_rejects() || test_decode_rejects();
}
