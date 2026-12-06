#include <limits.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <string.h>
#include <time.h>

#include "net_cert_internal.h"
#include "ratchet/core/log.h"

/* Days from 1970-01-01 to y-m-d in the proleptic Gregorian calendar (H. Hinnant's algorithm). */
static int64_t days_from_civil(int64_t y, int64_t m, int64_t d)
{
	y -= m <= 2 ? 1 : 0;

	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

	return era * 146097 + doe - 719468;
}

static rr_status_t unix_seconds(const ASN1_TIME *t, int64_t *out)
{
	struct tm tm;

	memset(&tm, 0, sizeof(tm));

	if (t == NULL || ASN1_TIME_to_tm(t, &tm) != 1) {
		ERR_clear_error();
		return RR_ERR_INVALID;
	}

	int64_t days =
	    days_from_civil((int64_t) tm.tm_year + 1900, (int64_t) tm.tm_mon + 1, (int64_t) tm.tm_mday);

	*out =
	    days * 86400 + (int64_t) tm.tm_hour * 3600 + (int64_t) tm.tm_min * 60 + (int64_t) tm.tm_sec;
	return RR_OK;
}

rr_status_t rr_net_cert_times(const X509 *x, rr_net_cert_id_t *out)
{
	rr_status_t st = unix_seconds(X509_get0_notBefore(x), &out->not_before);

	return st == RR_OK ? unix_seconds(X509_get0_notAfter(x), &out->not_after) : st;
}

rr_status_t rr_net_cert_digest_init(rr_net_cert_digest_t *d)
{
	d->md = EVP_MD_fetch(NULL, "SHA256", NULL);
	d->ctx = EVP_MD_CTX_new();

	if (d->md == NULL || d->ctx == NULL) {
		ERR_clear_error();
		rr_net_cert_digest_free(d);
		return RR_ERR_CRYPTO;
	}

	return RR_OK;
}

void rr_net_cert_digest_free(rr_net_cert_digest_t *d)
{
	EVP_MD_CTX_free(d->ctx);
	EVP_MD_free(d->md);
	d->ctx = NULL;
	d->md = NULL;
}

/* A leaf DER above this takes the one-off digest, which allocates. */
#define DER_STACK_BYTES 4096

static rr_status_t reused_digest(rr_net_cert_digest_t *d, const X509 *x, uint8_t *fp, bool *done)
{
	unsigned char der[DER_STACK_BYTES];
	unsigned char *p = der;
	unsigned int n = 0;
	int len = i2d_X509(x, NULL);

	*done = len > 0 && len <= DER_STACK_BYTES;

	if (!*done) {
		return RR_OK;
	}

	if (i2d_X509(x, &p) != len || EVP_DigestInit_ex2(d->ctx, d->md, NULL) != 1 ||
	    EVP_DigestUpdate(d->ctx, der, (size_t) len) != 1 ||
	    EVP_DigestFinal_ex(d->ctx, fp, &n) != 1 || n != RR_CERT_FP_BYTES) {
		ERR_clear_error();
		return RR_ERR_CRYPTO;
	}

	return RR_OK;
}

rr_status_t rr_net_cert_fingerprint(rr_net_cert_digest_t *d, const X509 *x, rr_net_cert_id_t *out)
{
	bool done = false;

	if (d != NULL) {
		rr_status_t st = reused_digest(d, x, out->fp, &done);

		if (st != RR_OK || done) {
			return st;
		}
	}

	unsigned int n = 0;

	if (X509_digest(x, EVP_sha256(), out->fp, &n) != 1 || n != RR_CERT_FP_BYTES) {
		ERR_clear_error();
		return RR_ERR_CRYPTO;
	}

	return RR_OK;
}

rr_status_t rr_net_cert_id_read(rr_net_cert_digest_t *d, const X509 *x, rr_net_cert_id_t *out)
{
	rr_status_t st = rr_net_cert_times(x, out);

	return st == RR_OK ? rr_net_cert_fingerprint(d, x, out) : st;
}

bool rr_net_cert_short_lived(const rr_net_cert_id_t *id)
{
	return id->not_after - id->not_before < RR_NET_CERT_SHORT_SECONDS;
}

/* Encode row r, named by the first name_len bytes of name, at out + *at. */
static rr_status_t put_row(rr_cert_row_t *r, const char *name, size_t name_len, uint8_t *out,
                           size_t cap, size_t *at)
{
	if (name_len > RR_CERT_NAME_MAX) {
		name_len = RR_CERT_NAME_MAX;
		r->flags = RR_CERT_FLAG_NAME_CUT;
	}

	r->name = name;
	r->name_len = (uint16_t) name_len;

	if (!rr_cert_row_valid(r) || cap - *at < rr_cert_row_size(r)) {
		return RR_ERR_INVALID;
	}

	rr_cert_row_encode(r, out + *at);
	*at += rr_cert_row_size(r);
	return RR_OK;
}

static rr_status_t put_ca_row(const X509 *x, rr_cert_row_t *r, uint8_t *out, size_t cap, size_t *at)
{
	BIO *b = BIO_new(BIO_s_mem());
	char *text = NULL;
	rr_status_t st = RR_ERR_CRYPTO;

	if (b != NULL && X509_NAME_print_ex(b, X509_get_subject_name(x), 0, XN_FLAG_RFC2253) >= 0) {
		long n = BIO_get_mem_data(b, &text);

		st = n >= 0 ? put_row(r, text, (size_t) n, out, cap, at) : RR_ERR_CRYPTO;
	}

	ERR_clear_error();
	BIO_free(b);
	return st;
}

rr_status_t rr_net_cert_record_build(const STACK_OF(X509) * chain, const rr_net_cert_id_t *ids,
                                     size_t count, const char *principal, uint32_t day,
                                     uint8_t keep, uint8_t *out, size_t cap, size_t *len)
{
	if (count == 0 || count > RR_NET_CERT_CHAIN_MAX || cap < 1 ||
	    (size_t) sk_X509_num(chain) != count) {
		return RR_ERR_INVALID;
	}

	size_t rows_max = count == 1 ? 1 : count - 1;
	size_t at = 1;
	uint8_t rows = 0;
	rr_status_t st = RR_OK;

	for (size_t i = 0; i < rows_max && st == RR_OK; i++) {
		if ((keep & (1u << i)) == 0) {
			continue;
		}

		rr_cert_row_t r;

		memset(&r, 0, sizeof(r));
		r.kind = i == 0 ? RR_CERT_KIND_LEAF : RR_CERT_KIND_CA;
		r.last_day = day;
		r.not_before = ids[i].not_before;
		r.not_after = ids[i].not_after;
		memcpy(r.fp, ids[i].fp, RR_CERT_FP_BYTES);

		if (i + 1 < count) {
			memcpy(r.issuer, ids[i + 1].fp, RR_CERT_FP_BYTES);
		}

		if (i == 0) {
			st = put_row(&r, principal, strlen(principal), out, cap, &at);
		} else {
			st = put_ca_row(sk_X509_value(chain, (int) i), &r, out, cap, &at);
		}

		rows++;
	}

	if (st == RR_OK && rows == 0) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		out[0] = rows;
		*len = at;
	}

	return st;
}

rr_status_t rr_net_cert_der_id(const uint8_t *der, size_t len, int64_t *not_before,
                               int64_t *not_after, uint8_t fp[RR_CERT_FP_BYTES])
{
	const unsigned char *p = der;
	X509 *x = len <= LONG_MAX ? d2i_X509(NULL, &p, (long) len) : NULL;
	rr_net_cert_id_t id;
	rr_status_t st = x != NULL ? rr_net_cert_id_read(NULL, x, &id) : RR_ERR_INVALID;

	ERR_clear_error();
	X509_free(x);

	if (st == RR_OK) {
		*not_before = id.not_before;
		*not_after = id.not_after;
		memcpy(fp, id.fp, RR_CERT_FP_BYTES);
	}

	return st;
}

/* The certificates of der as a stack, the leaf first. *out is NULL on a failure. */
static rr_status_t der_chain(const uint8_t *const *der, const size_t *der_len, size_t count,
                             STACK_OF(X509) * *out)
{
	*out = NULL;

	if (count == 0 || count > RR_NET_CERT_CHAIN_MAX) {
		return RR_ERR_INVALID;
	}

	STACK_OF(X509) *chain = sk_X509_new_null();
	rr_status_t st = chain != NULL ? RR_OK : RR_ERR_NOMEM;

	for (size_t i = 0; i < count && st == RR_OK; i++) {
		const unsigned char *p = der[i];
		X509 *x = der_len[i] <= LONG_MAX ? d2i_X509(NULL, &p, (long) der_len[i]) : NULL;

		if (x == NULL || sk_X509_push(chain, x) <= 0) {
			X509_free(x);
			st = RR_ERR_INVALID;
		}
	}

	ERR_clear_error();

	if (st != RR_OK) {
		sk_X509_pop_free(chain, X509_free);
		return st;
	}

	*out = chain;
	return RR_OK;
}

rr_status_t rr_net_cert_der_record(const uint8_t *const *der, const size_t *der_len, size_t count,
                                   const char *principal, uint32_t day, uint8_t keep, uint8_t *out,
                                   size_t cap, size_t *len)
{
	STACK_OF(X509) *chain = NULL;
	rr_net_cert_id_t ids[RR_NET_CERT_CHAIN_MAX];
	rr_status_t st = der_chain(der, der_len, count, &chain);

	for (size_t i = 0; i < count && st == RR_OK; i++) {
		st = rr_net_cert_id_read(NULL, sk_X509_value(chain, (int) i), &ids[i]);
	}

	if (st == RR_OK) {
		st = rr_net_cert_record_build(chain, ids, count, principal, day, keep, out, cap, len);
	}

	sk_X509_pop_free(chain, X509_free);
	return st;
}

/* Floor division by a positive divisor. */
static int64_t floor_div(int64_t a, int64_t b)
{
	return a / b - (a % b < 0 ? 1 : 0);
}

/* The date of a day count from 1970-01-01 (H. Hinnant's algorithm). */
static void civil_from_days(int64_t z, int64_t *y, int64_t *m, int64_t *d)
{
	z += 719468;

	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;

	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = yoe + era * 400 + (*m <= 2 ? 1 : 0);
}

static void warn_expiring(const rr_net_cert_id_t *leaf, const char *principal, int64_t now_s)
{
	int64_t y = 0;
	int64_t m = 0;
	int64_t d = 0;
	const uint8_t *f = leaf->fp;

	civil_from_days(floor_div(leaf->not_after, 86400), &y, &m, &d);
	RR_LOG_WARN("a client certificate expires in %lld days (principal = %s, not_after = "
	            "%04lld-%02lld-%02lld, fingerprint = %02x%02x%02x%02x%02x%02x%02x%02x)",
	            (long long) floor_div(leaf->not_after - now_s, 86400), principal, (long long) y,
	            (long long) m, (long long) d, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
}

/*
 * The leaf part of a capture: its WARN, and whether its row is wanted. False with *st RR_OK when
 * the leaf was sent today, so the capture ends.
 */
static bool leaf_wanted(rr_net_cert_cache_t *c, rr_net_cert_id_t *leaf, const X509 *x,
                        const char *principal, int64_t now_s, uint32_t day,
                        rr_net_cert_capture_t *res, rr_status_t *st)
{
	*st = rr_net_cert_fingerprint(rr_net_cert_cache_digest(c), x, leaf);

	if (*st != RR_OK) {
		return false;
	}

	rr_net_cert_entry_t *e = rr_net_cert_cache_find(c, leaf->fp);

	if (leaf->not_after - now_s < RR_NET_CERT_WARN_SECONDS && (e == NULL || e->warn_day != day)) {
		warn_expiring(leaf, principal, now_s);
		e = rr_net_cert_cache_take(c, leaf->fp);
		e->warn_day = day;
		res->warned = true;
	}

	return e == NULL || e->sent_day != day;
}

rr_status_t rr_net_cert_capture(rr_net_cert_cache_t *c, const STACK_OF(X509) * chain,
                                const char *principal, int64_t now_s, uint8_t *out,
                                rr_net_cert_capture_t *res)
{
	int n = sk_X509_num(chain);

	memset(res, 0, sizeof(*res));

	if (n < 1 || (size_t) n > RR_NET_CERT_CHAIN_MAX || now_s < 86400) {
		return RR_ERR_INVALID;
	}

	size_t count = (size_t) n;
	uint32_t day = (uint32_t) (now_s / 86400);
	rr_net_cert_id_t ids[RR_NET_CERT_CHAIN_MAX];
	uint8_t keep = 0;

	memset(ids, 0, sizeof(ids));
	rr_net_cert_cache_begin(c, day);

	rr_status_t st = rr_net_cert_times(sk_X509_value(chain, 0), &ids[0]);

	if (st == RR_OK && !rr_net_cert_short_lived(&ids[0])) {
		if (!leaf_wanted(c, &ids[0], sk_X509_value(chain, 0), principal, now_s, day, res, &st)) {
			return st;
		}

		keep = 1;
	}

	for (size_t i = 1; i < count && st == RR_OK; i++) {
		st = rr_net_cert_id_read(rr_net_cert_cache_digest(c), sk_X509_value(chain, (int) i),
		                         &ids[i]);
	}

	for (size_t i = 1; i + 1 < count && st == RR_OK; i++) {
		const rr_net_cert_entry_t *e = rr_net_cert_cache_find(c, ids[i].fp);

		if (e == NULL || e->sent_day != day) {
			keep |= (uint8_t) (1u << i);
		}
	}

	if (st != RR_OK || keep == 0) {
		return st;
	}

	st = rr_net_cert_record_build(chain, ids, count, principal, day, keep, out,
	                              RR_NET_CERT_RECORD_MAX, &res->len);

	for (size_t i = 0; i < count && st == RR_OK; i++) {
		if ((keep & (1u << i)) != 0) {
			rr_net_cert_cache_pend(c, ids[i].fp);
		}
	}

	return st;
}

rr_status_t rr_net_cert_der_capture(rr_net_cert_cache_t *c, const uint8_t *const *der,
                                    const size_t *der_len, size_t count, const char *principal,
                                    int64_t now_s, uint8_t *out, rr_net_cert_capture_t *res)
{
	STACK_OF(X509) *chain = NULL;
	rr_status_t st = der_chain(der, der_len, count, &chain);

	memset(res, 0, sizeof(*res));

	if (st == RR_OK) {
		st = rr_net_cert_capture(c, chain, principal, now_s, out, res);
	}

	sk_X509_pop_free(chain, X509_free);
	return st;
}
