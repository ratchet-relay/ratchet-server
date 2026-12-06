#include <stdlib.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/storage/metafile.h"

int rr_meta_cert_cmp(const rr_cert_row_t *a, const rr_cert_row_t *b)
{
	if (a->kind != b->kind) {
		return a->kind < b->kind ? -1 : 1;
	}

	size_t n = a->name_len < b->name_len ? a->name_len : b->name_len;
	int c = memcmp(a->name, b->name, n);

	if (c != 0) {
		return c;
	}

	if (a->name_len != b->name_len) {
		return a->name_len < b->name_len ? -1 : 1;
	}

	return memcmp(a->fp, b->fp, RR_CERT_FP_BYTES);
}

typedef struct cert_key {
	uint8_t kind;
	uint8_t fp[RR_CERT_FP_BYTES];
} cert_key_t;

static int key_cmp(const void *a, const void *b)
{
	const cert_key_t *x = a;
	const cert_key_t *y = b;

	return rr_cert_key_cmp(x->kind, x->fp, y->kind, y->fp);
}

/* RR_OK when no two rows share a kind and fingerprint. */
static rr_status_t keys_unique(const rr_cert_row_t *rows, size_t count)
{
	if (count < 2) {
		return RR_OK;
	}

	cert_key_t *keys = rr_alloc(RR_MEM_TXLOG, count * sizeof(*keys));

	if (keys == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < count; i++) {
		keys[i].kind = rows[i].kind;
		memcpy(keys[i].fp, rows[i].fp, RR_CERT_FP_BYTES);
	}

	qsort(keys, count, sizeof(*keys), key_cmp);

	rr_status_t st = RR_OK;

	for (size_t i = 1; i < count && st == RR_OK; i++) {
		if (key_cmp(&keys[i - 1], &keys[i]) == 0) {
			st = RR_ERR_INVALID;
		}
	}

	rr_free(keys);
	return st;
}

/* RR_OK when the rows are valid, strictly ascending and within the per-principal bound. */
static rr_status_t rows_valid(const rr_cert_row_t *rows, size_t count, size_t *name_bytes)
{
	size_t same = 0;

	*name_bytes = 0;

	for (size_t i = 0; i < count; i++) {
		const rr_cert_row_t *r = &rows[i];
		const rr_cert_row_t *prev = i > 0 ? &rows[i - 1] : NULL;

		if (!rr_cert_row_valid(r) || (prev != NULL && rr_meta_cert_cmp(prev, r) >= 0)) {
			return RR_ERR_INVALID;
		}

		bool same_principal = prev != NULL && r->kind == RR_CERT_KIND_LEAF &&
		                      prev->kind == RR_CERT_KIND_LEAF && prev->name_len == r->name_len &&
		                      memcmp(prev->name, r->name, r->name_len) == 0;

		same = same_principal ? same + 1u : 1u;

		if (same > RR_CERT_PER_PRINCIPAL_MAX) {
			return RR_ERR_INVALID;
		}

		*name_bytes += r->name_len;
	}

	return RR_OK;
}

rr_status_t rr_meta_set_certs(rr_meta_t *m, uint64_t version, const rr_cert_row_t *rows,
                              size_t count)
{
	size_t name_bytes = 0;

	if (count > RR_CERT_ROWS_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rows_valid(rows, count, &name_bytes);

	if (st == RR_OK) {
		st = keys_unique(rows, count);
	}

	if (st != RR_OK) {
		return st;
	}

	rr_cert_row_t *copy = NULL;
	char *names = NULL;

	if (count > 0) {
		copy = rr_alloc(RR_MEM_TXLOG, count * sizeof(*copy));
		names = rr_alloc(RR_MEM_TXLOG, name_bytes);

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

	rr_free(m->certs);
	rr_free(m->cert_names);
	m->certs = copy;
	m->cert_names = names;
	m->cert_count = count;
	m->cert_version = version;
	return RR_OK;
}
