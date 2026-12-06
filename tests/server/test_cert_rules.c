#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/server/cert_rules.h"
#include "ratchet/server/cert_set.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/txn/apply.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define TODAY 1000u
#define FULL (RR_CERT_ROWS_MAX + 1u)
#define BIG_NAME 1960u /* a row of 2,048 bytes */

static rr_cert_rules_t *rules;
static uint8_t entry_buf[RR_CERT_SEEN_MAX_BYTES];
static char names[FULL][24];
static char long_names[32][RR_CERT_NAME_MAX];
static rr_cert_row_t table[FULL];
static rr_cert_row_t merge[RR_CERT_RULES_MERGE_MAX];

/* The fingerprint of id: ids ascend in key order. */
static void fp_of(uint32_t id, uint8_t *fp)
{
	memset(fp, 0x3C, RR_CERT_FP_BYTES);
	fp[0] = (uint8_t) (id >> 24);
	fp[1] = (uint8_t) (id >> 16);
	fp[2] = (uint8_t) (id >> 8);
	fp[3] = (uint8_t) id;
}

static rr_cert_row_t row(uint8_t kind, uint32_t id, const char *name, uint32_t day,
                         int64_t not_after)
{
	rr_cert_row_t r;

	memset(&r, 0, sizeof(r));
	r.kind = kind;
	r.name_len = (uint16_t) strlen(name);
	r.name = name;
	r.last_day = day;
	r.not_before = 1000;
	r.not_after = not_after;
	fp_of(id, r.fp);
	return r;
}

static rr_cert_row_t leaf(uint32_t id, const char *name, uint32_t day, int64_t not_after)
{
	return row(RR_CERT_KIND_LEAF, id, name, day, not_after);
}

static int row_cmp(const void *a, const void *b)
{
	return rr_meta_cert_cmp(a, b);
}

static void sort_table(rr_cert_row_t *t, size_t n)
{
	qsort(t, n, sizeof(*t), row_cmp);
}

/* A name of len bytes that starts with tag. */
static const char *long_name(size_t slot, const char *tag, size_t len)
{
	char *n = long_names[slot];

	memset(n, 'x', len);
	memcpy(n, tag, strlen(tag));
	n[len] = '\0';
	return n;
}

static bool is_put(const rr_cert_rules_out_t *o, uint32_t id)
{
	uint8_t fp[RR_CERT_FP_BYTES];

	fp_of(id, fp);

	for (size_t i = 0; i < o->entry.put_count; i++) {
		if (memcmp(o->entry.puts[i].fp, fp, RR_CERT_FP_BYTES) == 0) {
			return true;
		}
	}

	return false;
}

static bool is_del(const rr_cert_rules_out_t *o, uint32_t id)
{
	uint8_t fp[RR_CERT_FP_BYTES];

	fp_of(id, fp);

	for (size_t i = 0; i < o->entry.del_count; i++) {
		if (memcmp(o->entry.dels[i].fp, fp, RR_CERT_FP_BYTES) == 0) {
			return true;
		}
	}

	return false;
}

static bool is_settled(const rr_cert_rules_out_t *o, size_t merge_index)
{
	for (size_t i = 0; i < o->settled_count; i++) {
		if (o->settled[i] == merge_index) {
			return true;
		}
	}

	return false;
}

/* Encode the entry, apply it at index to a, and check that apply took it. */
static int apply_out(rr_apply_t *a, uint64_t index, const rr_cert_rules_out_t *o)
{
	size_t len = 0;

	CHECK(rr_cert_seen_encode(&o->entry, entry_buf, sizeof(entry_buf), &len) == RR_OK);
	CHECK(len == o->bytes && len <= RR_CERT_SEEN_MAX_BYTES);

	rr_txlog_entry_t e = {.index = index, .term = 1, .kind = RR_TXLOG_CERT_SEEN, .group_id = 0};
	rr_status_t st = RR_OK;

	e.payload = entry_buf;
	e.payload_len = (uint32_t) len;
	CHECK(rr_apply_entry(a, &e) == RR_OK);
	CHECK(rr_apply_cert_result(a, &st) == index && st == RR_OK);
	return 0;
}

/* Build from table and merge; when there is an entry, check that apply takes it on that table. */
static int build(size_t tn, size_t mn, uint32_t today, rr_cert_rules_out_t *o)
{
	CHECK(rr_cert_rules_build(rules, table, tn, merge, mn, today, o) == RR_OK);
	CHECK((o->bytes == 0) == (o->entry.put_count + o->entry.del_count == 0));

	if (o->bytes == 0) {
		return 0;
	}

	rr_meta_t m;
	rr_apply_t *a = NULL;

	rr_meta_init(&m, 0);
	CHECK(rr_meta_set_certs(&m, 1, table, tn) == RR_OK);
	CHECK(rr_apply_create(1, NULL, &a) == RR_OK);
	CHECK(rr_apply_certs_load(a, &m) == RR_OK);

	int rc = apply_out(a, 2, o);

	rr_apply_destroy(a);
	rr_meta_free(&m);
	return rc;
}

static int test_input(void)
{
	rr_cert_rules_out_t o;

	table[0] = leaf(2, "spiffe://t/b", TODAY, 2000);
	table[1] = leaf(1, "spiffe://t/a", TODAY, 2000);
	CHECK(rr_cert_rules_build(rules, table, 2, merge, 0, TODAY, &o) == RR_ERR_INVALID);

	for (uint32_t i = 0; i < 5; i++) {
		table[i] = leaf(i + 1, "spiffe://t/a", TODAY, 2000);
	}

	CHECK(rr_cert_rules_build(rules, table, 5, merge, 0, TODAY, &o) == RR_ERR_INVALID);
	CHECK(rr_cert_rules_build(rules, table, 4, merge, 0, TODAY, &o) == RR_OK && o.bytes == 0);

	merge[0] = leaf(2, "spiffe://t/b", TODAY, 2000);
	merge[1] = leaf(1, "spiffe://t/a", TODAY, 2000);
	CHECK(rr_cert_rules_build(rules, table, 0, merge, 2, TODAY, &o) == RR_ERR_INVALID);
	merge[1] = merge[0];
	CHECK(rr_cert_rules_build(rules, table, 0, merge, 2, TODAY, &o) == RR_ERR_INVALID);
	merge[0] = leaf(1, "spiffe://t/a b", TODAY, 2000);
	CHECK(rr_cert_rules_build(rules, table, 0, merge, 1, TODAY, &o) == RR_ERR_INVALID);
	CHECK(rr_cert_rules_build(rules, table, 0, merge, RR_CERT_RULES_MERGE_MAX + 1u, TODAY, &o) ==
	      RR_ERR_INVALID);
	CHECK(rr_cert_rules_build(rules, NULL, 0, NULL, 0, TODAY, &o) == RR_OK && o.bytes == 0);
	return 0;
}

static int test_puts(void)
{
	rr_cert_rules_out_t o;

	table[0] = leaf(1, "spiffe://t/a", TODAY - 1, 2000);
	table[1] = leaf(2, "spiffe://t/b", TODAY, 2000);
	table[2] = leaf(3, "spiffe://t/c", TODAY, 2000);
	sort_table(table, 3);

	merge[0] = leaf(1, "spiffe://t/a", TODAY, 2000);     /* newer: put */
	merge[1] = leaf(2, "spiffe://t/b", TODAY, 2000);     /* same day: settled */
	merge[2] = leaf(3, "spiffe://t/c", TODAY - 1, 2000); /* older: settled */
	merge[3] = leaf(4, "spiffe://t/d", TODAY, 2000);     /* new: put */
	CHECK(build(3, 4, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 2 && o.entry.del_count == 0 && !o.more);
	CHECK(o.entry.puts[0].last_day == TODAY && is_put(&o, 1) && is_put(&o, 4));
	CHECK(o.settled_count == 4);

	for (size_t i = 0; i < 4; i++) {
		CHECK(is_settled(&o, i));
	}

	CHECK(o.bytes == RR_CERT_SEEN_FIXED + 2u * (RR_CERT_ROW_FIXED + 12u));
	return 0;
}

static int test_age(void)
{
	rr_cert_rules_out_t o;
	uint32_t old = TODAY - RR_CERT_RULES_AGE_DAYS;

	table[0] = leaf(1, "spiffe://t/a", old, 2000);          /* 90 days: delete */
	table[1] = leaf(2, "spiffe://t/b", old + 1u, 2000);     /* 89 days: stays */
	table[2] = leaf(3, "spiffe://t/c", TODAY + 5u, 2000);   /* a later day: age 0 */
	table[3] = leaf(5, "spiffe://t/e", old - 10u, 2000);    /* its put is aged too */
	table[4] = row(RR_CERT_KIND_CA, 6, "CN=ca", old, 2000); /* a CA ages the same */
	sort_table(table, 5);

	merge[0] = leaf(4, "spiffe://t/d", old, 2000);
	merge[1] = leaf(5, "spiffe://t/e", old, 2000);
	CHECK(build(5, 2, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 0 && o.entry.del_count == 3 && !o.more);
	CHECK(is_del(&o, 1) && is_del(&o, 5) && is_del(&o, 6) && !is_del(&o, 2) && !is_del(&o, 3));
	CHECK(o.settled_count == 2 && is_settled(&o, 0) && is_settled(&o, 1));
	return 0;
}

static int test_renewal(void)
{
	rr_cert_rules_out_t o;

	/* Unseen for 2 days and renewed: delete; for 1 day: stays. */
	table[0] = leaf(1, "spiffe://t/p", TODAY - 2u, 2000);
	table[1] = leaf(2, "spiffe://t/p", TODAY, 3000);
	table[2] = leaf(3, "spiffe://t/q", TODAY - 1u, 2000);
	table[3] = leaf(4, "spiffe://t/q", TODAY, 3000);
	sort_table(table, 4);
	CHECK(build(4, 0, TODAY, &o) == 0);
	CHECK(o.entry.del_count == 1 && is_del(&o, 1) && o.entry.put_count == 0);

	/* An equal not-after, another principal, an aged later row: no renewal. */
	table[0] = leaf(1, "spiffe://t/p", TODAY - 9u, 3000);
	table[1] = leaf(2, "spiffe://t/p", TODAY, 3000);
	table[2] = leaf(3, "spiffe://t/q", TODAY - 9u, 2000);
	table[3] = leaf(4, "spiffe://t/r", TODAY, 3000);
	table[4] = leaf(5, "spiffe://t/s", TODAY - 9u, 2000);
	table[5] = leaf(6, "spiffe://t/s", TODAY - RR_CERT_RULES_AGE_DAYS, 3000);
	sort_table(table, 6);
	CHECK(build(6, 0, TODAY, &o) == 0);
	CHECK(o.entry.del_count == 1 && is_del(&o, 6));

	/* A later not-after in the merge set renews a table row. */
	table[0] = leaf(1, "spiffe://t/p", TODAY - 2u, 2000);
	merge[0] = leaf(2, "spiffe://t/p", TODAY, 3000);
	CHECK(build(1, 1, TODAY, &o) == 0);
	CHECK(o.entry.del_count == 1 && is_del(&o, 1) && o.entry.put_count == 1 && is_put(&o, 2));

	/* A merge row that is renewed is dropped; the table row it updates is deleted. */
	table[0] = leaf(1, "spiffe://t/p", TODAY - 5u, 2000);
	table[1] = leaf(2, "spiffe://t/p", TODAY, 3000);
	sort_table(table, 2);
	merge[0] = leaf(1, "spiffe://t/p", TODAY - 3u, 2000);
	CHECK(build(2, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 0 && o.entry.del_count == 1 && is_del(&o, 1));
	CHECK(o.settled_count == 1 && is_settled(&o, 0));

	/* CAs: same subject renews; a NAME_CUT subject or a leaf of that name does not. */
	table[0] = row(RR_CERT_KIND_CA, 1, "CN=ca", TODAY - 2u, 2000);
	table[1] = row(RR_CERT_KIND_CA, 2, "CN=ca", TODAY, 3000);
	table[2] = row(RR_CERT_KIND_CA, 3, "CN=cb", TODAY - 2u, 2000);
	table[3] = row(RR_CERT_KIND_CA, 4, "CN=cb", TODAY, 3000);
	table[3].flags = RR_CERT_FLAG_NAME_CUT;
	table[4] = row(RR_CERT_KIND_CA, 5, "CN=cc", TODAY - 2u, 2000);
	table[5] = leaf(6, "CN=cc", TODAY, 3000);
	sort_table(table, 6);
	CHECK(build(6, 0, TODAY, &o) == 0);
	CHECK(o.entry.del_count == 1 && is_del(&o, 1));
	return 0;
}

static int test_principal_cap(void)
{
	rr_cert_rules_out_t o;

	for (uint32_t i = 0; i < 4; i++) {
		table[i] = leaf(i + 1, "spiffe://t/p", i < 2 ? TODAY - 1u : TODAY, 2001 + i);
	}

	sort_table(table, 4);

	/* A fifth leaf evicts the oldest day, then the earlier not-after. */
	merge[0] = leaf(5, "spiffe://t/p", TODAY, 2005);
	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && is_put(&o, 5) && o.entry.del_count == 1 && is_del(&o, 1));

	/* An equal not-after: the lower key. */
	for (size_t i = 0; i < 4; i++) {
		table[i].not_after = 2001;
	}

	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.entry.del_count == 1 && is_del(&o, 1));

	/* The put is the oldest: dropped. */
	merge[0] = leaf(5, "spiffe://t/p", TODAY - 1u, 2000);
	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.bytes == 0 && o.settled_count == 1 && is_settled(&o, 0) && !o.more);

	/* A put over its own row needs no eviction. */
	merge[0] = leaf(1, "spiffe://t/p", TODAY, 2001);
	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 0);

	/* Two new leaves evict two; the update of a row that is evicted is dropped. */
	merge[0] = leaf(1, "spiffe://t/p", TODAY - 1u, 2001);
	merge[1] = leaf(6, "spiffe://t/p", TODAY, 2001);
	merge[2] = leaf(7, "spiffe://t/p", TODAY, 2001);
	table[0].last_day = TODAY - 2u;
	CHECK(build(4, 3, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 2 && is_put(&o, 6) && is_put(&o, 7));
	CHECK(o.entry.del_count == 2 && is_del(&o, 1) && is_del(&o, 2));
	CHECK(o.settled_count == 3);

	/* A new leaf evicted first is dropped; the puts after it evict table rows only. */
	for (uint32_t i = 0; i < 4; i++) {
		table[i] = leaf(i + 1, "spiffe://t/p", TODAY, 2001);
	}

	merge[0] = leaf(5, "spiffe://t/p", TODAY - 1u, 2001);
	merge[1] = leaf(6, "spiffe://t/p", TODAY, 2001);
	merge[2] = leaf(7, "spiffe://t/p", TODAY, 2001);
	CHECK(build(4, 3, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 2 && is_put(&o, 6) && is_put(&o, 7));
	CHECK(o.entry.del_count == 2 && is_del(&o, 1) && is_del(&o, 2) && o.settled_count == 3);

	/* A rule delete makes room in the principal: no eviction. */
	table[3].last_day = TODAY - RR_CERT_RULES_AGE_DAYS;
	merge[0] = leaf(5, "spiffe://t/p", TODAY, 2001);
	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1 && is_del(&o, 4));

	/* CAs have no principal cap. */
	for (uint32_t i = 0; i < 6; i++) {
		table[i] = row(RR_CERT_KIND_CA, i + 1, "CN=ca", TODAY, 2001);
	}

	merge[0] = row(RR_CERT_KIND_CA, 9, "CN=ca", TODAY, 2001);
	CHECK(build(6, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 0);
	return 0;
}

static void full_table(uint32_t day)
{
	for (uint32_t i = 0; i < RR_CERT_ROWS_MAX; i++) {
		snprintf(names[i], sizeof(names[i]), "spiffe://t/%u", i);
		table[i] = leaf(i + 1, names[i], day, 2000);
	}

	sort_table(table, RR_CERT_ROWS_MAX);
}

static int test_table_cap(void)
{
	rr_cert_rules_out_t o;

	full_table(TODAY);
	table[100].last_day = TODAY - 1u;

	snprintf(names[RR_CERT_ROWS_MAX], sizeof(names[0]), "spiffe://t/new");
	merge[0] = leaf(90000, names[RR_CERT_ROWS_MAX], TODAY, 2000);
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1);
	CHECK(memcmp(o.entry.dels[0].fp, table[100].fp, RR_CERT_FP_BYTES) == 0);

	/* The put is the oldest. */
	merge[0].last_day = TODAY - 2u;
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);
	CHECK(o.bytes == 0 && o.settled_count == 1);

	/* An aged row makes room: no eviction. */
	merge[0].last_day = TODAY;
	table[100].last_day = TODAY - RR_CERT_RULES_AGE_DAYS;
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1);
	CHECK(memcmp(o.entry.dels[0].fp, table[100].fp, RR_CERT_FP_BYTES) == 0);

	/* A new leaf of a principal at its cap evicts in the principal, not across the table. */
	table[100].last_day = TODAY - 1u;

	for (uint32_t i = 0; i < 4; i++) {
		table[200 + i] = leaf(50000 + i, "spiffe://t/zz", TODAY, 2000);
	}

	table[201].last_day = TODAY - 1u;
	sort_table(table, RR_CERT_ROWS_MAX);
	merge[0] = leaf(60000, "spiffe://t/zz", TODAY, 2000);
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1 && is_del(&o, 50001));
	CHECK(o.entry.dels[0].kind == RR_CERT_KIND_LEAF);

	/* A table eviction counts the put in its principal: the next leaf of it evicts there. */
	full_table(TODAY);

	for (uint32_t i = 0; i < 3; i++) {
		table[300 + i] = leaf(70000 + i, "spiffe://t/zp", TODAY - 1u, 2000);
	}

	table[500].last_day = TODAY - 2u;

	uint8_t oldest_fp[RR_CERT_FP_BYTES];

	memcpy(oldest_fp, table[500].fp, RR_CERT_FP_BYTES);
	sort_table(table, RR_CERT_ROWS_MAX);
	merge[0] = leaf(80000, "spiffe://t/zp", TODAY, 2000);
	merge[1] = leaf(80001, "spiffe://t/zp", TODAY, 2000);
	CHECK(build(RR_CERT_ROWS_MAX, 2, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 2 && o.entry.del_count == 2 && is_del(&o, 70000));
	CHECK(memcmp(o.entry.dels[0].fp, oldest_fp, RR_CERT_FP_BYTES) == 0 ||
	      memcmp(o.entry.dels[1].fp, oldest_fp, RR_CERT_FP_BYTES) == 0);

	/* One row below the cap: an old put still goes in. */
	full_table(TODAY);
	merge[0] = leaf(90000, "spiffe://t/new", TODAY - 1u, 2000);
	CHECK(build(RR_CERT_ROWS_MAX - 1u, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 0);

	/* A table past the cap is refused. */
	full_table(TODAY);
	table[RR_CERT_ROWS_MAX] = leaf(99999, "spiffe://t/~", TODAY, 2000);
	CHECK(rr_cert_rules_build(rules, table, FULL, merge, 0, TODAY, &o) == RR_ERR_INVALID);
	return 0;
}

#ifdef RR_TEST_HOOKS
static int empty_out(const rr_cert_rules_out_t *o)
{
	CHECK(o->bytes == 0 && o->entry.put_count == 0 && o->entry.del_count == 0);
	CHECK(o->settled_count == 0 && !o->more);
	return 0;
}

/* A cut that finds no eviction for a put fails with an error and proposes nothing. */
static int test_broken_cut(void)
{
	rr_cert_rules_out_t o;

	for (uint32_t i = 0; i < 4; i++) {
		table[i] = leaf(i + 1, "spiffe://t/p", TODAY, 2001);
	}

	merge[0] = leaf(5, "spiffe://t/p", TODAY, 2001);
	rr_cert_rules_test_lose_evictions(rules);
	CHECK(rr_cert_rules_build(rules, table, 4, merge, 1, TODAY, &o) == RR_ERR_CORRUPT);
	CHECK(empty_out(&o) == 0);

	/* The switch lasts one build. */
	CHECK(build(4, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1 && is_del(&o, 1));

	full_table(TODAY);
	merge[0] = leaf(90000, "spiffe://t/new", TODAY, 2000);
	rr_cert_rules_test_lose_evictions(rules);
	CHECK(rr_cert_rules_build(rules, table, RR_CERT_ROWS_MAX, merge, 1, TODAY, &o) ==
	      RR_ERR_CORRUPT);
	CHECK(empty_out(&o) == 0);
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 1 && o.entry.del_count == 1);
	return 0;
}
#else
static int test_broken_cut(void)
{
	return 0;
}
#endif

static int test_cut(void)
{
	rr_cert_rules_out_t o;
	char tag[8];

	/* 23 rows of 2,048 bytes and one of 2,040 fill 49,152 bytes exactly; the 25th waits. */
	for (uint32_t i = 0; i < 25; i++) {
		snprintf(tag, sizeof(tag), "s://%02u/", i);

		size_t len = i == 23 ? BIG_NAME - 8u : BIG_NAME;

		merge[i] = leaf(i + 1, long_name(i, tag, len), TODAY, 2000);
	}

	CHECK(build(0, 25, TODAY, &o) == 0);
	CHECK(o.entry.put_count == 24 && o.bytes == RR_CERT_SEEN_MAX_BYTES && o.more);
	CHECK(o.settled_count == 24 && !is_settled(&o, 24));

	/* A put whose eviction does not fit waits with it; 36 bytes more and both go. */
	for (uint32_t i = 0; i < 4; i++) {
		table[i] = leaf(100 + i, "spiffe://t/p", TODAY, 2000);
	}

	sort_table(table, 4);

	for (uint32_t room = 0; room < 2; room++) {
		for (uint32_t i = 0; i < 23; i++) {
			snprintf(tag, sizeof(tag), "s://%02u/", i);
			merge[i] = leaf(i + 1, long_name(i, tag, BIG_NAME), TODAY, 2000);
		}

		/* 49,144 - 23 * 2,048 - (100 + 36) leaves 1,904 for the 24th row. */
		size_t last = 1904u - RR_CERT_ROW_FIXED + 1u - room;

		merge[23] = leaf(24, long_name(23, "s://23/", last), TODAY, 2000);
		merge[24] = leaf(200, "spiffe://t/p", TODAY, 2000);
		CHECK(build(4, 25, TODAY, &o) == 0);

		if (room == 0) {
			CHECK(o.entry.put_count == 24 && o.entry.del_count == 0 && o.more);
			CHECK(!is_put(&o, 200) && !is_settled(&o, 24));
		} else {
			CHECK(o.entry.put_count == 25 && o.entry.del_count == 1 && !o.more);
			CHECK(is_put(&o, 200) && is_del(&o, 100) && o.bytes == RR_CERT_SEEN_MAX_BYTES);
		}
	}

	/* More due deletes than fit: the first by key go, no put, the rest wait. */
	full_table(TODAY - RR_CERT_RULES_AGE_DAYS);
	merge[0] = leaf(90000, "spiffe://t/new", TODAY, 2000);
	CHECK(build(RR_CERT_ROWS_MAX, 1, TODAY, &o) == 0);

	size_t dels_max = (RR_CERT_SEEN_MAX_BYTES - RR_CERT_SEEN_FIXED) / RR_CERT_DELETE_BYTES;

	CHECK(o.entry.put_count == 0 && o.entry.del_count == dels_max && o.more);
	CHECK(o.settled_count == 0 && is_del(&o, 1) && is_del(&o, (uint32_t) dels_max));
	CHECK(!is_del(&o, (uint32_t) dels_max + 1u));
	return 0;
}

/* The random model: certificates of fixed fields, seen on random days, through merge and apply. */

#define MODEL_CERTS 12000u
#define MODEL_ROUNDS 400u
#define DRAIN_ROUNDS 64u

typedef struct model_cert {
	uint8_t kind;
	uint8_t flags;
	uint32_t subject;
	int64_t not_after;
} model_cert_t;

static model_cert_t certs[MODEL_CERTS];
static char subjects[MODEL_CERTS][48];
static char long_subject[RR_CERT_NAME_MAX + 1];

static uint64_t rng;

static uint32_t rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t) (rng % n);
}

static rr_cert_row_t model_row(uint32_t id, uint32_t day)
{
	const model_cert_t *c = &certs[id];
	const char *name = subjects[c->subject];

	/* A long name, the same for the subject each time; the set copies it. */
	if (c->subject % 97 == 0) {
		size_t len = RR_CERT_NAME_MAX - c->subject % 400;

		memset(long_subject, 'y', len);
		memcpy(long_subject, name, strlen(name));
		long_subject[len] = '\0';
		name = long_subject;
	}

	rr_cert_row_t r = row(c->kind, id + 1, name, day, c->not_after);

	r.flags = c->flags;
	return r;
}

static void model_init(void)
{
	for (uint32_t i = 0; i < MODEL_CERTS; i++) {
		model_cert_t *c = &certs[i];

		c->kind = rnd(5) == 0 ? RR_CERT_KIND_CA : RR_CERT_KIND_LEAF;
		c->subject = rnd(c->kind == RR_CERT_KIND_CA ? 400 : MODEL_CERTS * 2u / 3u);
		c->flags = c->kind == RR_CERT_KIND_CA && rnd(4) == 0 ? RR_CERT_FLAG_NAME_CUT : 0;
		c->not_after = 2000 + (int64_t) rnd(50);
	}

	for (uint32_t s = 0; s < MODEL_CERTS; s++) {
		snprintf(subjects[s], sizeof(subjects[s]), "spiffe://m/%u", s);
	}
}

typedef struct settle_ctx {
	const bool *done;
	size_t at;
} settle_ctx_t;

static bool keep_unsettled(void *ctx, const rr_cert_row_t *r)
{
	settle_ctx_t *c = ctx;

	RR_UNUSED(r);
	return !c->done[c->at++];
}

/* Each rule holds on a table with nothing more to do. */
static int rules_hold(const rr_cert_row_t *t, size_t n, uint32_t today)
{
	CHECK(n <= RR_CERT_ROWS_MAX);

	for (size_t i = 0; i < n; i++) {
		uint32_t age = today > t[i].last_day ? today - t[i].last_day : 0;

		CHECK(age < RR_CERT_RULES_AGE_DAYS);

		for (size_t j = 0; j < n && age >= RR_CERT_RULES_RENEW_DAYS; j++) {
			bool same = t[j].kind == t[i].kind && t[j].flags == t[i].flags &&
			            t[j].name_len == t[i].name_len &&
			            memcmp(t[j].name, t[i].name, t[i].name_len) == 0;

			CHECK(!same || t[j].not_after <= t[i].not_after);
		}
	}

	return 0;
}

static int test_random(uint64_t seed)
{
	rr_cert_set_t *m = NULL;
	rr_apply_t *a = NULL;
	rr_cert_rules_out_t o;
	bool done[RR_CERT_RULES_MERGE_MAX];
	uint64_t index = 0;
	uint32_t today = 20000;
	size_t max_rows = 0;
	size_t cuts = 0;
	size_t full = 0;

	rng = seed;
	model_init();
	CHECK(rr_cert_set_create(RR_CERT_RULES_MERGE_MAX, 4u * (RR_CERT_SEEN_MAX_BYTES - 8u), &m) ==
	      RR_OK);
	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	for (uint32_t round = 0; round < MODEL_ROUNDS + DRAIN_ROUNDS; round++) {
		bool drain = round >= MODEL_ROUNDS;

		if (!drain) {
			today += rnd(16) == 0 ? rnd(40) : rnd(2);

			uint32_t sightings = rnd(4) == 0 ? 900 : rnd(120);

			for (uint32_t s = 0; s < sightings; s++) {
				uint32_t id = rnd(MODEL_CERTS);
				uint32_t back = rnd(8) == 0 ? rnd(120) : rnd(3);
				rr_cert_row_t r = model_row(id, today - back);
				rr_status_t st = rr_cert_set_put(m, &r);

				CHECK(st == RR_OK || st == RR_ERR_LIMIT);
			}
		}

		size_t tn = 0;
		size_t mn = 0;
		uint64_t version = 0;
		const rr_cert_row_t *t = rr_apply_certs(a, &tn, &version);
		const rr_cert_row_t *mr = rr_cert_set_rows(m, &mn);

		CHECK(rr_cert_rules_build(rules, t, tn, mr, mn, today, &o) == RR_OK);
		memset(done, 0, sizeof(done));

		for (size_t i = 0; i < o.settled_count; i++) {
			CHECK(o.settled[i] < mn && !done[o.settled[i]]);
			done[o.settled[i]] = true;
		}

		for (size_t i = 0; i < o.entry.put_count; i++) {
			const rr_cert_row_t *p = &o.entry.puts[i];

			CHECK(rr_cert_set_find(m, p->kind, p->fp) != NULL);
		}

		cuts += o.more ? 1u : 0u;

		if (o.bytes > 0) {
			CHECK(apply_out(a, ++index, &o) == 0);
			CHECK(rr_apply_certs(a, &tn, &version) != NULL && version == index);
			full += tn == RR_CERT_ROWS_MAX ? 1u : 0u;
		}

		settle_ctx_t sc = {done, 0};

		rr_cert_set_filter(m, keep_unsettled, &sc);
		max_rows = tn > max_rows ? tn : max_rows;

		if (drain && o.bytes == 0 && rr_cert_set_bytes(m) == 0) {
			t = rr_apply_certs(a, &tn, &version);
			CHECK(rules_hold(t, tn, today) == 0);
			fprintf(stderr, "random: %u rounds, %llu entries, %zu cut, most rows %zu (%zu full)\n",
			        round + 1, (unsigned long long) index, cuts, max_rows, full);
			CHECK(max_rows == RR_CERT_ROWS_MAX && cuts > 0);
			rr_apply_destroy(a);
			rr_cert_set_destroy(m);
			return 0;
		}
	}

	fprintf(stderr, "FAIL the model did not drain\n");
	return 1;
}

int main(void)
{
	if (rr_cert_rules_create(&rules) != RR_OK) {
		fprintf(stderr, "FAIL create\n");
		return 1;
	}

	int rc = test_input() || test_puts() || test_age() || test_renewal() || test_principal_cap() ||
	         test_table_cap() || test_cut() || test_broken_cut() ||
	         test_random(0x9E3779B97F4A7C15ull) || test_random(0x2545F4914F6CDD1Dull) ||
	         test_random(0xD1B54A32D192ED03ull);

	rr_cert_rules_destroy(rules);

	if (rc == 0) {
		printf("cert_rules: all passed\n");
	}

	return rc;
}
