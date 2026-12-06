/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/ext_payload.h"
#include "ratchet/format/topic_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void add_row(rr_ext_change_t *c, const char *name, uint8_t flags, const uint8_t *blob,
                    uint32_t len)
{
	rr_ext_row_t *r = &c->rows[c->count++];

	memset(r, 0, sizeof(*r));
	snprintf(r->ext.name, sizeof(r->ext.name), "%s", name);
	r->ext.flags = flags;
	r->blob = blob;
	r->blob_len = len;
}

static rr_ext_change_t good(void)
{
	static const uint8_t blob[5] = {1, 2, 3, 4, 5};
	rr_ext_change_t c;

	memset(&c, 0, sizeof(c));
	c.topic_id = 7;
	c.expected_version = 3;
	snprintf(c.topic_name, sizeof(c.topic_name), "orders.eu");
	add_row(&c, "rr_protobuf", RR_TOPIC_EXT_APPLY_HOOKS, blob, sizeof(blob));
	add_row(&c, "stats", RR_TOPIC_EXT_KEEP_BLOB, NULL, 0);
	return c;
}

static int test_names(void)
{
	CHECK(rr_ext_name_valid("rr_protobuf") && rr_ext_name_valid("a") && rr_ext_name_valid("x9_"));
	CHECK(!rr_ext_name_valid("") && !rr_ext_name_valid("Upper") && !rr_ext_name_valid("a-b"));
	CHECK(!rr_ext_name_valid("a b") && !rr_ext_name_valid("a/b"));

	char longest[RR_EXT_NAME_BYTES];

	memset(longest, 'a', sizeof(longest));
	longest[sizeof(longest) - 1] = '\0';
	CHECK(rr_ext_name_valid(longest));
	memset(longest, 'a', sizeof(longest));
	CHECK(!rr_ext_name_valid(longest));
	return 0;
}

static int test_round_trip(void)
{
	rr_ext_change_t in = good();
	rr_ext_change_t out;
	uint8_t buf[256];
	size_t len = 0;

	CHECK(rr_ext_change_size(&in) ==
	      RR_EXT_HEAD_BYTES + 9u + 2u * RR_EXT_ROW_BYTES + 11u + 5u + 5u + 0u);
	CHECK(rr_ext_change_encode(&in, buf, &len) == RR_OK && len == rr_ext_change_size(&in));
	CHECK(rr_ext_change_decode(buf, len, &out) == RR_OK);
	CHECK(out.topic_id == 7 && out.expected_version == 3 && out.count == 2);
	CHECK(strcmp(out.topic_name, "orders.eu") == 0);
	CHECK(strcmp(out.rows[0].ext.name, "rr_protobuf") == 0 && out.rows[0].ext.flags == 1);
	CHECK(out.rows[0].blob_len == 5 && memcmp(out.rows[0].blob, in.rows[0].blob, 5) == 0);
	CHECK(strcmp(out.rows[1].ext.name, "stats") == 0 && out.rows[1].ext.flags == 2);
	CHECK(out.rows[1].blob == NULL && out.rows[1].blob_len == 0);

	/* An empty set is a valid change: it disables every extension. */
	in.count = 0;
	CHECK(rr_ext_change_encode(&in, buf, &len) == RR_OK && len == RR_EXT_HEAD_BYTES + 9u);
	CHECK(rr_ext_change_decode(buf, len, &out) == RR_OK && out.count == 0);
	return 0;
}

static int test_check_rejects(void)
{
	uint8_t buf[256];
	size_t len = 0;
	rr_ext_change_t c = good();

	c.topic_id = 0;
	CHECK(rr_ext_change_encode(&c, buf, &len) == RR_ERR_INVALID && rr_ext_change_size(&c) == 0);
	c = good();
	c.expected_version = 0;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	snprintf(c.topic_name, sizeof(c.topic_name), "a/b");
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	snprintf(c.rows[1].ext.name, sizeof(c.rows[1].ext.name), "rr_protobuf");
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	snprintf(c.rows[1].ext.name, sizeof(c.rows[1].ext.name), "Bad");
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	c.rows[1].ext.flags = 4;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	c.rows[0].ext.flags |= RR_TOPIC_EXT_KEEP_BLOB;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	c.rows[0].blob = NULL;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	c = good();
	c.count = RR_TOPIC_EXTS_MAX + 1u;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);

	/* One blob byte above the cap. */
	static uint8_t big[RR_EXT_BLOB_MAX_BYTES + 1u];

	c = good();
	c.rows[0].blob = big;
	c.rows[0].blob_len = RR_EXT_BLOB_MAX_BYTES;
	CHECK(rr_ext_change_check(&c) == RR_OK);
	c.rows[0].blob_len = RR_EXT_BLOB_MAX_BYTES + 1u;
	CHECK(rr_ext_change_check(&c) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	rr_ext_change_t in = good();
	rr_ext_change_t out;
	uint8_t buf[256];
	uint8_t bad[256];
	size_t len = 0;

	CHECK(rr_ext_change_encode(&in, buf, &len) == RR_OK);

	/* Every cut is refused, and so is a byte more. */
	for (size_t n = 0; n < len; n++) {
		CHECK(rr_ext_change_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_ext_change_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	/* Version, count, reserved bytes and a row's reserved bytes. */
	memcpy(bad, buf, len);
	bad[0] = 9;
	CHECK(rr_ext_change_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[1] = RR_TOPIC_EXTS_MAX + 1u;
	CHECK(rr_ext_change_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[2] = 1;
	CHECK(rr_ext_change_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[RR_EXT_HEAD_BYTES + 9u + 2u] = 1;
	CHECK(rr_ext_change_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_topic_create_exts(void)
{
	rr_topic_def_t in;
	rr_topic_def_t out;
	uint8_t buf[RR_TOPIC_PAYLOAD_MAX_BYTES];
	size_t len = 0;

	memset(&in, 0, sizeof(in));
	in.topic_id = 4;
	in.group_id = 1;
	in.partition_count = 2;
	in.max_message_bytes = 1024;
	in.segment_bytes = 1u << 20;
	snprintf(in.name, sizeof(in.name), "orders");
	in.ext_count = 2;
	snprintf(in.exts[0].name, sizeof(in.exts[0].name), "rr_protobuf");
	in.exts[0].flags = RR_TOPIC_EXT_APPLY_HOOKS;
	snprintf(in.exts[1].name, sizeof(in.exts[1].name), "stats");

	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_OK && out.ext_count == 2);
	CHECK(strcmp(out.exts[0].name, "rr_protobuf") == 0 && out.exts[0].flags == 1);
	CHECK(strcmp(out.exts[1].name, "stats") == 0 && out.exts[1].flags == 0);
	CHECK(out.ext_version == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_topic_payload_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	buf[len] = 0;
	CHECK(rr_topic_payload_decode(buf, len + 1, &out) == RR_ERR_CORRUPT);

	/* A repeated name and a count above the limit are refused at encode and at decode. */
	snprintf(in.exts[1].name, sizeof(in.exts[1].name), "rr_protobuf");
	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_ERR_INVALID);
	snprintf(in.exts[1].name, sizeof(in.exts[1].name), "stats");
	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK);
	buf[3] = RR_TOPIC_EXTS_MAX + 1u;
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);

	/* The largest payload fits the constant. */
	memset(&in.exts, 0, sizeof(in.exts));
	in.ext_count = RR_TOPIC_EXTS_MAX;

	for (size_t i = 0; i < RR_TOPIC_EXTS_MAX; i++) {
		memset(in.exts[i].name, 'a' + (int) i, RR_EXT_NAME_BYTES - 1u);
	}

	memset(in.name, 'n', RR_TOPIC_NAME_MAX - 1u);
	in.name[RR_TOPIC_NAME_MAX - 1u] = '\0';
	CHECK(rr_topic_payload_encode(&in, buf, &len) == RR_OK && len == RR_TOPIC_PAYLOAD_MAX_BYTES);
	CHECK(rr_topic_payload_decode(buf, len, &out) == RR_OK && out.ext_count == RR_TOPIC_EXTS_MAX);
	return 0;
}

int main(void)
{
	if (test_names() != 0 || test_round_trip() != 0 || test_check_rejects() != 0 ||
	    test_decode_rejects() != 0 || test_topic_create_exts() != 0) {
		return 1;
	}

	puts("ext_payload: ok");
	return 0;
}
