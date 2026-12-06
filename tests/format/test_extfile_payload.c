/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/extfile_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void make(rr_extfile_change_t *c, uint8_t op, const char *ext, const char *name,
                 uint32_t expected, const uint8_t *data, uint32_t len)
{
	memset(c, 0, sizeof(*c));
	c->op = op;
	c->expected_version = expected;
	snprintf(c->ext, sizeof(c->ext), "%s", ext);
	snprintf(c->name, sizeof(c->name), "%s", name);
	c->data = data;
	c->len = len;
}

static int test_names(void)
{
	char longest[RR_EXTFILE_NAME_MAX + 2];

	CHECK(rr_extfile_name_valid("schema-1.v2_a"));
	CHECK(!rr_extfile_name_valid("") && !rr_extfile_name_valid(".hidden"));
	CHECK(!rr_extfile_name_valid("Upper") && !rr_extfile_name_valid("a/b"));
	CHECK(!rr_extfile_name_valid("a b") && !rr_extfile_name_valid(".write.tmp"));

	memset(longest, 'a', sizeof(longest));
	longest[RR_EXTFILE_NAME_MAX] = '\0';
	CHECK(rr_extfile_name_valid(longest));
	longest[RR_EXTFILE_NAME_MAX] = 'a';
	longest[RR_EXTFILE_NAME_MAX + 1] = '\0';
	CHECK(!rr_extfile_name_valid(longest));
	return 0;
}

static int test_round_trip(void)
{
	static const uint8_t data[5] = {1, 2, 3, 4, 5};
	uint8_t buf[256];
	size_t len = 0;
	rr_extfile_change_t c;
	rr_extfile_change_t d;

	make(&c, RR_EXTFILE_OP_WRITE, "rr_protobuf", "schemas.v1", 7, data, sizeof(data));
	CHECK(rr_extfile_change_size(&c) == RR_EXTFILE_HEAD_BYTES + 11u + 10u + 5u);
	CHECK(rr_extfile_change_encode(&c, buf, &len) == RR_OK && len == rr_extfile_change_size(&c));
	CHECK(rr_extfile_change_decode(buf, len, &d) == RR_OK);
	CHECK(d.op == RR_EXTFILE_OP_WRITE && d.expected_version == 7 && d.len == 5);
	CHECK(strcmp(d.ext, "rr_protobuf") == 0 && strcmp(d.name, "schemas.v1") == 0);
	CHECK(memcmp(d.data, data, 5) == 0);

	make(&c, RR_EXTFILE_OP_REMOVE, "alpha", "x", 0, NULL, 0);
	CHECK(rr_extfile_change_encode(&c, buf, &len) == RR_OK);
	CHECK(rr_extfile_change_decode(buf, len, &d) == RR_OK && d.op == RR_EXTFILE_OP_REMOVE);
	CHECK(d.expected_version == 0 && d.data == NULL && d.len == 0);

	make(&c, RR_EXTFILE_OP_WRITE, "alpha", "empty", 3, NULL, 0);
	CHECK(rr_extfile_change_encode(&c, buf, &len) == RR_OK);
	CHECK(rr_extfile_change_decode(buf, len, &d) == RR_OK && d.len == 0);
	return 0;
}

static int test_bad_change(void)
{
	static const uint8_t data[2] = {1, 2};
	uint8_t buf[64];
	size_t len = 0;
	rr_extfile_change_t c;

	make(&c, 0, "alpha", "x", 0, NULL, 0);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID && rr_extfile_change_size(&c) == 0);
	make(&c, RR_EXTFILE_OP_WRITE, "Bad", "x", 0, NULL, 0);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID);
	make(&c, RR_EXTFILE_OP_WRITE, "alpha", ".x", 0, NULL, 0);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID);
	make(&c, RR_EXTFILE_OP_WRITE, "alpha", "x", 0, NULL, 2);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID);
	make(&c, RR_EXTFILE_OP_REMOVE, "alpha", "x", 1, data, 2);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID);
	make(&c, RR_EXTFILE_OP_WRITE, "alpha", "x", 0, data, RR_EXTFILE_MAX_BYTES + 1u);
	CHECK(rr_extfile_change_check(&c) == RR_ERR_INVALID);
	CHECK(rr_extfile_change_encode(&c, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_bad_bytes(void)
{
	static const uint8_t data[3] = {1, 2, 3};
	uint8_t buf[128];
	uint8_t bad[128];
	size_t len = 0;
	rr_extfile_change_t c;
	rr_extfile_change_t d;

	make(&c, RR_EXTFILE_OP_WRITE, "alpha", "file", 1, data, sizeof(data));
	CHECK(rr_extfile_change_encode(&c, buf, &len) == RR_OK);

	/* Every shorter input and one longer input are refused. */
	for (size_t n = 0; n < len; n++) {
		CHECK(rr_extfile_change_decode(buf, n, &d) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 0;
	CHECK(rr_extfile_change_decode(bad, len + 1u, &d) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[0] = 2;
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[1] = 9;
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[2] = 0;
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[3] = 0;
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	rr_put_le32(bad + 8, RR_EXTFILE_MAX_BYTES + 1u);
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);

	/* A name that is not valid is refused on decode too. */
	memcpy(bad, buf, len);
	bad[RR_EXTFILE_HEAD_BYTES] = 'A';
	CHECK(rr_extfile_change_decode(bad, len, &d) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_names() != 0 || test_round_trip() != 0 || test_bad_change() != 0 ||
	    test_bad_bytes() != 0) {
		return 1;
	}

	puts("extfile_payload: ok");
	return 0;
}
