#include <openssl/evp.h>
#include <openssl/x509.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/net/cert_capture.h"
#include "testpki.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PRINCIPAL "spiffe://rr.test/svc/orders"
#define DAY 20427u

/* The DER of up to RR_NET_CERT_CHAIN_MAX + 1 certificates, the leaf first. */
typedef struct chain {
	uint8_t *der[RR_NET_CERT_CHAIN_MAX + 1];
	size_t len[RR_NET_CERT_CHAIN_MAX + 1];
	size_t count;
} chain_t;

static uint8_t rec[RR_NET_CERT_RECORD_MAX + 1];

static int add(chain_t *c, const X509 *x)
{
	unsigned char *buf = NULL;
	int n = i2d_X509(x, &buf);

	if (n <= 0) {
		return 1;
	}

	c->der[c->count] = buf;
	c->len[c->count] = (size_t) n;
	c->count++;
	return 0;
}

static void chain_free(chain_t *c)
{
	for (size_t i = 0; i < c->count; i++) {
		OPENSSL_free(c->der[i]);
	}

	memset(c, 0, sizeof(*c));
}

static rr_status_t record(const chain_t *c, size_t count, uint8_t keep, size_t cap, size_t *len)
{
	return rr_net_cert_der_record((const uint8_t *const *) c->der, c->len, count, PRINCIPAL, DAY,
	                              keep, rec, cap, len);
}

static int sha256(const chain_t *c, size_t i, uint8_t *fp)
{
	unsigned int n = 0;

	return EVP_Digest(c->der[i], c->len[i], fp, &n, EVP_sha256(), NULL) == 1 && n == 32 ? 0 : 1;
}

/* Decode the rows of rec into rows (at most cap) and return their count, or -1. */
static int rows_of(size_t len, rr_cert_row_t *rows, int cap)
{
	size_t at = 1;
	int n = 0;

	for (; at < len && n < cap; n++) {
		size_t used = 0;

		if (rr_cert_row_decode(rec + at, len - at, &rows[n], &used) != RR_OK) {
			return -1;
		}

		at += used;
	}

	return at == len && n == rec[0] ? n : -1;
}

static bool name_is(const rr_cert_row_t *r, const char *want)
{
	return r->name_len == strlen(want) && memcmp(r->name, want, r->name_len) == 0;
}

static int test_times(void)
{
	static const struct {
		const char *text;
		int64_t want;
	} cases[] = {{"20270101000000Z", 1798761600},
	             {"19500101000000Z", -631152000},
	             {"21000301000000Z", 4107542400},
	             {"99991231000000Z", 253402214400},
	             {"20270101013005Z", 1798761600 + 3600 + 1805}};
	rrt_ca_t ca;

	CHECK(rrt_ca_create(&ca, "times-ca") == 0);

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		X509 *x = rrt_issue_x509(&ca, PRINCIPAL, -60, 86400);
		chain_t c;
		int64_t nb = 0;
		int64_t na = 0;
		uint8_t fp[RR_CERT_FP_BYTES];
		uint8_t want_fp[RR_CERT_FP_BYTES];

		memset(&c, 0, sizeof(c));
		CHECK(x != NULL);
		CHECK(ASN1_TIME_set_string_X509(X509_getm_notAfter(x), cases[i].text) == 1);
		CHECK(ASN1_TIME_set_string_X509(X509_getm_notBefore(x), "19491231235959Z") == 1);
		CHECK(add(&c, x) == 0);
		CHECK(rr_net_cert_der_id(c.der[0], c.len[0], &nb, &na, fp) == RR_OK);
		CHECK(na == cases[i].want);
		CHECK(nb == -631152001);
		CHECK(sha256(&c, 0, want_fp) == 0 && memcmp(fp, want_fp, sizeof(fp)) == 0);
		chain_free(&c);
		X509_free(x);
	}

	uint8_t junk[16] = {0x30, 0x03, 0x02, 0x01, 0x01};
	int64_t nb = 0;
	int64_t na = 0;
	uint8_t fp[RR_CERT_FP_BYTES];

	CHECK(rr_net_cert_der_id(junk, sizeof(junk), &nb, &na, fp) == RR_ERR_INVALID);
	rrt_ca_free(&ca);
	return 0;
}

static int test_chain(void)
{
	rrt_ca_t root;
	rrt_ca_t mid;
	rrt_ca_t low;
	chain_t c;
	rr_cert_row_t rows[RR_NET_CERT_CHAIN_MAX];
	uint8_t fp[4][RR_CERT_FP_BYTES];
	uint8_t zero[RR_CERT_FP_BYTES];
	size_t len = 0;

	memset(&c, 0, sizeof(c));
	memset(zero, 0, sizeof(zero));
	CHECK(rrt_ca_create(&root, "Capture Root") == 0);
	CHECK(rrt_ca_create_sub(&mid, &root, "Capture Mid", -1, NULL) == 0);
	CHECK(rrt_ca_create_sub(&low, &mid, "Capture Low", -1, NULL) == 0);

	X509 *leaf = rrt_issue_x509(&low, PRINCIPAL, -60, 30 * 86400);

	CHECK(leaf != NULL);
	CHECK(add(&c, leaf) == 0 && add(&c, low.cert) == 0 && add(&c, mid.cert) == 0 &&
	      add(&c, root.cert) == 0);

	for (size_t i = 0; i < 4; i++) {
		CHECK(sha256(&c, i, fp[i]) == 0);
	}

	CHECK(record(&c, 4, 0xFF, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 3);
	CHECK(rows[0].kind == RR_CERT_KIND_LEAF && name_is(&rows[0], PRINCIPAL));
	CHECK(rows[0].flags == 0 && rows[0].last_day == DAY);
	CHECK(rows[0].not_after - rows[0].not_before == 30 * 86400 + 60);
	CHECK(memcmp(rows[0].fp, fp[0], RR_CERT_FP_BYTES) == 0);
	CHECK(memcmp(rows[0].issuer, fp[1], RR_CERT_FP_BYTES) == 0);
	CHECK(rows[1].kind == RR_CERT_KIND_CA && name_is(&rows[1], "CN=Capture Low"));
	CHECK(memcmp(rows[1].fp, fp[1], RR_CERT_FP_BYTES) == 0);
	CHECK(memcmp(rows[1].issuer, fp[2], RR_CERT_FP_BYTES) == 0);
	CHECK(rows[2].kind == RR_CERT_KIND_CA && name_is(&rows[2], "CN=Capture Mid"));
	CHECK(memcmp(rows[2].fp, fp[2], RR_CERT_FP_BYTES) == 0);
	CHECK(memcmp(rows[2].issuer, fp[3], RR_CERT_FP_BYTES) == 0);
	CHECK(rows[2].last_day == DAY && rows[2].flags == 0);

	/* The keep mask picks rows; the anchor bit gives none. */
	CHECK(record(&c, 4, 0x02, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
	CHECK(rows[0].kind == RR_CERT_KIND_CA && memcmp(rows[0].fp, fp[1], RR_CERT_FP_BYTES) == 0);
	CHECK(record(&c, 4, 0x08, sizeof(rec), &len) == RR_ERR_INVALID);
	CHECK(record(&c, 4, 0x00, sizeof(rec), &len) == RR_ERR_INVALID);

	/* Leaf straight under the anchor: one row, the anchor as issuer. */
	chain_t two;

	memset(&two, 0, sizeof(two));
	X509 *direct = rrt_issue_x509(&root, PRINCIPAL, -60, 86400);

	CHECK(direct != NULL && add(&two, direct) == 0 && add(&two, root.cert) == 0);
	CHECK(rr_net_cert_der_record((const uint8_t *const *) two.der, two.len, 2, PRINCIPAL, DAY, 0xFF,
	                             rec, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
	CHECK(memcmp(rows[0].issuer, fp[3], RR_CERT_FP_BYTES) == 0);

	/* A chain of one certificate: its leaf row has no issuer. */
	CHECK(rr_net_cert_der_record((const uint8_t *const *) two.der, two.len, 1, PRINCIPAL, DAY, 0x01,
	                             rec, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
	CHECK(memcmp(rows[0].issuer, zero, RR_CERT_FP_BYTES) == 0);

	/* Room for the count and every row, not one byte less. */
	CHECK(record(&c, 4, 0xFF, sizeof(rec), &len) == RR_OK);
	size_t need = len;

	CHECK(record(&c, 4, 0xFF, need, &len) == RR_OK && len == need);
	CHECK(record(&c, 4, 0xFF, need - 1, &len) == RR_ERR_INVALID);
	CHECK(record(&c, 0, 0xFF, sizeof(rec), &len) == RR_ERR_INVALID);

	chain_free(&two);
	chain_free(&c);
	X509_free(direct);
	X509_free(leaf);
	rrt_ca_free(&low);
	rrt_ca_free(&mid);
	rrt_ca_free(&root);
	return 0;
}

static int test_chain_max(void)
{
	rrt_ca_t ca;
	chain_t c;
	size_t len = 0;

	memset(&c, 0, sizeof(c));
	CHECK(rrt_ca_create(&ca, "Max") == 0);

	for (size_t i = 0; i < RR_NET_CERT_CHAIN_MAX + 1; i++) {
		CHECK(add(&c, ca.cert) == 0);
	}

	CHECK(record(&c, RR_NET_CERT_CHAIN_MAX, 0xFF, sizeof(rec), &len) == RR_OK);
	CHECK(rec[0] == RR_NET_CERT_CHAIN_MAX - 1);
	CHECK(record(&c, RR_NET_CERT_CHAIN_MAX + 1, 0xFF, sizeof(rec), &len) == RR_ERR_INVALID);

	/* The longest chain: five rows, the anchor never pending. */
	rr_net_cert_cache_t *cache = NULL;
	rr_net_cert_capture_t res;

	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);
	CHECK(rr_net_cert_der_capture(cache, (const uint8_t *const *) c.der, c.len,
	                              RR_NET_CERT_CHAIN_MAX, PRINCIPAL, 1798761600, rec,
	                              &res) == RR_OK);
	CHECK(res.len > 0 && rec[0] == RR_NET_CERT_CHAIN_MAX - 1);
	rr_net_cert_cache_commit(cache);
	CHECK(rr_net_cert_der_capture(cache, (const uint8_t *const *) c.der, c.len,
	                              RR_NET_CERT_CHAIN_MAX + 1, PRINCIPAL, 1798761600, rec,
	                              &res) == RR_ERR_INVALID);
	rr_net_cert_cache_destroy(cache);

	chain_free(&c);
	rrt_ca_free(&ca);
	return 0;
}

/* A subject of more than RR_CERT_NAME_MAX bytes is cut; a byte above 0x7E is escaped. */
static int test_names(void)
{
	rrt_ca_t ca;
	rrt_ca_t sub;
	chain_t c;
	rr_cert_row_t rows[RR_NET_CERT_CHAIN_MAX];
	size_t len = 0;
	char unit[61];

	memset(&c, 0, sizeof(c));
	memset(unit, 'u', sizeof(unit) - 1);
	unit[sizeof(unit) - 1] = '\0';
	CHECK(rrt_ca_create(&ca, "Names") == 0);
	CHECK(rrt_ca_create_sub(&sub, &ca, "Long", -1, NULL) == 0);

	X509_NAME *name = X509_NAME_new();

	for (int i = 0; name != NULL && i < 40; i++) {
		CHECK(X509_NAME_add_entry_by_txt(name, "OU", MBSTRING_ASC, (const unsigned char *) unit, -1,
		                                 -1, 0) == 1);
	}

	CHECK(name != NULL && X509_set_subject_name(sub.cert, name) == 1);
	X509_NAME_free(name);

	X509 *leaf = rrt_issue_x509(&sub, PRINCIPAL, -60, 86400);

	CHECK(leaf != NULL && add(&c, leaf) == 0 && add(&c, sub.cert) == 0 && add(&c, ca.cert) == 0);
	CHECK(record(&c, 3, 0x02, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
	CHECK(rows[0].name_len == RR_CERT_NAME_MAX && rows[0].flags == RR_CERT_FLAG_NAME_CUT);
	CHECK(memcmp(rows[0].name, "OU=uuu", 6) == 0);

	name = X509_NAME_new();
	CHECK(name != NULL &&
	      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
	                                 (const unsigned char *) "Caf\xC3\xA9, \"Root\"", -1, -1,
	                                 0) == 1 &&
	      X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (const unsigned char *) "Acme", -1,
	                                 -1, 0) == 1);
	CHECK(X509_set_subject_name(sub.cert, name) == 1);
	X509_NAME_free(name);
	chain_free(&c);
	CHECK(add(&c, leaf) == 0 && add(&c, sub.cert) == 0 && add(&c, ca.cert) == 0);
	CHECK(record(&c, 3, 0x02, sizeof(rec), &len) == RR_OK);
	CHECK(rows_of(len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
	CHECK(rows[0].flags == 0);
	CHECK(name_is(&rows[0], "O=Acme,CN=Caf\\C3\\A9\\, \\\"Root\\\""));

	chain_free(&c);
	X509_free(leaf);
	rrt_ca_free(&sub);
	rrt_ca_free(&ca);
	return 0;
}

static int warn_lines;

static void count_warns(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(len);

	if (level == RR_LOG_WARN && strstr(line, "a client certificate expires in") != NULL) {
		warn_lines++;
	}
}

/* Capture the first count certificates of c at now; *rows is the row count, 0 for none. */
static int capture(rr_net_cert_cache_t *cache, const chain_t *c, size_t count, int64_t now,
                   int *rows, bool *warned)
{
	rr_net_cert_capture_t res;
	rr_cert_row_t r[RR_NET_CERT_CHAIN_MAX];

	CHECK(rr_net_cert_der_capture(cache, (const uint8_t *const *) c->der, c->len, count, PRINCIPAL,
	                              now, rec, &res) == RR_OK);
	*rows = res.len == 0 ? 0 : rows_of(res.len, r, RR_NET_CERT_CHAIN_MAX);
	*warned = res.warned;
	CHECK(*rows >= 0);
	return 0;
}

/* The start of the UTC day after the not-before of certificate i of c. */
static int64_t next_day(const chain_t *c, size_t i)
{
	int64_t nb = 0;
	int64_t na = 0;
	uint8_t fp[RR_CERT_FP_BYTES];

	if (rr_net_cert_der_id(c->der[i], c->len[i], &nb, &na, fp) != RR_OK) {
		return 0;
	}

	return (nb / 86400 + 1) * 86400;
}

static int test_cache(void)
{
	rrt_ca_t root;
	rrt_ca_t mid;
	rr_net_cert_cache_t *cache = NULL;
	chain_t a;
	chain_t b;
	chain_t s;
	int rows = 0;
	bool warned = false;

	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	memset(&s, 0, sizeof(s));
	CHECK(rrt_ca_create(&root, "Cache Root") == 0);
	CHECK(rrt_ca_create_sub(&mid, &root, "Cache Mid", -1, NULL) == 0);
	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);

	X509 *la = rrt_issue_x509(&mid, PRINCIPAL, -60, 90 * 86400);
	X509 *lb = rrt_issue_x509(&mid, PRINCIPAL, -60, 90 * 86400);
	X509 *ls = rrt_issue_x509(&mid, PRINCIPAL, 0, 86399);

	CHECK(la != NULL && lb != NULL && ls != NULL);
	CHECK(add(&a, la) == 0 && add(&a, mid.cert) == 0 && add(&a, root.cert) == 0);
	CHECK(add(&b, lb) == 0 && add(&b, mid.cert) == 0 && add(&b, root.cert) == 0);
	CHECK(add(&s, ls) == 0 && add(&s, mid.cert) == 0 && add(&s, root.cert) == 0);

	int64_t day1 = next_day(&a, 0);

	/* A capture that is never committed leaves nothing marked. */
	CHECK(capture(cache, &b, 3, day1, &rows, &warned) == 0 && rows == 2);

	/* Not committed: the rows go out again. */
	CHECK(capture(cache, &a, 3, day1, &rows, &warned) == 0 && rows == 2 && !warned);
	CHECK(capture(cache, &a, 3, day1 + 10, &rows, &warned) == 0 && rows == 2);
	rr_net_cert_cache_commit(cache);
	CHECK(capture(cache, &a, 3, day1 + 20, &rows, &warned) == 0 && rows == 0);
	CHECK(capture(cache, &a, 3, day1 + 86399, &rows, &warned) == 0 && rows == 0);

	/* A new leaf under a CA sent today: the leaf row only. */
	CHECK(capture(cache, &b, 3, day1 + 30, &rows, &warned) == 0 && rows == 1);
	rr_net_cert_cache_commit(cache);
	CHECK(capture(cache, &b, 3, day1 + 40, &rows, &warned) == 0 && rows == 0);

	/* The next day sends both again. */
	CHECK(capture(cache, &a, 3, day1 + 86400, &rows, &warned) == 0 && rows == 2);
	rr_net_cert_cache_commit(cache);
	CHECK(capture(cache, &b, 3, day1 + 86401, &rows, &warned) == 0 && rows == 1);

	/* A short-lived leaf: its CA only, and nothing once the CA is sent. */
	CHECK(capture(cache, &s, 3, day1 + 2 * 86400, &rows, &warned) == 0 && rows == 1 && !warned);
	rr_net_cert_cache_commit(cache);
	CHECK(capture(cache, &s, 3, day1 + 2 * 86400 + 1, &rows, &warned) == 0 && rows == 0);
	CHECK(capture(cache, &s, 1, day1 + 2 * 86400 + 2, &rows, &warned) == 0 && rows == 0);

	/* A capture before the second day of 1970 has no day. */
	rr_net_cert_capture_t res;

	CHECK(rr_net_cert_der_capture(cache, (const uint8_t *const *) a.der, a.len, 3, PRINCIPAL, 86399,
	                              rec, &res) == RR_ERR_INVALID);

	chain_free(&a);
	chain_free(&b);
	chain_free(&s);
	X509_free(la);
	X509_free(lb);
	X509_free(ls);
	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&mid);
	rrt_ca_free(&root);
	return 0;
}

/* A lifetime of exactly RR_NET_CERT_SHORT_SECONDS is recorded; one second less is not. */
static int test_short_bound(void)
{
	rrt_ca_t ca;
	rr_net_cert_cache_t *cache = NULL;
	chain_t day;
	chain_t less;
	int rows = 0;
	bool warned = false;

	memset(&day, 0, sizeof(day));
	memset(&less, 0, sizeof(less));
	CHECK(rrt_ca_create(&ca, "Short") == 0);
	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);

	X509 *x = rrt_issue_x509(&ca, PRINCIPAL, 0, RR_NET_CERT_SHORT_SECONDS);
	X509 *y = rrt_issue_x509(&ca, PRINCIPAL, 0, RR_NET_CERT_SHORT_SECONDS - 1);

	CHECK(x != NULL && y != NULL && add(&day, x) == 0 && add(&less, y) == 0);

	int64_t now = next_day(&day, 0) - 100;

	CHECK(capture(cache, &day, 1, now, &rows, &warned) == 0 && rows == 1 && warned);
	CHECK(capture(cache, &less, 1, now, &rows, &warned) == 0 && rows == 0 && !warned);

	chain_free(&day);
	chain_free(&less);
	X509_free(x);
	X509_free(y);
	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&ca);
	return 0;
}

/* The WARN: once per certificate per day, sent or not; never far from expiry. */
static int test_warn(void)
{
	rrt_ca_t ca;
	rr_net_cert_cache_t *cache = NULL;
	chain_t soon;
	int rows = 0;
	bool warned = false;

	memset(&soon, 0, sizeof(soon));
	CHECK(rrt_ca_create(&ca, "Warn") == 0);
	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);

	X509 *x = rrt_issue_x509(&ca, PRINCIPAL, -60, 40 * 86400);

	CHECK(x != NULL && add(&soon, x) == 0 && add(&soon, ca.cert) == 0);

	int64_t nb = 0;
	int64_t na = 0;
	uint8_t fp[RR_CERT_FP_BYTES];

	CHECK(rr_net_cert_der_id(soon.der[0], soon.len[0], &nb, &na, fp) == RR_OK);

	/* Exactly 30 days before not-after: no WARN; one second later: the WARN. */
	int64_t edge = na - RR_NET_CERT_WARN_SECONDS;

	warn_lines = 0;
	rr_log_set_sink(count_warns, NULL);
	CHECK(capture(cache, &soon, 2, edge, &rows, &warned) == 0 && rows == 1 && !warned);
	CHECK(capture(cache, &soon, 2, edge + 1, &rows, &warned) == 0 && rows == 1 && warned);
	CHECK(warn_lines == 1);

	/* Not committed: the row goes again, the WARN does not. */
	int64_t same = (edge + 1) / 86400 * 86400 + 86399;

	CHECK(capture(cache, &soon, 2, same, &rows, &warned) == 0 && rows == 1 && !warned);
	rr_net_cert_cache_commit(cache);
	CHECK(capture(cache, &soon, 2, same, &rows, &warned) == 0 && rows == 0 && !warned);
	CHECK(capture(cache, &soon, 2, same + 1, &rows, &warned) == 0 && rows == 1 && warned);
	CHECK(warn_lines == 2);
	rr_log_set_sink(rr_log_stderr_sink, NULL);

	chain_free(&soon);
	X509_free(x);
	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&ca);
	return 0;
}

#define EVICT_TRIES 4000

/* Five leaves in one set of four: the one sent longest ago leaves, the others stay. */
static int test_evict(void)
{
	rrt_ca_t ca;
	rr_net_cert_cache_t *cache = NULL;
	static chain_t all[EVICT_TRIES];
	static uint16_t in_set[RR_NET_CERT_CACHE_SETS];
	size_t pick[5];
	size_t picked = 0;
	int rows = 0;
	bool warned = false;

	CHECK(rrt_ca_create(&ca, "Evict") == 0);
	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);
	memset(in_set, 0, sizeof(in_set));

	size_t made = 0;
	size_t set = 0;

	for (; made < EVICT_TRIES; made++) {
		X509 *x = rrt_issue_x509(&ca, PRINCIPAL, -60, 90 * 86400);
		int64_t nb = 0;
		int64_t na = 0;
		uint8_t fp[RR_CERT_FP_BYTES];

		memset(&all[made], 0, sizeof(all[made]));
		CHECK(x != NULL && add(&all[made], x) == 0);
		X509_free(x);
		CHECK(rr_net_cert_der_id(all[made].der[0], all[made].len[0], &nb, &na, fp) == RR_OK);
		set = rr_get_le32(fp) & (RR_NET_CERT_CACHE_SETS - 1u);

		if (++in_set[set] == 5) {
			made++;
			break;
		}
	}

	CHECK(in_set[set] == 5);

	for (size_t i = 0; i < made && picked < 5; i++) {
		int64_t nb = 0;
		int64_t na = 0;
		uint8_t fp[RR_CERT_FP_BYTES];

		CHECK(rr_net_cert_der_id(all[i].der[0], all[i].len[0], &nb, &na, fp) == RR_OK);

		if ((rr_get_le32(fp) & (RR_NET_CERT_CACHE_SETS - 1u)) == set) {
			pick[picked++] = i;
		}
	}

	CHECK(picked == 5);

	int64_t d1 = next_day(&all[pick[0]], 0);
	int64_t d2 = d1 + 86400;

	CHECK(capture(cache, &all[pick[0]], 1, d1, &rows, &warned) == 0 && rows == 1);
	rr_net_cert_cache_commit(cache);

	for (size_t i = 1; i < 5; i++) {
		CHECK(capture(cache, &all[pick[i]], 1, d2, &rows, &warned) == 0 && rows == 1);
		rr_net_cert_cache_commit(cache);
	}

	for (size_t i = 1; i < 5; i++) {
		CHECK(capture(cache, &all[pick[i]], 1, d2 + 1, &rows, &warned) == 0 && rows == 0);
	}

	CHECK(capture(cache, &all[pick[0]], 1, d2 + 1, &rows, &warned) == 0 && rows == 1);

	for (size_t i = 0; i < made; i++) {
		chain_free(&all[i]);
	}

	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&ca);
	return 0;
}

/* The capture's fingerprint is the SHA-256 of the DER, below and above the 4 KiB stack buffer. */
static int test_digest_paths(void)
{
	rrt_ca_t ca;
	rr_net_cert_cache_t *cache = NULL;
	chain_t small;
	chain_t big;
	rr_cert_row_t rows[RR_NET_CERT_CHAIN_MAX];
	uint8_t want[RR_CERT_FP_BYTES];
	char unit[61];

	memset(&small, 0, sizeof(small));
	memset(&big, 0, sizeof(big));
	memset(unit, 'u', sizeof(unit) - 1);
	unit[sizeof(unit) - 1] = '\0';
	CHECK(rrt_ca_create(&ca, "Digest") == 0);
	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);

	X509 *a = rrt_issue_x509(&ca, PRINCIPAL, -60, 90 * 86400);
	X509 *b = rrt_issue_x509(&ca, PRINCIPAL, -60, 90 * 86400);
	X509_NAME *name = X509_NAME_new();

	CHECK(a != NULL && b != NULL && name != NULL);

	for (int i = 0; i < 80; i++) {
		CHECK(X509_NAME_add_entry_by_txt(name, "OU", MBSTRING_ASC, (const unsigned char *) unit, -1,
		                                 -1, 0) == 1);
	}

	CHECK(X509_set_subject_name(b, name) == 1 && X509_sign(b, ca.key, EVP_sha256()) > 0);
	X509_NAME_free(name);
	CHECK(add(&small, a) == 0 && add(&small, ca.cert) == 0);
	CHECK(add(&big, b) == 0 && add(&big, ca.cert) == 0);
	CHECK(small.len[0] <= 4096 && big.len[0] > 4096);

	int64_t now = next_day(&small, 0);
	const chain_t *chains[2] = {&small, &big};

	for (size_t i = 0; i < 2; i++) {
		rr_net_cert_capture_t res;

		CHECK(rr_net_cert_der_capture(cache, (const uint8_t *const *) chains[i]->der,
		                              chains[i]->len, 2, PRINCIPAL, now, rec, &res) == RR_OK);
		CHECK(rows_of(res.len, rows, RR_NET_CERT_CHAIN_MAX) == 1);
		CHECK(sha256(chains[i], 0, want) == 0);
		CHECK(memcmp(rows[0].fp, want, RR_CERT_FP_BYTES) == 0);
	}

	chain_free(&small);
	chain_free(&big);
	X509_free(a);
	X509_free(b);
	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&ca);
	return 0;
}

int main(void)
{
	if (test_times() != 0 || test_chain() != 0 || test_chain_max() != 0 || test_names() != 0 ||
	    test_cache() != 0 || test_short_bound() != 0 || test_warn() != 0 || test_evict() != 0 ||
	    test_digest_paths() != 0) {
		return 1;
	}

	printf("net_cert_capture: all tests passed\n");
	return 0;
}
