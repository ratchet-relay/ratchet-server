#include <stdio.h>
#include <string.h>

#include "ratchet/format/cert_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/txn/apply.h"
#include "ratchet/txn/replay.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "test_apply_certs.d"
#define LOG_DIR DIR_NAME "/log"
#define GROUP 0u
#define BATCH 400u

static uint8_t entry_buf[RR_CERT_SEEN_MAX_BYTES];
static char names[RR_CERT_ROWS_MAX + 1][24];

/* The fingerprint of id: ids ascend in key order. */
static void fp_of(uint32_t id, uint8_t *fp)
{
	memset(fp, 0xA5, RR_CERT_FP_BYTES);
	fp[0] = (uint8_t) (id >> 24);
	fp[1] = (uint8_t) (id >> 16);
	fp[2] = (uint8_t) (id >> 8);
	fp[3] = (uint8_t) id;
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

static rr_cert_del_t del(uint8_t kind, uint32_t id)
{
	rr_cert_del_t d;

	d.kind = kind;
	fp_of(id, d.fp);
	return d;
}

/* An entry with no payload when the rows do not encode. */
static rr_txlog_entry_t seen_entry(uint64_t index, const rr_cert_row_t *puts, size_t put_count,
                                   const rr_cert_del_t *dels, size_t del_count)
{
	rr_txlog_entry_t e = {.index = index, .term = 1, .kind = RR_TXLOG_CERT_SEEN, .group_id = GROUP};
	rr_cert_seen_t s = {puts, put_count, dels, del_count};
	size_t len = 0;

	if (rr_cert_seen_encode(&s, entry_buf, sizeof(entry_buf), &len) != RR_OK) {
		len = 0;
	}

	e.payload = entry_buf;
	e.payload_len = (uint32_t) len;
	return e;
}

static int apply_seen(rr_apply_t *a, uint64_t index, const rr_cert_row_t *puts, size_t put_count,
                      const rr_cert_del_t *dels, size_t del_count)
{
	rr_txlog_entry_t e = seen_entry(index, puts, put_count, dels, del_count);

	CHECK(e.payload_len > 0 && rr_apply_entry(a, &e) == RR_OK);
	return 0;
}

/* The entry at index was ignored: the table still has count rows of version. */
static int ignored(const rr_apply_t *a, uint64_t index, size_t count, uint64_t version)
{
	rr_status_t st = RR_OK;
	size_t n = 0;
	uint64_t v = 0;

	CHECK(rr_apply_cert_result(a, &st) == index && st == RR_ERR_INVALID);
	const rr_cert_row_t *rows = rr_apply_certs(a, &n, &v);

	CHECK((rows != NULL) == (count > 0) && n == count && v == version);
	CHECK(rr_apply_applied_index(a) == index);
	return 0;
}

static int row_is(const rr_cert_row_t *r, uint8_t kind, uint32_t id, const char *name, uint32_t day)
{
	rr_cert_row_t want = row(kind, id, name, day);

	CHECK(r->kind == kind && r->last_day == day && r->name_len == want.name_len);
	CHECK(memcmp(r->name, name, want.name_len) == 0);
	CHECK(memcmp(r->fp, want.fp, RR_CERT_FP_BYTES) == 0 && r->not_after == want.not_after);
	return 0;
}

static int test_puts_and_deletes(void)
{
	rr_apply_t *a = NULL;
	rr_status_t st = RR_OK;
	size_t n = 0;
	uint64_t v = 0;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);
	CHECK(rr_apply_cert_result(a, &st) == 0);
	CHECK(rr_apply_certs(a, &n, &v) == NULL && n == 0 && v == 0);

	rr_cert_row_t p[3] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 10),
	                      row(RR_CERT_KIND_LEAF, 2, "spiffe://o/a", 10),
	                      row(RR_CERT_KIND_CA, 3, "CN=ca", 10)};

	CHECK(apply_seen(a, 1, p, 3, NULL, 0) == 0);
	CHECK(rr_apply_cert_result(a, &st) == 1 && st == RR_OK);

	const rr_cert_row_t *r = rr_apply_certs(a, &n, &v);

	CHECK(n == 3 && v == 1);
	CHECK(row_is(&r[0], RR_CERT_KIND_LEAF, 2, "spiffe://o/a", 10) == 0);
	CHECK(row_is(&r[1], RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 10) == 0);
	CHECK(row_is(&r[2], RR_CERT_KIND_CA, 3, "CN=ca", 10) == 0);

	/* A put of a key that is there replaces its row. */
	rr_cert_row_t again = row(RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 11);
	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 2);

	CHECK(apply_seen(a, 2, &again, 1, &d, 1) == 0);
	r = rr_apply_certs(a, &n, &v);
	CHECK(n == 2 && v == 2);
	CHECK(row_is(&r[0], RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 11) == 0);
	CHECK(row_is(&r[1], RR_CERT_KIND_CA, 3, "CN=ca", 10) == 0);

	/* The same fingerprint as a CA is another key. */
	rr_cert_row_t ca = row(RR_CERT_KIND_CA, 1, "CN=other", 12);

	CHECK(apply_seen(a, 3, &ca, 1, NULL, 0) == 0);
	r = rr_apply_certs(a, &n, &v);
	CHECK(n == 3 && v == 3 && row_is(&r[0], RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 11) == 0);

	d = del(RR_CERT_KIND_CA, 1);
	CHECK(apply_seen(a, 4, NULL, 0, &d, 1) == 0);
	r = rr_apply_certs(a, &n, &v);
	CHECK(n == 2 && v == 4 && row_is(&r[0], RR_CERT_KIND_LEAF, 1, "spiffe://o/b", 11) == 0);

	/* Other kinds leave the table and its result alone. */
	rr_txlog_entry_t noop = {.index = 5, .term = 1, .kind = RR_TXLOG_NOOP};

	CHECK(rr_apply_entry(a, &noop) == RR_OK);
	CHECK(rr_apply_cert_result(a, &st) == 4 && rr_apply_certs(a, &n, &v) != NULL && v == 4);
	rr_apply_destroy(a);
	return 0;
}

/* A fifth leaf of a principal is refused whole; a CA subject has no such bound. */
static int test_principal_bound(void)
{
	rr_apply_t *a = NULL;
	rr_cert_row_t p[5];
	rr_status_t st = RR_OK;
	size_t n = 0;
	uint64_t v = 0;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	for (uint32_t i = 0; i < 4; i++) {
		p[i] = row(RR_CERT_KIND_LEAF, i + 1, "spiffe://o/x", 5);
	}

	CHECK(apply_seen(a, 1, p, 4, NULL, 0) == 0);

	rr_cert_row_t fifth[2] = {row(RR_CERT_KIND_LEAF, 9, "spiffe://o/x", 6),
	                          row(RR_CERT_KIND_LEAF, 10, "spiffe://o/y", 6)};

	CHECK(apply_seen(a, 2, fifth, 2, NULL, 0) == 0);
	CHECK(ignored(a, 2, 4, 1) == 0);

	/* With one of the four deleted in the same entry, the fifth fits. */
	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 1);

	CHECK(apply_seen(a, 3, fifth, 2, &d, 1) == 0);
	CHECK(rr_apply_cert_result(a, &st) == 3 && st == RR_OK);
	CHECK(rr_apply_certs(a, &n, &v) != NULL && n == 5 && v == 3);

	for (uint32_t i = 0; i < 5; i++) {
		p[i] = row(RR_CERT_KIND_CA, 100 + i, "CN=same", 5);
	}

	CHECK(apply_seen(a, 4, p, 5, NULL, 0) == 0);
	CHECK(rr_apply_certs(a, &n, &v) != NULL && n == 10 && v == 4);
	rr_apply_destroy(a);
	return 0;
}

/* A delete of a missing row is refused, and so is the rest of its entry. */
static int test_delete_missing(void)
{
	rr_apply_t *a = NULL;
	size_t n = 0;
	uint64_t v = 0;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 7);

	CHECK(apply_seen(a, 1, NULL, 0, &d, 1) == 0);
	CHECK(ignored(a, 1, 0, 0) == 0);

	rr_cert_row_t p = row(RR_CERT_KIND_LEAF, 7, "spiffe://o/x", 5);

	CHECK(apply_seen(a, 2, &p, 1, NULL, 0) == 0);

	/* The key is there, but as a leaf, not as a CA. */
	rr_cert_row_t q = row(RR_CERT_KIND_LEAF, 8, "spiffe://o/y", 5);

	d = del(RR_CERT_KIND_CA, 7);
	CHECK(apply_seen(a, 3, &q, 1, &d, 1) == 0);
	CHECK(ignored(a, 3, 1, 2) == 0);

	d = del(RR_CERT_KIND_LEAF, 7);
	CHECK(apply_seen(a, 4, &q, 1, &d, 1) == 0);

	const rr_cert_row_t *r = rr_apply_certs(a, &n, &v);

	CHECK(n == 1 && v == 4 && row_is(&r[0], RR_CERT_KIND_LEAF, 8, "spiffe://o/y", 5) == 0);
	rr_apply_destroy(a);
	return 0;
}

/* Fill the table with one leaf per principal, ids 1 to RR_CERT_ROWS_MAX, from index 1 on. */
static int fill(rr_apply_t *a, uint64_t *index)
{
	static rr_cert_row_t p[BATCH];
	uint32_t id = 1;

	while (id <= RR_CERT_ROWS_MAX) {
		size_t k = 0;

		for (; k < BATCH && id <= RR_CERT_ROWS_MAX; k++, id++) {
			p[k] = row(RR_CERT_KIND_LEAF, id, names[id], 1);
		}

		CHECK(apply_seen(a, (*index)++, p, k, NULL, 0) == 0);
	}

	return 0;
}

static int test_rows_bound(void)
{
	rr_apply_t *a = NULL;
	uint64_t index = 1;
	rr_status_t st = RR_OK;
	size_t n = 0;
	uint64_t v = 0;

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);
	CHECK(fill(a, &index) == 0);
	CHECK(rr_apply_certs(a, &n, &v) != NULL && n == RR_CERT_ROWS_MAX && v == index - 1);

	uint64_t full_version = v;
	rr_cert_row_t extra = row(RR_CERT_KIND_CA, 1, "CN=extra", 2);

	CHECK(apply_seen(a, index, &extra, 1, NULL, 0) == 0);
	CHECK(ignored(a, index, RR_CERT_ROWS_MAX, full_version) == 0);
	index++;

	/* A put of a key that is there does not grow the table. */
	rr_cert_row_t again = row(RR_CERT_KIND_LEAF, 5, names[5], 2);

	CHECK(apply_seen(a, index++, &again, 1, NULL, 0) == 0);
	CHECK(rr_apply_cert_result(a, &st) == index - 1 && st == RR_OK);

	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 1);

	CHECK(apply_seen(a, index, &extra, 1, &d, 1) == 0);
	CHECK(rr_apply_certs(a, &n, &v) != NULL && n == RR_CERT_ROWS_MAX && v == index);
	rr_apply_destroy(a);
	return 0;
}

/* A payload that does not decode stops apply. */
static int test_bad_payload(void)
{
	rr_apply_t *a = NULL;
	rr_cert_row_t p = row(RR_CERT_KIND_LEAF, 1, "spiffe://o/x", 5);
	rr_txlog_entry_t e = seen_entry(1, &p, 1, NULL, 0);

	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);
	e.payload_len--;
	CHECK(rr_apply_entry(a, &e) == RR_ERR_CORRUPT);
	e = seen_entry(1, &p, 1, NULL, 0);
	CHECK(rr_apply_entry(a, &e) == RR_ERR_IO && rr_apply_applied_index(a) == 0);
	rr_apply_destroy(a);
	return 0;
}

static rr_status_t unlink_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);
	rr_file_unlink(path);
	return RR_OK;
}

static void clean(void)
{
	if (rr_dir_list(LOG_DIR, unlink_visit, LOG_DIR) == RR_OK) {
		rr_dir_remove(LOG_DIR);
	}

	if (rr_dir_list(DIR_NAME, unlink_visit, DIR_NAME) == RR_OK) {
		rr_dir_remove(DIR_NAME);
	}
}

/* The checkpoint keeps the table, and an apply seeded from it goes on from there. */
static int test_checkpoint(void)
{
	rr_apply_t *a = NULL;
	rr_apply_t *b = NULL;
	rr_meta_t m;
	rr_meta_t loaded;
	size_t n = 0;
	uint64_t v = 0;

	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	CHECK(rr_apply_create(0, NULL, &a) == RR_OK);

	rr_cert_row_t p[2] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://o/x", 5),
	                      row(RR_CERT_KIND_CA, 2, "CN=ca", 5)};

	CHECK(apply_seen(a, 1, p, 2, NULL, 0) == 0);

	rr_txlog_entry_t noop = {.index = 2, .term = 1, .kind = RR_TXLOG_NOOP};

	CHECK(rr_apply_entry(a, &noop) == RR_OK);
	rr_meta_init(&m, GROUP);
	CHECK(rr_apply_checkpoint(a, &m) == RR_OK);
	CHECK(m.cert_version == 1 && m.cert_count == 2);
	CHECK(rr_meta_save(DIR_NAME, &m) == RR_OK);
	CHECK(rr_meta_load(DIR_NAME, GROUP, &loaded) == RR_OK);

	CHECK(rr_apply_create(loaded.applied_index, NULL, &b) == RR_OK);
	CHECK(rr_apply_certs_load(b, &loaded) == RR_OK);
	rr_meta_free(&loaded);

	const rr_cert_row_t *r = rr_apply_certs(b, &n, &v);

	CHECK(n == 2 && v == 1);
	CHECK(row_is(&r[0], RR_CERT_KIND_LEAF, 1, "spiffe://o/x", 5) == 0);
	CHECK(row_is(&r[1], RR_CERT_KIND_CA, 2, "CN=ca", 5) == 0);

	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 1);

	CHECK(apply_seen(b, 3, NULL, 0, &d, 1) == 0);
	r = rr_apply_certs(b, &n, &v);
	CHECK(n == 1 && v == 3 && row_is(&r[0], RR_CERT_KIND_CA, 2, "CN=ca", 5) == 0);

	/* A table that empties is saved empty, at its version. */
	d = del(RR_CERT_KIND_CA, 2);
	CHECK(apply_seen(b, 4, NULL, 0, &d, 1) == 0);
	CHECK(rr_apply_checkpoint(b, &m) == RR_OK);
	CHECK(m.cert_version == 4 && m.cert_count == 0);

	rr_meta_free(&m);
	rr_apply_destroy(a);
	rr_apply_destroy(b);
	clean();
	return 0;
}

static int append(rr_txlog_t *log, uint64_t index, const rr_cert_row_t *puts, size_t put_count,
                  const rr_cert_del_t *dels, size_t del_count)
{
	rr_txlog_entry_t e = seen_entry(index, puts, put_count, dels, del_count);
	uint64_t first = 0;

	e.term = 1;
	CHECK(e.payload_len > 0 && rr_txlog_append(log, &e, 1, &first) == RR_OK && first == index);
	CHECK(rr_txlog_sync(log) == RR_OK);
	return 0;
}

static rr_status_t replay(rr_txlog_t *log, rr_replay_result_t *res)
{
	rr_replay_config_t cfg = {0};

	cfg.log = log;
	cfg.meta_dir = DIR_NAME;
	cfg.group_id = GROUP;
	return rr_replay_run(&cfg, res);
}

/* A restart replays CERT_SEEN entries from the log on top of the table in the checkpoint. */
static int test_replay(void)
{
	rr_txlog_t *log = NULL;
	rr_txlog_config_t cfg = {.dir = LOG_DIR, .group_id = GROUP, .file_bytes = 1024u * 1024u};
	rr_replay_result_t res;
	size_t n = 0;
	uint64_t v = 0;

	clean();
	CHECK(rr_dir_create_all(DIR_NAME) == RR_OK);
	CHECK(rr_txlog_open(&cfg, &log) == RR_OK);

	rr_cert_row_t p[2] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://o/x", 5),
	                      row(RR_CERT_KIND_LEAF, 2, "spiffe://o/y", 5)};
	rr_cert_del_t d = del(RR_CERT_KIND_LEAF, 9);

	CHECK(append(log, 1, p, 2, NULL, 0) == 0);
	CHECK(append(log, 2, NULL, 0, &d, 1) == 0);
	CHECK(replay(log, &res) == RR_OK);
	CHECK(ignored(res.apply, 2, 2, 1) == 0);
	CHECK(res.meta.cert_version == 1 && res.meta.cert_count == 2);
	rr_replay_result_free(&res);

	d = del(RR_CERT_KIND_LEAF, 1);
	CHECK(append(log, 3, NULL, 0, &d, 1) == 0);
	CHECK(replay(log, &res) == RR_OK && res.entries_applied == 1);

	const rr_cert_row_t *r = rr_apply_certs(res.apply, &n, &v);

	CHECK(n == 1 && v == 3 && row_is(&r[0], RR_CERT_KIND_LEAF, 2, "spiffe://o/y", 5) == 0);
	rr_replay_result_free(&res);
	rr_txlog_close(log);
	clean();
	return 0;
}

int main(void)
{
	for (uint32_t i = 0; i <= RR_CERT_ROWS_MAX; i++) {
		snprintf(names[i], sizeof(names[i]), "spiffe://o/s%04u", (unsigned) i);
	}

	return test_puts_and_deletes() || test_principal_bound() || test_delete_missing() ||
	       test_rows_bound() || test_bad_payload() || test_checkpoint() || test_replay();
}
