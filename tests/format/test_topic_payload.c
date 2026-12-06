/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/format/topic_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_topic_def_t good(void)
{
	rr_topic_def_t d;

	memset(&d, 0, sizeof(d));
	d.topic_id = 7;
	d.group_id = 3;
	d.partition_count = 4;
	d.encrypted = 1;
	d.max_message_bytes = 1u << 20;
	d.segment_bytes = 1ull << 30;
	d.retention_ms = 7ull * 86400ull * 1000ull;
	snprintf(d.name, sizeof(d.name), "orders.v1");
	return d;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_TOPIC_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_topic_def_t in = good();
	rr_topic_def_t out;

	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_TOPIC_PAYLOAD_FIXED_BYTES + strlen(in.name));
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.topic_id == 7 && out.partition_count == 4 && out.encrypted == 1);
	CHECK(out.max_message_bytes == (1u << 20) && out.segment_bytes == (1ull << 30));
	CHECK(out.retention_ms == 7ull * 86400ull * 1000ull);
	CHECK(strcmp(out.name, "orders.v1") == 0);

	in.encrypted = 0;
	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_OK && out.encrypted == 0);
	return 0;
}

static int test_longest_name(void)
{
	uint8_t buf[RR_TOPIC_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_topic_def_t in = good();
	rr_topic_def_t out;

	memset(in.name, 'a', RR_TOPIC_NAME_MAX - 1);
	in.name[RR_TOPIC_NAME_MAX - 1] = '\0';
	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_TOPIC_PAYLOAD_FIXED_BYTES + RR_TOPIC_NAME_MAX - 1u);
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_OK);
	CHECK(strlen(out.name) == RR_TOPIC_NAME_MAX - 1);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_TOPIC_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_topic_def_t d = good();

	d.topic_id = 0;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.partition_count = 0;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d.partition_count = RR_TOPIC_PARTITIONS_MAX + 1;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.encrypted = 2;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.max_message_bytes = 0;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d.max_message_bytes = RR_MESSAGE_HARD_MAX_BYTES + 1;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	d.segment_bytes = 0;
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d = good();
	snprintf(d.name, sizeof(d.name), "../x");
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	snprintf(d.name, sizeof(d.name), "__cursors");
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	d.name[0] = '\0';
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	memset(d.name, 'a', sizeof(d.name));
	CHECK(rr_topic_payload_encode(&d, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_TOPIC_PAYLOAD_MAX_BYTES];
	uint8_t bad[RR_TOPIC_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_topic_def_t in = good();
	rr_topic_def_t out;

	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_topic_payload_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 'x';
	CHECK(rr_topic_payload_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[0] = 3;
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[1] = 2;
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[3] = 1;
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[4] = bad[5] = bad[6] = bad[7] = 0;
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_TOPIC_PAYLOAD_FIXED_BYTES] = '/';
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = (uint8_t) (RR_TOPIC_NAME_MAX - 1);
	CHECK(rr_topic_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_attach_payload(void)
{
	uint8_t buf[RR_TOPIC_ATTACH_MAX_BYTES];
	size_t len = 0;
	rr_topic_def_t in = good();
	rr_topic_def_t out;

	CHECK(rr_topic_attach_encode(&in, buf, &len) == RR_ERR_INVALID);
	in.settings_version = 3;
	CHECK(rr_topic_attach_encode(&in, buf, &len) == RR_ERR_INVALID);
	in.ext_version = 4;
	CHECK(rr_topic_attach_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_topic_attach_decode(buf, len, &out) == RR_OK);
	CHECK(out.settings_version == 3 && out.ext_version == 4 && out.topic_id == 7);
	CHECK(strcmp(out.name, "orders.v1") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_topic_attach_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	buf[0] = 0;
	CHECK(rr_topic_attach_decode(buf, len, &out) == RR_ERR_CORRUPT);
	buf[0] = 3;
	buf[4] = 0;
	CHECK(rr_topic_attach_decode(buf, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_create_payload(void)
{
	uint8_t buf[RR_TOPIC_CREATE_MAX_BYTES];
	char group[RR_TOPIC_NAME_MAX];
	size_t len = 0;
	rr_topic_def_t in = good();
	rr_topic_def_t out;

	CHECK(rr_topic_create_encode(&in, "", buf, &len) == RR_OK);
	CHECK(rr_topic_create_decode(buf, len, &out, group) == RR_OK);
	CHECK(group[0] == '\0' && out.topic_id == 7 && out.group_id == 3);
	CHECK(rr_topic_create_encode(&in, "billing", buf, &len) == RR_OK);
	CHECK(rr_topic_create_decode(buf, len, &out, group) == RR_OK);
	CHECK(strcmp(group, "billing") == 0 && out.group_id == 3);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_topic_create_decode(buf, n, &out, group) == RR_ERR_CORRUPT);
	}

	buf[3] = '\0';
	CHECK(rr_topic_create_decode(buf, len, &out, group) == RR_ERR_CORRUPT);
	CHECK(rr_topic_create_encode(&in, "../x", buf, &len) == RR_ERR_INVALID);
	in.group_id = 0;
	CHECK(rr_topic_create_encode(&in, "", buf, &len) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	return test_round_trip() || test_longest_name() || test_encode_rejects() ||
	       test_decode_rejects() || test_create_payload() || test_attach_payload();
}
