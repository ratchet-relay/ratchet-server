/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/acl.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/txn/acl.h"
#include "ratchet/txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_acl.d"
#define GROUP 3u

static rr_acl_change_t change(uint8_t op, uint64_t version, const char *principal,
                              const char *topic, uint8_t actions)
{
	rr_acl_change_t c;

	memset(&c, 0, sizeof(c));
	c.count = 1;
	c.expected_version = version;
	c.rows[0].op = op;
	c.rows[0].rule.actions = actions;
	snprintf(c.rows[0].rule.principal, sizeof(c.rows[0].rule.principal), "%s", principal);
	snprintf(c.rows[0].rule.topic, sizeof(c.rows[0].rule.topic), "%s", topic);
	return c;
}

static void push(rr_acl_change_t *c, uint8_t op, const char *principal, const char *topic,
                 uint8_t actions)
{
	rr_acl_row_t *r = &c->rows[c->count++];

	memset(r, 0, sizeof(*r));
	r->op = op;
	r->rule.actions = actions;
	snprintf(r->rule.principal, sizeof(r->rule.principal), "%s", principal);
	snprintf(r->rule.topic, sizeof(r->rule.topic), "%s", topic);
}

static int test_table_changes(void)
{
	rr_acl_table_t *t = NULL;

	CHECK(rr_acl_table_create(&t) == RR_OK);
	CHECK(rr_acl_table_version(t) == 0 && rr_acl_table_count(t) == 0);
	CHECK(rr_acl_table_rule(t, 0) == NULL);

	rr_acl_change_t add =
	    change(RR_ACL_OP_ADD, 0, "spiffe://org/pay/*", "orders.*", RR_ACL_PUBLISH);

	CHECK(rr_acl_table_change(t, &add) == RR_OK);
	CHECK(rr_acl_table_version(t) == 1 && rr_acl_table_count(t) == 1);

	add.expected_version = 0;
	CHECK(rr_acl_table_change(t, &add) == RR_ERR_CONFLICT);
	CHECK(rr_acl_table_version(t) == 1);

	add = change(RR_ACL_OP_ADD, 1, "spiffe://org/pay/*", "orders.*", RR_ACL_CONSUME);
	CHECK(rr_acl_table_change(t, &add) == RR_OK);
	CHECK(rr_acl_table_count(t) == 1 && rr_acl_table_version(t) == 2);
	CHECK(rr_acl_table_rule(t, 0)->actions == (RR_ACL_PUBLISH | RR_ACL_CONSUME));

	add = change(RR_ACL_OP_ADD, 2, "spiffe://org/pay/*", "billing", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_change(t, &add) == RR_OK && rr_acl_table_count(t) == 2);

	rr_acl_change_t rm =
	    change(RR_ACL_OP_REMOVE, 3, "spiffe://org/pay/*", "orders.*", RR_ACL_PUBLISH);

	CHECK(rr_acl_table_change(t, &rm) == RR_OK);
	CHECK(rr_acl_table_rule(t, 0)->actions == RR_ACL_CONSUME && rr_acl_table_version(t) == 4);

	rm = change(RR_ACL_OP_REMOVE, 4, "spiffe://org/pay/*", "nothing", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_change(t, &rm) == RR_ERR_NOT_FOUND);
	CHECK(rr_acl_table_version(t) == 4);

	rm = change(RR_ACL_OP_REMOVE, 4, "spiffe://org/pay/*", "orders.*", RR_ACL_ACTIONS_ALL);
	CHECK(rr_acl_table_change(t, &rm) == RR_OK);
	CHECK(rr_acl_table_count(t) == 1 && strcmp(rr_acl_table_rule(t, 0)->topic, "billing") == 0);

	rm.rows[0].rule.actions = 0;
	CHECK(rr_acl_table_change(t, &rm) == RR_ERR_INVALID);
	rm = change(9, 5, "a", "b", 1);
	CHECK(rr_acl_table_change(t, &rm) == RR_ERR_INVALID);

	rr_acl_table_destroy(t);
	return 0;
}

static int test_table_allows(void)
{
	rr_acl_table_t *t = NULL;

	CHECK(rr_acl_table_create(&t) == RR_OK);
	CHECK(!rr_acl_table_allows(t, "spiffe://org/pay/a", "orders", RR_ACL_PUBLISH));
	CHECK(!rr_acl_table_has_full_admin(t));

	rr_acl_change_t c =
	    change(RR_ACL_OP_ADD, 0, "spiffe://org/pay/*", "orders.*", RR_ACL_PUBLISH | RR_ACL_CONSUME);

	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_allows(t, "spiffe://org/pay/a", "orders.v1", RR_ACL_PUBLISH));
	CHECK(rr_acl_table_allows(t, "spiffe://org/pay/a", "orders.v1", RR_ACL_CONSUME));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/pay/a", "orders.v1", RR_ACL_ADMIN));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/pay/a", "billing", RR_ACL_PUBLISH));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/ship/a", "orders.v1", RR_ACL_PUBLISH));
	CHECK(
	    !rr_acl_table_allows(t, "spiffe://org/pay/a", "orders.v1", RR_ACL_PUBLISH | RR_ACL_ADMIN));

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/ops", "orders.*", RR_ACL_ADMIN);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_allows(t, "spiffe://org/ops", "orders.new", RR_ACL_ADMIN));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/ops", "*", RR_ACL_ADMIN));
	CHECK(!rr_acl_table_has_full_admin(t));

	c = change(RR_ACL_OP_ADD, 2, "spiffe://org/root", "*", RR_ACL_ADMIN);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_has_full_admin(t));
	CHECK(rr_acl_table_allows(t, "spiffe://org/root", "*", RR_ACL_ADMIN));
	CHECK(rr_acl_table_allows(t, "spiffe://org/root", "anything", RR_ACL_ADMIN));

	c = change(RR_ACL_OP_REMOVE, 3, "spiffe://org/root", "*", RR_ACL_ADMIN);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(!rr_acl_table_has_full_admin(t));

	/* Monitor grants only itself, and admin does not grant monitor. */
	c = change(RR_ACL_OP_ADD, 4, "spiffe://org/mon", "*", RR_ACL_MONITOR);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_allows(t, "spiffe://org/mon", "*", RR_ACL_MONITOR));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/mon", "*", RR_ACL_ADMIN));
	CHECK(!rr_acl_table_allows(t, "spiffe://org/mon", "*", RR_ACL_CONSUME));
	CHECK(!rr_acl_table_has_full_admin(t));
	c = change(RR_ACL_OP_ADD, 5, "spiffe://org/ops", "*", RR_ACL_ADMIN);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(!rr_acl_table_allows(t, "spiffe://org/ops", "*", RR_ACL_MONITOR));

	rr_acl_table_destroy(t);
	return 0;
}

static int fill(rr_acl_table_t *t, uint32_t total)
{
	for (uint32_t i = 0; i < total; i += RR_ACL_BATCH_MAX) {
		rr_acl_change_t c = change(RR_ACL_OP_ADD, i / RR_ACL_BATCH_MAX, "p", "x", RR_ACL_PUBLISH);

		c.count = 0;

		for (uint32_t j = 0; j < RR_ACL_BATCH_MAX && i + j < total; j++) {
			char topic[32];

			snprintf(topic, sizeof(topic), "t%u", (unsigned) (i + j));
			push(&c, RR_ACL_OP_ADD, "p", topic, RR_ACL_PUBLISH);
		}

		CHECK(rr_acl_table_change(t, &c) == RR_OK);
	}

	return 0;
}

static int test_table_limit(void)
{
	rr_acl_table_t *t = NULL;

	CHECK(rr_acl_table_create(&t) == RR_OK);
	CHECK(fill(t, RR_ACL_RULES_MAX) == 0);
	CHECK(rr_acl_table_count(t) == RR_ACL_RULES_MAX);

	uint64_t v = rr_acl_table_version(t);
	rr_acl_change_t extra = change(RR_ACL_OP_ADD, v, "p", "extra", RR_ACL_PUBLISH);

	CHECK(rr_acl_table_change(t, &extra) == RR_ERR_LIMIT);
	CHECK(rr_acl_table_version(t) == v);

	extra = change(RR_ACL_OP_ADD, v, "p", "t0", RR_ACL_CONSUME);
	CHECK(rr_acl_table_change(t, &extra) == RR_OK);

	rr_acl_table_destroy(t);
	return 0;
}

static int test_batch(void)
{
	rr_acl_table_t *t = NULL;
	bool changed = false;

	CHECK(rr_acl_table_create(&t) == RR_OK);

	rr_acl_change_t c = change(RR_ACL_OP_ADD, 0, "spiffe://org/a", "t1", RR_ACL_PUBLISH);

	push(&c, RR_ACL_OP_ADD, "spiffe://org/a", "t2", RR_ACL_CONSUME);
	push(&c, RR_ACL_OP_ADD, "spiffe://org/b", "t1", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_check(t, &c, &changed) == RR_OK && changed);
	CHECK(rr_acl_table_version(t) == 0 && rr_acl_table_count(t) == 0);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_version(t) == 1 && rr_acl_table_count(t) == 3);

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/a", "t1", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_ADD, "spiffe://org/a", "t2", RR_ACL_CONSUME);
	CHECK(rr_acl_table_check(t, &c, &changed) == RR_OK && !changed);
	CHECK(rr_acl_table_change(t, &c) == RR_OK && rr_acl_table_version(t) == 1);

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/c", "t1", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_REMOVE, "spiffe://org/c", "t1", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_check(t, &c, &changed) == RR_OK && !changed);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_version(t) == 1 && rr_acl_table_count(t) == 3);

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/d", "t1", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_REMOVE, "spiffe://org/nobody", "t1", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_check(t, &c, NULL) == RR_ERR_NOT_FOUND);
	CHECK(rr_acl_table_change(t, &c) == RR_ERR_NOT_FOUND);
	CHECK(rr_acl_table_version(t) == 1 && rr_acl_table_count(t) == 3);
	CHECK(!rr_acl_table_allows(t, "spiffe://org/d", "t1", RR_ACL_PUBLISH));

	c.expected_version = 0;
	CHECK(rr_acl_table_change(t, &c) == RR_ERR_CONFLICT);

	c = change(RR_ACL_OP_REMOVE_PRINCIPAL, 1, "spiffe://org/a", "", 0);
	CHECK(rr_acl_table_change(t, &c) == RR_OK);
	CHECK(rr_acl_table_version(t) == 2 && rr_acl_table_count(t) == 1);
	CHECK(!rr_acl_table_allows(t, "spiffe://org/a", "t1", RR_ACL_PUBLISH));
	CHECK(rr_acl_table_allows(t, "spiffe://org/b", "t1", RR_ACL_PUBLISH));

	CHECK(rr_acl_table_change(t, &c) == RR_ERR_CONFLICT);
	c.expected_version = 2;
	CHECK(rr_acl_table_change(t, &c) == RR_ERR_NOT_FOUND);

	c = change(RR_ACL_OP_REMOVE_PRINCIPAL, 2, "spiffe://org/*", "", 0);
	CHECK(rr_acl_table_change(t, &c) == RR_ERR_NOT_FOUND);
	CHECK(rr_acl_table_count(t) == 1);

	rr_acl_table_destroy(t);
	return 0;
}

static int test_batch_limit(void)
{
	rr_acl_table_t *t = NULL;

	CHECK(rr_acl_table_create(&t) == RR_OK);
	CHECK(fill(t, RR_ACL_RULES_MAX - 1u) == 0);
	CHECK(rr_acl_table_count(t) == RR_ACL_RULES_MAX - 1u);

	uint64_t v = rr_acl_table_version(t);
	rr_acl_change_t c = change(RR_ACL_OP_ADD, v, "q", "a", RR_ACL_PUBLISH);

	push(&c, RR_ACL_OP_ADD, "q", "b", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_change(t, &c) == RR_ERR_LIMIT);
	CHECK(rr_acl_table_count(t) == RR_ACL_RULES_MAX - 1u && rr_acl_table_version(t) == v);

	c = change(RR_ACL_OP_ADD, v, "q", "a", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_REMOVE, "q", "a", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_ADD, "q", "b", RR_ACL_PUBLISH);
	CHECK(rr_acl_table_change(t, &c) == RR_OK && rr_acl_table_count(t) == RR_ACL_RULES_MAX);

	rr_acl_table_destroy(t);
	return 0;
}

static int test_table_load(void)
{
	rr_acl_table_t *t = NULL;
	rr_acl_rule_t rules[2];

	CHECK(rr_acl_table_create(&t) == RR_OK);
	memset(rules, 0, sizeof(rules));
	snprintf(rules[0].principal, sizeof(rules[0].principal), "a");
	snprintf(rules[0].topic, sizeof(rules[0].topic), "x");
	rules[0].actions = RR_ACL_PUBLISH;
	rules[1] = rules[0];
	CHECK(rr_acl_table_load(t, 5, rules, 2) == RR_ERR_CORRUPT);
	CHECK(rr_acl_table_count(t) == 0);

	snprintf(rules[1].topic, sizeof(rules[1].topic), "y");
	CHECK(rr_acl_table_load(t, 5, rules, 2) == RR_OK);
	CHECK(rr_acl_table_version(t) == 5 && rr_acl_table_count(t) == 2);

	rules[1].actions = 0;
	CHECK(rr_acl_table_load(t, 6, rules, 2) == RR_ERR_CORRUPT);
	CHECK(rr_acl_table_version(t) == 5);

	CHECK(rr_acl_table_load(t, 0, NULL, 0) == RR_OK && rr_acl_table_count(t) == 0);
	rr_acl_table_destroy(t);
	return 0;
}

static rr_txlog_entry_t acl_entry(uint64_t index, const rr_acl_change_t *c, uint8_t *buf)
{
	rr_txlog_entry_t e;
	size_t len = 0;

	memset(&e, 0, sizeof(e));

	if (rr_acl_payload_encode(c, buf, &len) != RR_OK) {
		len = 0;
	}

	e.index = index;
	e.term = 1;
	e.kind = RR_TXLOG_ACL;
	e.group_id = GROUP;
	e.payload = buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int test_apply(void)
{
	rr_apply_t *a = NULL;
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	rr_status_t st = RR_OK;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);
	rr_apply_watch(a, 1);
	CHECK(!rr_apply_watch_result(a, &st));

	rr_acl_change_t c = change(RR_ACL_OP_ADD, 0, "spiffe://org/root", "*", RR_ACL_ADMIN);
	rr_txlog_entry_t e = acl_entry(1, &c, buf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_OK);
	CHECK(rr_acl_table_version(rr_apply_acl(a)) == 1);

	c.expected_version = 0;
	e = acl_entry(2, &c, buf);
	rr_apply_watch(a, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_acl_table_version(rr_apply_acl(a)) == 1);
	CHECK(rr_apply_applied_index(a) == 2);

	/* A later entry does not overwrite the outcome of the watched one. */
	c = change(RR_ACL_OP_REMOVE, 1, "spiffe://org/nobody", "*", RR_ACL_ADMIN);
	e = acl_entry(3, &c, buf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_CONFLICT);

	/* An index applied before the watch is never reported. */
	rr_apply_watch(a, 3);
	e = acl_entry(3, &c, buf);
	e.index = 3;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(!rr_apply_watch_result(a, &st));

	e = acl_entry(4, &c, buf);
	buf[0] = 9;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO);

	rr_apply_destroy(a);
	return 0;
}

static int test_apply_noop(void)
{
	rr_apply_t *a = NULL;
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	rr_status_t st = RR_ERR_INVALID;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	rr_acl_change_t c = change(RR_ACL_OP_ADD, 0, "spiffe://org/root", "*", RR_ACL_ADMIN);
	rr_txlog_entry_t e = acl_entry(1, &c, buf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	c.expected_version = 1;
	e = acl_entry(2, &c, buf);
	rr_apply_watch(a, 2);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_OK);
	CHECK(rr_acl_table_version(rr_apply_acl(a)) == 1);

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/a", "t", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_ADD, "spiffe://org/b", "t", RR_ACL_PUBLISH);
	push(&c, RR_ACL_OP_REMOVE, "spiffe://org/nobody", "t", RR_ACL_PUBLISH);
	e = acl_entry(3, &c, buf);
	rr_apply_watch(a, 3);
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_watch_result(a, &st) && st == RR_ERR_NOT_FOUND);
	CHECK(rr_acl_table_version(rr_apply_acl(a)) == 1 && rr_acl_table_count(rr_apply_acl(a)) == 1);

	rr_apply_destroy(a);
	return 0;
}

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	(void) ctx;
	snprintf(path, sizeof(path), "%s/%s", DIR_NAME, name);
	return rr_file_unlink(path);
}

static void clean(void)
{
	if (rr_dir_list(DIR_NAME, unlink_visit, NULL) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

static int test_checkpoint(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *b = NULL;
	rr_meta_t m;
	rr_meta_t loaded;
	uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];

	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	rr_acl_change_t c = change(RR_ACL_OP_ADD, 0, "spiffe://org/root", "*", RR_ACL_ADMIN);
	rr_txlog_entry_t e = acl_entry(1, &c, buf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);

	c = change(RR_ACL_OP_ADD, 1, "spiffe://org/pay/*", "orders.*", RR_ACL_PUBLISH | RR_ACL_CONSUME);
	e = acl_entry(2, &c, buf);
	CHECK(rr_apply_entry(a, &e) == RR_OK);

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.acl_version == 2 && m.acl_count == 2 && m.applied_index == 2);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);

	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);
	CHECK(loaded.acl_version == 2 && loaded.acl_count == 2);
	CHECK(strcmp(loaded.acl_rules[1].principal, "spiffe://org/pay/*") == 0);
	CHECK(strcmp(loaded.acl_rules[1].topic, "orders.*") == 0);
	CHECK(loaded.acl_rules[1].actions == (RR_ACL_PUBLISH | RR_ACL_CONSUME));

	CHECK(rr_apply_create(loaded.applied_index, NULL, &b) == RR_OK);
	CHECK(rr_apply_acl_load(b, loaded.acl_version, loaded.acl_rules, loaded.acl_count) == RR_OK);
	CHECK(rr_acl_table_version(rr_apply_acl(b)) == 2);
	CHECK(rr_acl_table_has_full_admin(rr_apply_acl(b)));
	CHECK(rr_acl_table_allows(rr_apply_acl(b), "spiffe://org/pay/x", "orders.a", RR_ACL_CONSUME));

	c = change(RR_ACL_OP_REMOVE, 2, "spiffe://org/root", "*", RR_ACL_ADMIN);
	e = acl_entry(3, &c, buf);
	CHECK(rr_apply_entry(b, &e) == RR_OK);
	CHECK(!rr_acl_table_has_full_admin(rr_apply_acl(b)));

	rr_meta_free(&m);
	rr_meta_free(&loaded);
	rr_apply_destroy(a);
	rr_apply_destroy(b);
	clean();
	return 0;
}

static int test_checkpoint_empty(void)
{
	rr_apply_t *a = NULL;
	rr_meta_t m;
	rr_meta_t loaded;

	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);
	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);
	CHECK(loaded.acl_version == 0 && loaded.acl_count == 0 && loaded.acl_rules == NULL);

	rr_meta_free(&m);
	rr_meta_free(&loaded);
	rr_apply_destroy(a);
	clean();
	return 0;
}

/* A principal of the longest SPIFFE ID length goes through the log entry and the checkpoint. */
static int test_long_principal(void)
{
	static char who[RR_ACL_PRINCIPAL_BYTES];
	static uint8_t buf[RR_ACL_PAYLOAD_MAX_BYTES];
	rr_apply_t *a = NULL;
	rr_meta_t m;
	rr_meta_t loaded;

	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	memset(who, 'x', RR_ACL_PRINCIPAL_MAX);
	memcpy(who, "spiffe://org/", 13);
	who[RR_ACL_PRINCIPAL_MAX] = '\0';
	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	rr_acl_change_t c = change(RR_ACL_OP_ADD, 0, who, "*", RR_ACL_ADMIN);
	rr_txlog_entry_t e = acl_entry(1, &c, buf);

	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_acl_table_has_full_admin(rr_apply_acl(a)));
	CHECK(rr_acl_table_allows(rr_apply_acl(a), who, "orders", RR_ACL_ADMIN));
	who[RR_ACL_PRINCIPAL_MAX - 1u] = 'y';
	CHECK(!rr_acl_table_allows(rr_apply_acl(a), who, "orders", RR_ACL_ADMIN));
	who[RR_ACL_PRINCIPAL_MAX - 1u] = 'x';

	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);
	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);
	CHECK(loaded.acl_count == 1 && strlen(loaded.acl_rules[0].principal) == RR_ACL_PRINCIPAL_MAX);
	CHECK(strcmp(loaded.acl_rules[0].principal, who) == 0);

	rr_meta_free(&m);
	rr_meta_free(&loaded);
	rr_apply_destroy(a);
	clean();
	return 0;
}

int main(void)
{
	return test_long_principal() || test_table_changes() || test_table_allows() ||
	       test_table_limit() || test_batch() || test_batch_limit() || test_table_load() ||
	       test_apply() || test_apply_noop() || test_checkpoint() || test_checkpoint_empty();
}
