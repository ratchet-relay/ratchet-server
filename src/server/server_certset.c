#include <stdint.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/server/cert_set.h"

struct rr_cert_set {
	size_t max_rows;
	size_t max_bytes;
	size_t count;
	size_t bytes;     /* encoded size of the rows */
	size_t name_used; /* names are packed in key order */
	rr_cert_row_t *rows;
	char *names;
};

rr_status_t rr_cert_set_create(size_t max_rows, size_t max_bytes, rr_cert_set_t **out)
{
	size_t head = sizeof(rr_cert_set_t);

	*out = NULL;

	if (max_rows == 0 || max_bytes == 0 ||
	    max_rows > (SIZE_MAX - head - max_bytes) / sizeof(rr_cert_row_t)) {
		return RR_ERR_INVALID;
	}

	uint8_t *mem = rr_alloc(RR_MEM_NET, head + max_rows * sizeof(rr_cert_row_t) + max_bytes);

	if (mem == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_cert_set_t *s = (rr_cert_set_t *) mem;

	memset(s, 0, sizeof(*s));
	s->max_rows = max_rows;
	s->max_bytes = max_bytes;
	s->rows = (rr_cert_row_t *) (mem + head);
	s->names = (char *) (mem + head + max_rows * sizeof(rr_cert_row_t));
	*out = s;
	return RR_OK;
}

void rr_cert_set_destroy(rr_cert_set_t *s)
{
	rr_free(s);
}

const rr_cert_row_t *rr_cert_set_rows(const rr_cert_set_t *s, size_t *count)
{
	*count = s->count;
	return s->rows;
}

size_t rr_cert_set_bytes(const rr_cert_set_t *s)
{
	return s->bytes;
}

/* The index of the key, or where it would go. */
static size_t lower_bound(const rr_cert_set_t *s, uint8_t kind, const uint8_t *fp, bool *found)
{
	size_t lo = 0;
	size_t hi = s->count;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (rr_cert_key_cmp(s->rows[mid].kind, s->rows[mid].fp, kind, fp) < 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	*found = lo < s->count && rr_cert_key_cmp(s->rows[lo].kind, s->rows[lo].fp, kind, fp) == 0;
	return lo;
}

const rr_cert_row_t *rr_cert_set_find(const rr_cert_set_t *s, uint8_t kind, const uint8_t *fp)
{
	bool found = false;
	size_t i = lower_bound(s, kind, fp, &found);

	return found ? &s->rows[i] : NULL;
}

bool rr_cert_set_room(const rr_cert_set_t *s, size_t rows, size_t bytes)
{
	return rows <= s->max_rows - s->count && bytes <= s->max_bytes - s->bytes;
}

static size_t name_off(const rr_cert_set_t *s, size_t i)
{
	return i < s->count ? (size_t) (s->rows[i].name - s->names) : s->name_used;
}

static void remove_at(rr_cert_set_t *s, size_t i)
{
	size_t off = name_off(s, i);
	size_t len = s->rows[i].name_len;

	memmove(s->names + off, s->names + off + len, s->name_used - off - len);
	s->name_used -= len;
	s->bytes -= rr_cert_row_size(&s->rows[i]);
	memmove(&s->rows[i], &s->rows[i + 1], (s->count - i - 1) * sizeof(rr_cert_row_t));
	s->count--;

	for (size_t j = i; j < s->count; j++) {
		s->rows[j].name -= len;
	}
}

static void insert_at(rr_cert_set_t *s, size_t i, const rr_cert_row_t *r)
{
	size_t off = name_off(s, i);
	size_t len = r->name_len;

	memmove(s->names + off + len, s->names + off, s->name_used - off);
	memcpy(s->names + off, r->name, len);
	s->name_used += len;

	for (size_t j = i; j < s->count; j++) {
		s->rows[j].name += len;
	}

	memmove(&s->rows[i + 1], &s->rows[i], (s->count - i) * sizeof(rr_cert_row_t));
	s->rows[i] = *r;
	s->rows[i].name = s->names + off;
	s->count++;
	s->bytes += rr_cert_row_size(r);
}

rr_status_t rr_cert_set_put(rr_cert_set_t *s, const rr_cert_row_t *r)
{
	if (!rr_cert_row_valid(r)) {
		return RR_ERR_INVALID;
	}

	bool found = false;
	size_t i = lower_bound(s, r->kind, r->fp, &found);
	size_t size = rr_cert_row_size(r);

	if (!found) {
		if (!rr_cert_set_room(s, 1, size)) {
			return RR_ERR_LIMIT;
		}

		insert_at(s, i, r);
		return RR_OK;
	}

	if (r->last_day <= s->rows[i].last_day) {
		return RR_OK;
	}

	size_t old = rr_cert_row_size(&s->rows[i]);

	if (size > old && !rr_cert_set_room(s, 0, size - old)) {
		return RR_ERR_LIMIT;
	}

	remove_at(s, i);
	insert_at(s, i, r);
	return RR_OK;
}

void rr_cert_set_filter(rr_cert_set_t *s, rr_cert_set_keep_fn keep, void *ctx)
{
	size_t kept = 0;
	size_t used = 0;
	size_t bytes = 0;

	for (size_t i = 0; i < s->count; i++) {
		rr_cert_row_t r = s->rows[i];

		if (!keep(ctx, &r)) {
			continue;
		}

		/* Names are in key order, so a kept name only moves down. */
		memmove(s->names + used, r.name, r.name_len);
		r.name = s->names + used;
		s->rows[kept++] = r;
		used += r.name_len;
		bytes += rr_cert_row_size(&r);
	}

	s->count = kept;
	s->name_used = used;
	s->bytes = bytes;
}

void rr_cert_set_clear(rr_cert_set_t *s)
{
	s->count = 0;
	s->bytes = 0;
	s->name_used = 0;
}
