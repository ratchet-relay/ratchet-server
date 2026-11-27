#include <stdio.h>
#include <string.h>

#include "format/acl.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_acl_change_t good(void)
{
	rr_acl_change_t c;

	memset(&c, 0, sizeof(c));
	c.op = RR_ACL_OP_ADD;
	c.expected_version = 9;
	c.rule.actions = RR_ACL_PUBLISH | RR_ACL_CONSUME;
	snprintf(c.rule.principal, sizeof(c.rule.principal), "spiffe://org/payments/*");
	snprintf(c.rule.topic, sizeof(c.rule.topic), "orders.*");
	return c;
}

static int test_pattern_valid(void)
{
	char longest[RR_ACL_PATTERN_BYTES + 1];

	CHECK(rr_acl_pattern_valid("*"));
	CHECK(rr_acl_pattern_valid("orders"));
	CHECK(rr_acl_pattern_valid("spiffe://org/a/*"));
	CHECK(!rr_acl_pattern_valid(""));
	CHECK(!rr_acl_pattern_valid("a*b"));
	CHECK(!rr_acl_pattern_valid("**"));
	CHECK(!rr_acl_pattern_valid("a b"));
	CHECK(!rr_acl_pattern_valid("a\tb"));
	CHECK(!rr_acl_pattern_valid("caf\xc3\xa9"));

	memset(longest, 'a', RR_ACL_PATTERN_MAX);
	longest[RR_ACL_PATTERN_MAX] = '\0';
	CHECK(rr_acl_pattern_valid(longest));
	memset(longest, 'a', sizeof(longest));
	CHECK(!rr_acl_pattern_valid(longest));
	return 0;
}

static int test_pattern_match(void)
{
	CHECK(rr_acl_pattern_match("orders", "orders"));
	CHECK(!rr_acl_pattern_match("orders", "orders2"));
	CHECK(!rr_acl_pattern_match("orders", "order"));
	CHECK(rr_acl_pattern_match("*", "anything"));
	CHECK(rr_acl_pattern_match("*", "*"));
	CHECK(rr_acl_pattern_match("orders.*", "orders.v1"));
	CHECK(rr_acl_pattern_match("orders.*", "orders."));
	CHECK(!rr_acl_pattern_match("orders.*", "orders"));
	CHECK(!rr_acl_pattern_match("orders.*", "order"));
	CHECK(!rr_acl_pattern_match("orders.*", "*"));
	CHECK(!rr_acl_pattern_match("spiffe://org/pay*", "spiffe://org/other"));
	return 0;
}

static int test_rule_check(void)
{
	rr_acl_change_t c = good();

	CHECK(rr_acl_rule_check(&c.rule) == RR_OK);
	c.rule.actions = 0;
	CHECK(rr_acl_rule_check(&c.rule) == RR_ERR_INVALID);
	c.rule.actions = 8;
	CHECK(rr_acl_rule_check(&c.rule) == RR_ERR_INVALID);
	c.rule.actions = RR_ACL_ACTIONS_ALL;
	CHECK(rr_acl_rule_check(&c.rule) == RR_OK);
	c.rule.topic[0] = '\0';
	CHECK(rr_acl_rule_check(&c.rule) == RR_ERR_INVALID);
	return 0;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_ACL_PAYLOAD_FIXED_BYTES + strlen(in.rule.principal) + strlen(in.rule.topic));
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.op == RR_ACL_OP_ADD && out.expected_version == 9);
	CHECK(out.rule.actions == (RR_ACL_PUBLISH | RR_ACL_CONSUME));
	CHECK(strcmp(out.rule.principal, "spiffe://org/payments/*") == 0);
	CHECK(strcmp(out.rule.topic, "orders.*") == 0);

	in.op = RR_ACL_OP_REMOVE;
	in.expected_version = UINT64_MAX;
	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.op == RR_ACL_OP_REMOVE && out.expected_version == UINT64_MAX);
	return 0;
}

static int test_longest(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	memset(in.rule.principal, 'p', RR_ACL_PATTERN_MAX);
	in.rule.principal[RR_ACL_PATTERN_MAX] = '\0';
	memset(in.rule.topic, 't', RR_ACL_PATTERN_MAX);
	in.rule.topic[RR_ACL_PATTERN_MAX] = '\0';
	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK && len == RR_ACL_PAYLOAD_MAX_BYTES);
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK);
	CHECK(strlen(out.rule.principal) == RR_ACL_PATTERN_MAX);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t c = good();

	c.op = 0;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.op = 3;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	c.rule.actions = 0;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	memset(c.rule.principal, 'a', sizeof(c.rule.principal));
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	uint8_t bad[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_acl_payload_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	bad[len] = 'x';
	CHECK(rr_acl_payload_decode(bad, len + 1, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[0] = 2;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[1] = 0;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = 0;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = 8;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[3] = 1;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[5] = 2;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_ACL_PAYLOAD_FIXED_BYTES] = ' ';
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	return test_pattern_valid() || test_pattern_match() || test_rule_check() || test_round_trip() ||
	       test_longest() || test_encode_rejects() || test_decode_rejects();
}
