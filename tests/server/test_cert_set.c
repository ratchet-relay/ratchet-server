#include <stdio.h>
#include <string.h>

#include "ratchet/format/cert_payload.h"
#include "ratchet/server/cert_set.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define MODEL_IDS 64u

static char name_buf[MODEL_IDS][RR_CERT_NAME_MAX];

static void fp_of(uint32_t id, uint8_t *fp)
{
	memset(fp, 0x5A, RR_CERT_FP_BYTES);
	fp[0] = (uint8_t) (id >> 8);
	fp[1] = (uint8_t) id;
}

static rr_cert_row_t row(uint8_t kind, uint32_t id, const char *name, uint32_t day)
{
	rr_cert_row_t r;

	memset(&r, 0, sizeof(r));
	r.kind = kind;
	r.name_len = (uint16_t) strlen(name);
	r.name = name;
	r.last_day = day;
	r.not_before = 1000;
	r.not_after = 2000 + (int64_t) id;
	fp_of(id, r.fp);
	return r;
}

static int same_name(const rr_cert_row_t *r, const char *name)
{
	return r->name_len == strlen(name) && memcmp(r->name, name, r->name_len) == 0;
}

static int test_create(void)
{
	rr_cert_set_t *s = NULL;

	CHECK(rr_cert_set_create(0, 100, &s) == RR_ERR_INVALID && s == NULL);
	CHECK(rr_cert_set_create(4, 0, &s) == RR_ERR_INVALID && s == NULL);
	CHECK(rr_cert_set_create(SIZE_MAX / 2, 100, &s) == RR_ERR_INVALID && s == NULL);
	CHECK(rr_cert_set_create(4, 1000, &s) == RR_OK && s != NULL);

	size_t n = 1;

	CHECK(rr_cert_set_rows(s, &n) != NULL && n == 0 && rr_cert_set_bytes(s) == 0);
	rr_cert_set_destroy(s);
	return 0;
}

static int test_order_and_find(void)
{
	rr_cert_set_t *s = NULL;
	char name[16] = "spiffe://a/x";

	CHECK(rr_cert_set_create(8, 4096, &s) == RR_OK);

	rr_cert_row_t a = row(RR_CERT_KIND_CA, 1, "CN=ca", 5);
	rr_cert_row_t b = row(RR_CERT_KIND_LEAF, 9, name, 5);
	rr_cert_row_t c = row(RR_CERT_KIND_LEAF, 3, "spiffe://a/y", 5);

	CHECK(rr_cert_set_put(s, &a) == RR_OK);
	CHECK(rr_cert_set_put(s, &b) == RR_OK);
	CHECK(rr_cert_set_put(s, &c) == RR_OK);

	/* The set keeps its own copy of a name. */
	name[0] = 'X';

	size_t n = 0;
	const rr_cert_row_t *rows = rr_cert_set_rows(s, &n);

	CHECK(n == 3);
	CHECK(rows[0].kind == RR_CERT_KIND_LEAF && rows[0].fp[1] == 3);
	CHECK(rows[1].kind == RR_CERT_KIND_LEAF && rows[1].fp[1] == 9);
	CHECK(rows[2].kind == RR_CERT_KIND_CA && rows[2].fp[1] == 1);
	CHECK(same_name(&rows[0], "spiffe://a/y") && same_name(&rows[1], "spiffe://a/x"));
	CHECK(same_name(&rows[2], "CN=ca"));
	CHECK(rr_cert_set_bytes(s) == 3 * RR_CERT_ROW_FIXED + 12 + 12 + 5);

	uint8_t fp[RR_CERT_FP_BYTES];

	fp_of(9, fp);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_LEAF, fp) == &rows[1]);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_CA, fp) == NULL);
	fp_of(1, fp);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_CA, fp) == &rows[2]);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_LEAF, fp) == NULL);

	rr_cert_row_t bad = row(RR_CERT_KIND_LEAF, 4, "", 5);

	CHECK(rr_cert_set_put(s, &bad) == RR_ERR_INVALID);
	CHECK(rr_cert_set_rows(s, &n) != NULL && n == 3);
	rr_cert_set_destroy(s);
	return 0;
}

static int test_later_day_wins(void)
{
	rr_cert_set_t *s = NULL;

	CHECK(rr_cert_set_create(4, 4096, &s) == RR_OK);

	rr_cert_row_t r = row(RR_CERT_KIND_LEAF, 2, "spiffe://a/b", 10);
	rr_cert_row_t n1 = row(RR_CERT_KIND_LEAF, 1, "spiffe://a/a", 10);
	rr_cert_row_t n3 = row(RR_CERT_KIND_LEAF, 3, "spiffe://a/c", 10);

	CHECK(rr_cert_set_put(s, &n1) == RR_OK);
	CHECK(rr_cert_set_put(s, &r) == RR_OK);
	CHECK(rr_cert_set_put(s, &n3) == RR_OK);

	size_t bytes = rr_cert_set_bytes(s);

	r.last_day = 9;
	CHECK(rr_cert_set_put(s, &r) == RR_OK);
	r.last_day = 10;
	r.not_after = 5000;
	CHECK(rr_cert_set_put(s, &r) == RR_OK);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_LEAF, r.fp)->not_after == 2002);

	/* A later day replaces the row, a longer name included, and the neighbours keep theirs. */
	r.last_day = 11;
	r.name = "spiffe://a/b-longer";
	r.name_len = (uint16_t) strlen(r.name);
	CHECK(rr_cert_set_put(s, &r) == RR_OK);

	size_t n = 0;
	const rr_cert_row_t *rows = rr_cert_set_rows(s, &n);

	CHECK(n == 3 && rows[1].last_day == 11 && rows[1].not_after == 5000);
	CHECK(same_name(&rows[0], "spiffe://a/a") && same_name(&rows[1], "spiffe://a/b-longer"));
	CHECK(same_name(&rows[2], "spiffe://a/c"));
	CHECK(rr_cert_set_bytes(s) == bytes + 7);
	rr_cert_set_destroy(s);
	return 0;
}

static int test_limits(void)
{
	rr_cert_set_t *s = NULL;
	size_t one = RR_CERT_ROW_FIXED + 4;

	CHECK(rr_cert_set_create(3, 2 * one + 1, &s) == RR_OK);

	rr_cert_row_t a = row(RR_CERT_KIND_CA, 1, "CN=a", 1);
	rr_cert_row_t b = row(RR_CERT_KIND_CA, 2, "CN=b", 1);
	rr_cert_row_t c = row(RR_CERT_KIND_CA, 3, "CN=c", 1);

	CHECK(rr_cert_set_room(s, 2, 2 * one + 1) && !rr_cert_set_room(s, 2, 2 * one + 2));
	CHECK(!rr_cert_set_room(s, 4, 0));
	CHECK(rr_cert_set_put(s, &a) == RR_OK && rr_cert_set_put(s, &b) == RR_OK);
	CHECK(rr_cert_set_room(s, 1, 1) && !rr_cert_set_room(s, 1, 2));
	CHECK(rr_cert_set_put(s, &c) == RR_ERR_LIMIT);

	/* A replacement needs room only for what it adds. */
	a.last_day = 2;
	a.name = "CN=aa";
	a.name_len = 5;
	CHECK(rr_cert_set_put(s, &a) == RR_OK && rr_cert_set_bytes(s) == 2 * one + 1);
	b.last_day = 2;
	b.name = "CN=bb";
	b.name_len = 5;
	CHECK(rr_cert_set_put(s, &b) == RR_ERR_LIMIT);
	CHECK(rr_cert_set_find(s, RR_CERT_KIND_CA, b.fp)->last_day == 1);
	rr_cert_set_destroy(s);

	/* The row bound, with bytes to spare. */
	CHECK(rr_cert_set_create(2, 4096, &s) == RR_OK);
	CHECK(rr_cert_set_put(s, &a) == RR_OK && rr_cert_set_put(s, &b) == RR_OK);
	CHECK(rr_cert_set_put(s, &c) == RR_ERR_LIMIT);

	size_t n = 0;

	CHECK(rr_cert_set_rows(s, &n) != NULL && n == 2);
	rr_cert_set_clear(s);
	CHECK(rr_cert_set_rows(s, &n) != NULL && n == 0 && rr_cert_set_bytes(s) == 0);
	CHECK(rr_cert_set_put(s, &c) == RR_OK);
	const rr_cert_row_t *rows = rr_cert_set_rows(s, &n);

	CHECK(n == 1 && same_name(&rows[0], "CN=c"));
	rr_cert_set_destroy(s);

	/* A largest row fits a set of exactly its size. */
	static char big[RR_CERT_NAME_MAX];

	memset(big, 'n', sizeof(big));

	rr_cert_row_t r = row(RR_CERT_KIND_CA, 7, "x", 1);

	r.name = big;
	r.name_len = RR_CERT_NAME_MAX;
	CHECK(rr_cert_set_create(1, RR_CERT_ROW_MAX, &s) == RR_OK);
	CHECK(rr_cert_set_put(s, &r) == RR_OK && rr_cert_set_bytes(s) == RR_CERT_ROW_MAX);
	rr_cert_set_destroy(s);
	return 0;
}

static bool keep_odd(void *ctx, const rr_cert_row_t *r)
{
	(*(int *) ctx)++;
	return (r->fp[1] & 1u) != 0;
}

static int test_filter(void)
{
	rr_cert_set_t *s = NULL;
	static char names[10][16];

	CHECK(rr_cert_set_create(16, 4096, &s) == RR_OK);

	for (uint32_t id = 0; id < 10; id++) {
		snprintf(names[id], sizeof(names[id]), "CN=n%u%.*s", (unsigned) id, (int) id, "zzzzzzzzz");

		rr_cert_row_t r = row(RR_CERT_KIND_CA, id, names[id], 1);

		CHECK(rr_cert_set_put(s, &r) == RR_OK);
	}

	int calls = 0;

	rr_cert_set_filter(s, keep_odd, &calls);
	CHECK(calls == 10);

	size_t n = 0;
	const rr_cert_row_t *rows = rr_cert_set_rows(s, &n);
	size_t bytes = 0;

	CHECK(n == 5);

	for (size_t i = 0; i < n; i++) {
		CHECK(rows[i].fp[1] == 2 * i + 1 && same_name(&rows[i], names[2 * i + 1]));
		bytes += rr_cert_row_size(&rows[i]);
	}

	CHECK(rr_cert_set_bytes(s) == bytes);

	/* The freed name space is used again. */
	rr_cert_row_t r = row(RR_CERT_KIND_CA, 4, names[4], 1);

	CHECK(rr_cert_set_put(s, &r) == RR_OK);
	rows = rr_cert_set_rows(s, &n);
	CHECK(n == 6 && same_name(&rows[2], names[4]) && same_name(&rows[3], names[5]));
	rr_cert_set_destroy(s);
	return 0;
}

/* A plain model: one slot per id, checked against the set after every step. */
typedef struct model {
	bool used[MODEL_IDS];
	uint32_t day[MODEL_IDS];
	uint16_t len[MODEL_IDS];
} model_t;

static uint64_t rng = 88172645463325252ull;

static uint32_t next_rand(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t) (rng >> 32);
}

static bool keep_model(void *ctx, const rr_cert_row_t *r)
{
	model_t *m = ctx;
	uint32_t id = ((uint32_t) r->fp[0] << 8) | r->fp[1];
	bool keep = ((id + r->last_day) % 3u) != 0;

	if (!keep) {
		m->used[id] = false;
	}

	return keep;
}

static int same_as_model(const rr_cert_set_t *s, const model_t *m)
{
	size_t n = 0;
	const rr_cert_row_t *rows = rr_cert_set_rows(s, &n);
	size_t i = 0;
	size_t bytes = 0;

	for (uint32_t id = 0; id < MODEL_IDS; id++) {
		if (!m->used[id]) {
			continue;
		}

		CHECK(i < n && rows[i].fp[1] == id && rows[i].last_day == m->day[id]);
		CHECK(rows[i].name_len == m->len[id]);

		for (size_t k = 0; k < rows[i].name_len; k++) {
			CHECK(rows[i].name[k] == (char) ('a' + (id + rows[i].last_day) % 26u));
		}

		bytes += rr_cert_row_size(&rows[i]);
		i++;
	}

	CHECK(i == n && bytes == rr_cert_set_bytes(s));
	return 0;
}

static int test_model(void)
{
	rr_cert_set_t *s = NULL;
	model_t m;
	size_t max_bytes = 24u * (RR_CERT_ROW_FIXED + 40u);

	memset(&m, 0, sizeof(m));
	CHECK(rr_cert_set_create(32, max_bytes, &s) == RR_OK);

	for (int step = 0; step < 200000; step++) {
		uint32_t op = next_rand() % 50u;

		if (op == 0) {
			rr_cert_set_filter(s, keep_model, &m);
		} else if (op == 1 && next_rand() % 20u == 0) {
			rr_cert_set_clear(s);
			memset(&m, 0, sizeof(m));
		} else {
			uint32_t id = next_rand() % MODEL_IDS;
			uint32_t day = next_rand() % 16u;
			uint16_t len = (uint16_t) (1u + next_rand() % 80u);

			memset(name_buf[id], 'a' + (int) ((id + day) % 26u), len);

			rr_cert_row_t r = row(RR_CERT_KIND_CA, id, "x", day);

			r.name = name_buf[id];
			r.name_len = len;

			size_t count = 0;
			const rr_cert_row_t *before = rr_cert_set_rows(s, &count);

			CHECK(before != NULL);

			size_t have = rr_cert_set_bytes(s);
			size_t size = RR_CERT_ROW_FIXED + len;
			rr_status_t st = rr_cert_set_put(s, &r);

			if (m.used[id] && day <= m.day[id]) {
				CHECK(st == RR_OK);
			} else if (m.used[id]) {
				size_t old = RR_CERT_ROW_FIXED + m.len[id];
				bool fits = size <= old || size - old <= max_bytes - have;

				CHECK(st == (fits ? RR_OK : RR_ERR_LIMIT));

				if (fits) {
					m.day[id] = day;
					m.len[id] = len;
				}
			} else {
				bool fits = count < 32 && size <= max_bytes - have;

				CHECK(st == (fits ? RR_OK : RR_ERR_LIMIT));

				if (fits) {
					m.used[id] = true;
					m.day[id] = day;
					m.len[id] = len;
				}
			}
		}

		if (same_as_model(s, &m) != 0) {
			fprintf(stderr, "model differs at step %d\n", step);
			return 1;
		}
	}

	rr_cert_set_destroy(s);
	return 0;
}

int main(void)
{
	int fails = 0;

	fails += test_create();
	fails += test_order_and_find();
	fails += test_later_day_wins();
	fails += test_limits();
	fails += test_filter();
	fails += test_model();

	if (fails != 0) {
		fprintf(stderr, "%d test(s) failed\n", fails);
		return 1;
	}

	printf("cert_set: all tests passed\n");
	return 0;
}
