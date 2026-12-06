#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/cert_payload.h"
#include "txn_apply_internal.h"

typedef struct cert_key {
	uint8_t kind;
	uint8_t fp[RR_CERT_FP_BYTES];
	uint8_t gone; /* deleted or replaced by the entry */
	uint32_t row; /* index in a->certs */
} cert_key_t;

static int key_cmp(const void *x, const void *y)
{
	const cert_key_t *a = x;
	const cert_key_t *b = y;

	return rr_cert_key_cmp(a->kind, a->fp, b->kind, b->fp);
}

static int row_cmp(const void *x, const void *y)
{
	return rr_meta_cert_cmp(x, y);
}

/* Replace the table with a copy of rows and their names. */
static rr_status_t table_set(rr_apply_t *a, uint64_t version, const rr_cert_row_t *rows,
                             size_t count)
{
	size_t name_bytes = 0;

	if (count > 0 && rows == NULL) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		name_bytes += rows[i].name_len;
	}

	rr_cert_row_t *copy = NULL;
	char *names = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXN, count * sizeof(*copy));
		names = rr_alloc(RR_MEM_TXN, name_bytes);

		if (copy == NULL || names == NULL) {
			rr_free(copy);
			rr_free(names);
			return RR_ERR_NOMEM;
		}
	}

	size_t at = 0;

	for (size_t i = 0; i < count; i++) {
		copy[i] = rows[i];
		memcpy(names + at, rows[i].name, rows[i].name_len);
		copy[i].name = names + at;
		at += rows[i].name_len;
	}

	rr_free(a->certs);
	rr_free(a->cert_names);
	a->certs = copy;
	a->cert_names = names;
	a->cert_count = count;
	a->cert_version = version;
	return RR_OK;
}

void rr_apply_certs_free(rr_apply_t *a)
{
	rr_free(a->certs);
	rr_free(a->cert_names);
	a->certs = NULL;
	a->cert_names = NULL;
	a->cert_count = 0;
}

rr_status_t rr_apply_certs_load(rr_apply_t *a, const rr_meta_t *m)
{
	return table_set(a, m->cert_version, m->certs, m->cert_count);
}

const rr_cert_row_t *rr_apply_certs(const rr_apply_t *a, size_t *count, uint64_t *version)
{
	*count = a->cert_count;
	*version = a->cert_version;
	return a->certs;
}

uint64_t rr_apply_cert_result(const rr_apply_t *a, rr_status_t *status)
{
	*status = a->cert_result;
	return a->cert_result_index;
}

static cert_key_t *find_key(cert_key_t *keys, size_t count, uint8_t kind, const uint8_t *fp)
{
	cert_key_t want;

	want.kind = kind;
	memcpy(want.fp, fp, RR_CERT_FP_BYTES);
	return bsearch(&want, keys, count, sizeof(*keys), key_cmp);
}

/* NULL when no principal has more than RR_CERT_PER_PRINCIPAL_MAX leaf rows. rows are sorted. */
static const char *principal_bound(const rr_cert_row_t *rows, size_t count)
{
	size_t same = 0;

	for (size_t i = 0; i < count; i++) {
		const rr_cert_row_t *r = &rows[i];
		const rr_cert_row_t *prev = i > 0 ? &rows[i - 1] : NULL;
		bool same_principal = prev != NULL && r->kind == RR_CERT_KIND_LEAF &&
		                      prev->kind == RR_CERT_KIND_LEAF && prev->name_len == r->name_len &&
		                      memcmp(prev->name, r->name, r->name_len) == 0;

		same = same_principal ? same + 1u : 1u;

		if (same > RR_CERT_PER_PRINCIPAL_MAX) {
			return "more than 4 certificates of one principal";
		}
	}

	return NULL;
}

/*
 * Fill next with the table after the entry, sorted. NULL when it keeps every rule, else the rule it
 * breaks. keys has a->cert_count slots, next has a->cert_count plus the puts.
 */
static const char *merge(const rr_apply_t *a, const rr_cert_seen_view_t *v, cert_key_t *keys,
                         rr_cert_row_t *next, size_t *count)
{
	size_t old = a->cert_count;

	for (size_t i = 0; i < old; i++) {
		keys[i].kind = a->certs[i].kind;
		memcpy(keys[i].fp, a->certs[i].fp, RR_CERT_FP_BYTES);
		keys[i].gone = 0;
		keys[i].row = (uint32_t) i;
	}

	qsort(keys, old, sizeof(*keys), key_cmp);

	for (size_t i = 0; i < v->del_count; i++) {
		rr_cert_del_t d;

		rr_cert_seen_del(v, i, &d);

		cert_key_t *k = find_key(keys, old, d.kind, d.fp);

		if (k == NULL) {
			return "a delete of a missing row";
		}

		k->gone = 1;
	}

	size_t n = 0;
	size_t pos = 0;
	rr_cert_row_t put;

	while (rr_cert_seen_next_put(v, &pos, &put)) {
		cert_key_t *k = find_key(keys, old, put.kind, put.fp);

		if (k != NULL) {
			k->gone = 1;
		}

		next[n++] = put;
	}

	for (size_t i = 0; i < old; i++) {
		if (keys[i].gone == 0) {
			next[n++] = a->certs[keys[i].row];
		}
	}

	if (n > RR_CERT_ROWS_MAX) {
		return "more than 4,096 rows";
	}

	qsort(next, n, sizeof(*next), row_cmp);
	*count = n;
	return principal_bound(next, n);
}

rr_status_t rr_apply_cert_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_cert_seen_view_t v;

	if (rr_cert_seen_decode(e->payload, e->payload_len, &v) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	size_t old = a->cert_count;
	cert_key_t *keys = NULL;
	rr_cert_row_t *next = NULL;
	rr_status_t st = RR_OK;
	size_t count = 0;
	const char *why = NULL;

	if (old + v.put_count == 0) {
		why = "a delete of a missing row";
	} else {
		keys = old > 0 ? rr_alloc(RR_MEM_TXN, old * sizeof(*keys)) : NULL;
		next = rr_alloc(RR_MEM_TXN, (old + v.put_count) * sizeof(*next));

		if ((old > 0 && keys == NULL) || next == NULL) {
			st = RR_ERR_NOMEM;
			goto cleanup;
		}

		why = merge(a, &v, keys, next, &count);
	}

	if (why != NULL) {
		RR_LOG_ERROR("certificate entry at log index %llu ignored: %s (puts = %u, deletes = %u, "
		             "rows = %zu)",
		             (unsigned long long) e->index, why, (unsigned) v.put_count,
		             (unsigned) v.del_count, old);
		a->cert_result = RR_ERR_INVALID;
		a->cert_result_index = e->index;
		goto cleanup;
	}

	st = table_set(a, e->index, next, count);

	if (st == RR_OK) {
		RR_LOG_DEBUG("certificate table changed (puts = %u, deletes = %u, rows = %zu)",
		             (unsigned) v.put_count, (unsigned) v.del_count, count);
		a->cert_result = RR_OK;
		a->cert_result_index = e->index;
	}

cleanup:
	rr_free(keys);
	rr_free(next);
	return st;
}
