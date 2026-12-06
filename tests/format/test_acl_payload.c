/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/acl.h"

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
	c.count = 1;
	c.expected_version = 9;
	c.rows[0].op = RR_ACL_OP_ADD;
	c.rows[0].rule.actions = RR_ACL_PUBLISH | RR_ACL_CONSUME;
	snprintf(c.rows[0].rule.principal, sizeof(c.rows[0].rule.principal), "spiffe://org/payments/*");
	snprintf(c.rows[0].rule.topic, sizeof(c.rows[0].rule.topic), "orders.*");
	return c;
}

static void set_row(rr_acl_row_t *r, uint8_t op, const char *principal, const char *topic,
                    uint8_t actions)
{
	memset(r, 0, sizeof(*r));
	r->op = op;
	r->rule.actions = actions;
	snprintf(r->rule.principal, sizeof(r->rule.principal), "%s", principal);
	snprintf(r->rule.topic, sizeof(r->rule.topic), "%s", topic);
}

static int test_pattern_valid(void)
{
	static char longest[RR_ACL_PRINCIPAL_BYTES + 1];

	CHECK(rr_acl_principal_valid("*") && rr_acl_topic_valid("*"));
	CHECK(rr_acl_topic_valid("orders"));
	CHECK(rr_acl_principal_valid("spiffe://org/a/*"));
	CHECK(!rr_acl_principal_valid("") && !rr_acl_topic_valid(""));
	CHECK(!rr_acl_principal_valid("a*b") && !rr_acl_topic_valid("a*b"));
	CHECK(!rr_acl_principal_valid("**"));
	CHECK(!rr_acl_principal_valid("a b"));
	CHECK(!rr_acl_principal_valid("a\tb"));
	CHECK(!rr_acl_principal_valid("caf\xc3\xa9"));

	/* A principal pattern has the SPIFFE length, a topic pattern the topic name length. */
	_Static_assert(RR_ACL_PRINCIPAL_MAX == 2048u, "the SPIFFE ID limit");
	memset(longest, 'a', RR_ACL_PRINCIPAL_MAX);
	longest[RR_ACL_PRINCIPAL_MAX] = '\0';
	CHECK(rr_acl_principal_valid(longest) && !rr_acl_topic_valid(longest));
	longest[RR_ACL_TOPIC_MAX] = '\0';
	CHECK(rr_acl_topic_valid(longest) && rr_acl_principal_valid(longest));
	longest[RR_ACL_TOPIC_MAX] = 'a';
	longest[RR_ACL_TOPIC_MAX + 1u] = '\0';
	CHECK(!rr_acl_topic_valid(longest));
	memset(longest, 'a', sizeof(longest) - 1u);
	longest[sizeof(longest) - 1u] = '\0';
	CHECK(!rr_acl_principal_valid(longest));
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

static int test_pattern_covers(void)
{
	CHECK(rr_acl_pattern_covers("orders.*", "orders.eu.*"));
	CHECK(rr_acl_pattern_covers("orders.*", "orders.eu"));
	CHECK(rr_acl_pattern_covers("orders.*", "orders.*"));
	CHECK(!rr_acl_pattern_covers("orders.*", "orders*"));
	CHECK(!rr_acl_pattern_covers("orders.*", "orders"));
	CHECK(!rr_acl_pattern_covers("orders.*", "*"));
	CHECK(rr_acl_pattern_covers("*", "*"));
	CHECK(rr_acl_pattern_covers("*", "orders.*"));
	CHECK(rr_acl_pattern_covers("orders", "orders"));
	CHECK(!rr_acl_pattern_covers("orders", "orders.eu"));
	CHECK(!rr_acl_pattern_covers("orders", "orders*"));
	CHECK(!rr_acl_pattern_covers("orders.eu.*", "orders.*"));
	return 0;
}

static int test_rule_check(void)
{
	rr_acl_change_t c = good();
	rr_acl_rule_t *r = &c.rows[0].rule;

	CHECK(rr_acl_rule_check(r) == RR_OK);
	r->actions = 0;
	CHECK(rr_acl_rule_check(r) == RR_ERR_INVALID);
	r->actions = 16;
	CHECK(rr_acl_rule_check(r) == RR_ERR_INVALID);
	r->actions = RR_ACL_ACTIONS_ALL;
	CHECK(rr_acl_rule_check(r) == RR_OK);
	r->actions = RR_ACL_MONITOR;
	CHECK(rr_acl_rule_check(r) == RR_OK);
	r->topic[0] = '\0';
	CHECK(rr_acl_rule_check(r) == RR_ERR_INVALID);
	return 0;
}

static int test_row_check(void)
{
	rr_acl_row_t r;

	set_row(&r, RR_ACL_OP_REMOVE_PRINCIPAL, "spiffe://org/a/*", "", 0);
	CHECK(rr_acl_row_check(&r) == RR_OK);
	set_row(&r, RR_ACL_OP_REMOVE_PRINCIPAL, "spiffe://org/a/*", "t", 0);
	CHECK(rr_acl_row_check(&r) == RR_ERR_INVALID);
	set_row(&r, RR_ACL_OP_REMOVE_PRINCIPAL, "spiffe://org/a/*", "", RR_ACL_PUBLISH);
	CHECK(rr_acl_row_check(&r) == RR_ERR_INVALID);
	set_row(&r, RR_ACL_OP_REMOVE_PRINCIPAL, "a b", "", 0);
	CHECK(rr_acl_row_check(&r) == RR_ERR_INVALID);
	set_row(&r, 0, "a", "t", RR_ACL_PUBLISH);
	CHECK(rr_acl_row_check(&r) == RR_ERR_INVALID);
	set_row(&r, 4, "a", "t", RR_ACL_PUBLISH);
	CHECK(rr_acl_row_check(&r) == RR_ERR_INVALID);
	return 0;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_ACL_PAYLOAD_FIXED_BYTES + RR_ACL_ROW_FIXED_BYTES +
	                 strlen(in.rows[0].rule.principal) + strlen(in.rows[0].rule.topic));
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.count == 1 && out.rows[0].op == RR_ACL_OP_ADD && out.expected_version == 9);
	CHECK(out.rows[0].rule.actions == (RR_ACL_PUBLISH | RR_ACL_CONSUME));
	CHECK(strcmp(out.rows[0].rule.principal, "spiffe://org/payments/*") == 0);
	CHECK(strcmp(out.rows[0].rule.topic, "orders.*") == 0);

	in.rows[0].op = RR_ACL_OP_REMOVE;
	in.expected_version = UINT64_MAX;
	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK);
	CHECK(out.rows[0].op == RR_ACL_OP_REMOVE && out.expected_version == UINT64_MAX);
	return 0;
}

static int test_batch_round_trip(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	in.count = 3;
	set_row(&in.rows[0], RR_ACL_OP_ADD, "spiffe://org/a", "t1", RR_ACL_CONSUME);
	set_row(&in.rows[1], RR_ACL_OP_REMOVE_PRINCIPAL, "spiffe://org/b/*", "", 0);
	set_row(&in.rows[2], RR_ACL_OP_REMOVE, "spiffe://org/c", "t3*", RR_ACL_ADMIN);
	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK);
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK && out.count == 3);
	CHECK(out.rows[0].op == RR_ACL_OP_ADD && strcmp(out.rows[0].rule.topic, "t1") == 0);
	CHECK(out.rows[1].op == RR_ACL_OP_REMOVE_PRINCIPAL && out.rows[1].rule.actions == 0);
	CHECK(strcmp(out.rows[1].rule.principal, "spiffe://org/b/*") == 0);
	CHECK(out.rows[1].rule.topic[0] == '\0');
	CHECK(out.rows[2].op == RR_ACL_OP_REMOVE && out.rows[2].rule.actions == RR_ACL_ADMIN);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_acl_payload_decode(buf, n, &out) == RR_ERR_CORRUPT);
	}

	return 0;
}

static int test_longest(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t in = good();
	rr_acl_change_t out;

	in.count = RR_ACL_BATCH_MAX;

	for (size_t i = 0; i < RR_ACL_BATCH_MAX; i++) {
		in.rows[i] = in.rows[0];
		memset(in.rows[i].rule.principal, 'p', RR_ACL_PRINCIPAL_MAX);
		in.rows[i].rule.principal[RR_ACL_PRINCIPAL_MAX] = '\0';
		memset(in.rows[i].rule.topic, 't', RR_ACL_TOPIC_MAX);
		in.rows[i].rule.topic[RR_ACL_TOPIC_MAX] = '\0';
	}

	CHECK(rr_acl_payload_encode(&in, buf, &len) == RR_OK && len == RR_ACL_PAYLOAD_MAX_BYTES);
	CHECK(rr_acl_payload_decode(buf, len, &out) == RR_OK && out.count == RR_ACL_BATCH_MAX);
	CHECK(strlen(out.rows[RR_ACL_BATCH_MAX - 1u].rule.principal) == RR_ACL_PRINCIPAL_MAX);
	return 0;
}

static int test_encode_rejects(void)
{
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	size_t len = 0;
	rr_acl_change_t c = good();

	c.rows[0].op = 0;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.rows[0].op = 4;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	c.rows[0].rule.actions = 0;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	memset(c.rows[0].rule.principal, 'a', sizeof(c.rows[0].rule.principal));
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	c.count = 0;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c.count = RR_ACL_BATCH_MAX + 1u;
	CHECK(rr_acl_payload_encode(&c, buf, &len) == RR_ERR_INVALID);
	c = good();
	c.count = 2;
	set_row(&c.rows[1], RR_ACL_OP_REMOVE_PRINCIPAL, "spiffe://org/a", "t", 0);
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
	bad[1] = 1;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = 0;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = 2;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[2] = RR_ACL_BATCH_MAX + 1u;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[12] = 0;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[12] = 4;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[13] = 0;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[15] = 2;
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_ACL_PAYLOAD_FIXED_BYTES + RR_ACL_ROW_FIXED_BYTES] = ' ';
	CHECK(rr_acl_payload_decode(bad, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	return test_pattern_valid() || test_pattern_match() || test_pattern_covers() ||
	       test_rule_check() || test_row_check() || test_round_trip() || test_batch_round_trip() ||
	       test_longest() || test_encode_rejects() || test_decode_rejects();
}
