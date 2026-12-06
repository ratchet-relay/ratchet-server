/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/config_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_round_trip(void)
{
	uint8_t buf[RR_CONFIG_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_config_change_t in;
	rr_config_change_t out;

	memset(&in, 0, sizeof(in));
	in.op = RR_CONFIG_ADD_NONVOTING;
	in.node_id = 4;
	in.port = 7443;
	snprintf(in.host, sizeof(in.host), "node4.example.org");
	CHECK(rr_config_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_CONFIG_PAYLOAD_FIXED_BYTES + strlen(in.host));
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.op == in.op && out.node_id == 4 && out.port == 7443);
	CHECK(strcmp(out.host, in.host) == 0 && !out.read_only);
	in.read_only = true;
	CHECK(rr_config_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_OK && out.read_only);
	CHECK(strcmp(out.host, in.host) == 0);

	memset(&in, 0, sizeof(in));
	in.op = RR_CONFIG_PROMOTE;
	in.node_id = 4;
	CHECK(rr_config_payload_encode(&in, buf, &len) == RR_OK &&
	      len == RR_CONFIG_PAYLOAD_FIXED_BYTES);
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_OK && out.op == RR_CONFIG_PROMOTE);
	in.op = RR_CONFIG_REMOVE;
	in.follows = 0x1122334455667788u;
	CHECK(rr_config_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_OK && out.op == RR_CONFIG_REMOVE);
	CHECK(out.follows == in.follows);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_CONFIG_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_config_change_t c;

	memset(&c, 0, sizeof(c));
	c.op = RR_CONFIG_ADD_NONVOTING;
	c.node_id = 2;
	c.port = 1;
	snprintf(c.host, sizeof(c.host), "h");
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_OK);

	c.node_id = 0;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.node_id = 2;
	c.port = 0;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.port = 1;
	c.host[0] = '\0';
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	snprintf(c.host, sizeof(c.host), "bad host");
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	snprintf(c.host, sizeof(c.host), "a\nb");
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);

	memset(c.host, 'a', RR_NODE_HOST_MAX);
	c.host[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_OK);

	/* A promote or a remove has no address and no flag. */
	snprintf(c.host, sizeof(c.host), "h");
	c.op = RR_CONFIG_PROMOTE;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.host[0] = '\0';
	c.port = 5;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.port = 0;
	c.read_only = true;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.read_only = false;
	c.op = (rr_config_op_t) 9;
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_CONFIG_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_config_change_t c;
	rr_config_change_t out;

	memset(&c, 0, sizeof(c));
	c.op = RR_CONFIG_ADD_NONVOTING;
	c.node_id = 3;
	c.port = 9;
	snprintf(c.host, sizeof(c.host), "abc");
	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_OK);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_config_payload_decode(buf, cut, &out) == RR_ERR_CORRUPT);
	}

	CHECK(rr_config_payload_decode(buf, len + 1, &out) == RR_ERR_CORRUPT);

	/* Every single bit flip of the fixed part is refused or decodes to a valid change. */
	for (size_t i = 0; i < RR_CONFIG_PAYLOAD_FIXED_BYTES; i++) {
		for (unsigned bit = 0; bit < 8; bit++) {
			uint8_t bad[RR_CONFIG_PAYLOAD_MAX_BYTES];

			memcpy(bad, buf, len);
			bad[i] ^= (uint8_t) (1u << bit);

			if (rr_config_payload_decode(bad, len, &out) == RR_OK) {
				CHECK(out.node_id > 0 && out.port > 0 && out.host[0] != '\0');
			}
		}
	}

	buf[0] = 2;
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);
	buf[0] = 1;
	buf[2] = 2;
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);
	buf[2] = 0;
	buf[3] = 1;
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);
	buf[3] = 0;

	/* A read-only flag on a promote is refused. */
	{
		rr_config_change_t p;

		memset(&p, 0, sizeof(p));
		p.op = RR_CONFIG_PROMOTE;
		p.node_id = 3;
		CHECK(rr_config_payload_encode(&p, buf, &len) == RR_OK);
		buf[2] = 1;
		CHECK(rr_config_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);
	}

	CHECK(rr_config_payload_encode(&c, buf, &len) == RR_OK);
	buf[4] = buf[5] = buf[6] = buf[7] = 0;
	CHECK(rr_config_payload_decode(buf, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_round_trip() != 0 || test_encode_rejects() != 0 || test_decode_rejects() != 0) {
		return 1;
	}

	puts("config_payload: ok");
	return 0;
}
