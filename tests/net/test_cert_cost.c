#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ratchet/core/mem.h"
#include "ratchet/net/cert_capture.h"
#include "ratchet/platform/clock.h"
#include "testpki.h"

/*
 * The cost of one certificate capture, in exact counts: OpenSSL allocations and bytes (counted
 * through CRYPTO_set_mem_functions) and rr_mem allocations. rr_net_cert_der_capture also parses
 * the DER chain; a call with now_s 0 parses and stops before any capture work, so a path costs
 * its count minus that one. Times are measured on the machine that runs the test.
 */

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PRINCIPAL "spiffe://rr.test/svc/cost"
#define TIMED 20000

static _Atomic uint64_t ossl_allocs;
static _Atomic uint64_t ossl_bytes;

static void *count_malloc(size_t n, const char *file, int line)
{
	(void) file;
	(void) line;
	atomic_fetch_add(&ossl_allocs, 1);
	atomic_fetch_add(&ossl_bytes, n);
	return malloc(n);
}

static void *count_realloc(void *p, size_t n, const char *file, int line)
{
	(void) file;
	(void) line;
	atomic_fetch_add(&ossl_allocs, 1);
	atomic_fetch_add(&ossl_bytes, n);
	return realloc(p, n);
}

static void count_free(void *p, const char *file, int line)
{
	(void) file;
	(void) line;
	free(p);
}

typedef struct cost {
	uint64_t allocs;
	uint64_t bytes;
	uint64_t rr_allocs;
	double ns;
} cost_t;

typedef struct chain {
	uint8_t *der[4];
	size_t len[4];
	size_t count;
} chain_t;

static uint8_t rec[RR_NET_CERT_RECORD_MAX];

static int add(chain_t *c, const X509 *x)
{
	unsigned char *buf = NULL;
	int n = i2d_X509(x, &buf);

	CHECK(n > 0);
	c->der[c->count] = buf;
	c->len[c->count] = (size_t) n;
	c->count++;
	return 0;
}

static rr_status_t run(rr_net_cert_cache_t *cache, const chain_t *c, int64_t now, bool commit)
{
	rr_net_cert_capture_t res;
	rr_status_t st = rr_net_cert_der_capture(cache, (const uint8_t *const *) c->der, c->len,
	                                         c->count, PRINCIPAL, now, rec, &res);

	if (commit) {
		rr_net_cert_cache_commit(cache);
	}

	return st;
}

#define COUNTED 10
#define ROUNDS 5

/* The counts of one call: after a warm-up call, from COUNTED calls that must cost the same. */
static int measure(rr_net_cert_cache_t *cache, const chain_t *c, int64_t now, rr_status_t want,
                   cost_t *out)
{
	rr_mem_stats_t m0;
	rr_mem_stats_t m1;

	CHECK(run(cache, c, now, false) == want);

	uint64_t a0 = atomic_load(&ossl_allocs);
	uint64_t b0 = atomic_load(&ossl_bytes);

	rr_mem_get_total_stats(&m0);

	for (int i = 0; i < COUNTED; i++) {
		CHECK(run(cache, c, now, false) == want);
	}

	rr_mem_get_total_stats(&m1);

	uint64_t allocs = atomic_load(&ossl_allocs) - a0;
	uint64_t bytes = atomic_load(&ossl_bytes) - b0;
	uint64_t rr_allocs = m1.alloc_calls - m0.alloc_calls;

	CHECK(allocs % COUNTED == 0 && bytes % COUNTED == 0 && rr_allocs % COUNTED == 0);
	out->allocs = allocs / COUNTED;
	out->bytes = bytes / COUNTED;
	out->rr_allocs = rr_allocs / COUNTED;
	out->ns = 0;
	return 0;
}

/* The OpenSSL work of a capture whose leaf was sent today: two times and one digest (variant A). */
static int digest_a(const X509 *x, uint8_t *fp)
{
	struct tm tm;
	unsigned int n = 0;

	CHECK(ASN1_TIME_to_tm(X509_get0_notBefore(x), &tm) == 1);
	CHECK(ASN1_TIME_to_tm(X509_get0_notAfter(x), &tm) == 1);
	CHECK(X509_digest(x, EVP_sha256(), fp, &n) == 1 && n == 32);
	return 0;
}

/* Variant B: the DER into a stack buffer, a fetched digest and one reused context. */
static EVP_MD *sha256_md;
static EVP_MD_CTX *md_ctx;

static int digest_b(const X509 *x, uint8_t *fp)
{
	struct tm tm;
	unsigned char der[4096];
	unsigned char *p = der;
	unsigned int n = 0;

	CHECK(ASN1_TIME_to_tm(X509_get0_notBefore(x), &tm) == 1);
	CHECK(ASN1_TIME_to_tm(X509_get0_notAfter(x), &tm) == 1);

	int len = i2d_X509(x, NULL);

	CHECK(len > 0 && (size_t) len <= sizeof(der));
	CHECK(i2d_X509(x, &p) == len);
	CHECK(EVP_DigestInit_ex2(md_ctx, sha256_md, NULL) == 1);
	CHECK(EVP_DigestUpdate(md_ctx, der, (size_t) len) == 1);
	CHECK(EVP_DigestFinal_ex(md_ctx, fp, &n) == 1 && n == 32);
	return 0;
}

typedef int (*digest_fn)(const X509 *x, uint8_t *fp);

/* Counts per call and the fastest mean time, as measure() does. */
static int measure_digest(digest_fn fn, const X509 *x, cost_t *out)
{
	uint8_t fp[32];

	CHECK(fn(x, fp) == 0);

	uint64_t a0 = atomic_load(&ossl_allocs);
	uint64_t b0 = atomic_load(&ossl_bytes);

	for (int i = 0; i < COUNTED; i++) {
		CHECK(fn(x, fp) == 0);
	}

	uint64_t allocs = atomic_load(&ossl_allocs) - a0;
	uint64_t bytes = atomic_load(&ossl_bytes) - b0;

	CHECK(allocs % COUNTED == 0 && bytes % COUNTED == 0);
	out->allocs = allocs / COUNTED;
	out->bytes = bytes / COUNTED;
	out->rr_allocs = 0;
	out->ns = 0;

	for (int r = 0; r < ROUNDS; r++) {
		uint64_t t0 = 0;
		uint64_t t1 = 0;

		CHECK(rr_clock_monotonic_us(&t0) == RR_OK);

		for (int i = 0; i < TIMED * 10; i++) {
			CHECK(fn(x, fp) == 0);
		}

		CHECK(rr_clock_monotonic_us(&t1) == RR_OK);

		double ns = (double) (t1 - t0) * 1000.0 / (TIMED * 10);

		if (r == 0 || ns < out->ns) {
			out->ns = ns;
		}
	}

	return 0;
}

static void report(const char *what, const cost_t *c, const cost_t *parse)
{
	printf("  %-34s %4llu allocs %7llu bytes  rr_mem %llu\n", what,
	       (unsigned long long) (c->allocs - parse->allocs),
	       (unsigned long long) (c->bytes - parse->bytes),
	       (unsigned long long) (c->rr_allocs - parse->rr_allocs));
}

static void report_timed(const char *what, const cost_t *c)
{
	printf("  %-34s %4llu allocs %7llu bytes  %6.0f ns\n", what, (unsigned long long) c->allocs,
	       (unsigned long long) c->bytes, c->ns);
}

int main(void)
{
	if (CRYPTO_set_mem_functions(count_malloc, count_realloc, count_free) != 1) {
		fprintf(stderr, "FAIL cannot count OpenSSL allocations\n");
		return 1;
	}

	rrt_ca_t root;
	rrt_ca_t mid;
	rrt_ca_t low;
	rr_net_cert_cache_t *cache = NULL;
	chain_t full;
	chain_t brief;

	memset(&full, 0, sizeof(full));
	memset(&brief, 0, sizeof(brief));
	CHECK(rrt_ca_create(&root, "Cost Root") == 0);
	CHECK(rrt_ca_create_sub(&mid, &root, "Cost Mid", -1, NULL) == 0);
	CHECK(rrt_ca_create_sub(&low, &mid, "Cost Low", -1, NULL) == 0);

	X509 *leaf = rrt_issue_x509(&low, PRINCIPAL, -60, 90 * 86400);
	X509 *session = rrt_issue_x509(&low, PRINCIPAL, 0, 3600);

	CHECK(leaf != NULL && session != NULL);
	CHECK(add(&full, leaf) == 0 && add(&full, low.cert) == 0 && add(&full, mid.cert) == 0 &&
	      add(&full, root.cert) == 0);
	CHECK(add(&brief, session) == 0 && add(&brief, low.cert) == 0 && add(&brief, mid.cert) == 0 &&
	      add(&brief, root.cert) == 0);
	uint64_t c0 = atomic_load(&ossl_allocs);
	uint64_t cb0 = atomic_load(&ossl_bytes);

	CHECK(rr_net_cert_cache_create(&cache) == RR_OK);

	uint64_t create_allocs = atomic_load(&ossl_allocs) - c0;
	uint64_t create_bytes = atomic_load(&ossl_bytes) - cb0;

	uint64_t now_us = 0;

	CHECK(rr_clock_realtime_us(&now_us) == RR_OK);

	int64_t now = (int64_t) (now_us / 1000000u);
	cost_t parse;
	cost_t parse_brief;
	cost_t miss;
	cost_t hit;
	cost_t short_new;
	cost_t short_seen;

	/* Uncommitted captures stay misses; committed ones turn the next into hits. */
	CHECK(measure(cache, &full, 0, RR_ERR_INVALID, &parse) == 0);
	CHECK(measure(cache, &brief, 0, RR_ERR_INVALID, &parse_brief) == 0);
	CHECK(measure(cache, &full, now, RR_OK, &miss) == 0);
	CHECK(measure(cache, &brief, now, RR_OK, &short_new) == 0);
	CHECK(run(cache, &full, now, true) == RR_OK);
	CHECK(measure(cache, &full, now, RR_OK, &hit) == 0);
	CHECK(run(cache, &brief, now, true) == RR_OK);
	CHECK(measure(cache, &brief, now, RR_OK, &short_seen) == 0);

	printf("cert capture cost, %s, a chain of a leaf, 2 intermediates and the anchor\n",
	       OpenSSL_version(OPENSSL_VERSION));
	printf("  %-34s %4llu allocs %7llu bytes  rr_mem %llu  (subtracted below)\n",
	       "DER parse of the chain (test only)", (unsigned long long) parse.allocs,
	       (unsigned long long) parse.bytes, (unsigned long long) parse.rr_allocs);
	report("leaf sent today (steady state)", &hit, &parse);
	report("leaf not sent today", &miss, &parse);
	report("short-lived leaf, CAs sent today", &short_seen, &parse_brief);
	report("short-lived leaf, CAs not sent", &short_new, &parse_brief);
	printf("  %-34s %4llu allocs %7llu bytes  (OpenSSL, once per listener)\n",
	       "cache create: SHA-256 and context", (unsigned long long) create_allocs,
	       (unsigned long long) create_bytes);

	cost_t da;
	cost_t db;

	sha256_md = EVP_MD_fetch(NULL, "SHA256", NULL);
	md_ctx = EVP_MD_CTX_new();
	CHECK(sha256_md != NULL && md_ctx != NULL);
	CHECK(measure_digest(digest_a, leaf, &da) == 0);
	CHECK(measure_digest(digest_b, leaf, &db) == 0);
	printf("the OpenSSL work of the steady state, on a parsed leaf of %zu bytes (fastest of %d):\n",
	       full.len[0], ROUNDS);
	report_timed("A: X509_digest", &da);
	report_timed("B: stack DER, reused context (used)", &db);
	EVP_MD_CTX_free(md_ctx);
	EVP_MD_free(sha256_md);

	/* The steady state reuses its digest context: it allocates nothing, ours or OpenSSL's. */
	CHECK(hit.allocs == parse.allocs && short_seen.allocs == parse_brief.allocs);

	/* The capture itself allocates nothing of ours: the cache and buffers exist at start. */
	CHECK(hit.rr_allocs == parse.rr_allocs && miss.rr_allocs == parse.rr_allocs);
	CHECK(short_seen.rr_allocs == parse_brief.rr_allocs);
	CHECK(short_new.rr_allocs == parse_brief.rr_allocs);

	for (size_t i = 0; i < full.count; i++) {
		OPENSSL_free(full.der[i]);
		OPENSSL_free(brief.der[i]);
	}

	X509_free(leaf);
	X509_free(session);
	rr_net_cert_cache_destroy(cache);
	rrt_ca_free(&low);
	rrt_ca_free(&mid);
	rrt_ca_free(&root);
	return 0;
}
