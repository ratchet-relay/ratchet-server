#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/cert_payload.h"

bool rr_cert_row_valid(const rr_cert_row_t *r)
{
	bool leaf = r->kind == RR_CERT_KIND_LEAF;

	if ((!leaf && r->kind != RR_CERT_KIND_CA) || r->name_len == 0 ||
	    r->name_len > RR_CERT_NAME_MAX || r->name == NULL || r->not_after < r->not_before) {
		return false;
	}

	if ((r->flags & ~RR_CERT_FLAG_NAME_CUT) != 0 || (leaf && r->flags != 0)) {
		return false;
	}

	uint8_t low = leaf ? 0x21u : 0x20u;

	for (size_t i = 0; i < r->name_len; i++) {
		uint8_t c = (uint8_t) r->name[i];

		if (c < low || c > 0x7Eu) {
			return false;
		}
	}

	return true;
}

int rr_cert_key_cmp(uint8_t kind_a, const uint8_t *fp_a, uint8_t kind_b, const uint8_t *fp_b)
{
	if (kind_a != kind_b) {
		return kind_a < kind_b ? -1 : 1;
	}

	return memcmp(fp_a, fp_b, RR_CERT_FP_BYTES);
}

size_t rr_cert_row_size(const rr_cert_row_t *r)
{
	return RR_CERT_ROW_FIXED + (size_t) r->name_len;
}

void rr_cert_row_encode(const rr_cert_row_t *r, uint8_t *out)
{
	out[0] = r->kind;
	out[1] = r->flags;
	rr_put_le16(out + 2, r->name_len);
	rr_put_le32(out + 4, r->last_day);
	rr_put_le64(out + 8, (uint64_t) r->not_before);
	rr_put_le64(out + 16, (uint64_t) r->not_after);
	memcpy(out + 24, r->fp, RR_CERT_FP_BYTES);
	memcpy(out + 56, r->issuer, RR_CERT_FP_BYTES);
	memcpy(out + RR_CERT_ROW_FIXED, r->name, r->name_len);
}

rr_status_t rr_cert_row_decode(const uint8_t *in, size_t len, rr_cert_row_t *out, size_t *used)
{
	if (len < RR_CERT_ROW_FIXED) {
		return RR_ERR_CORRUPT;
	}

	rr_cert_row_t r;

	r.kind = in[0];
	r.flags = in[1];
	r.name_len = rr_get_le16(in + 2);
	r.last_day = rr_get_le32(in + 4);
	r.not_before = (int64_t) rr_get_le64(in + 8);
	r.not_after = (int64_t) rr_get_le64(in + 16);
	memcpy(r.fp, in + 24, RR_CERT_FP_BYTES);
	memcpy(r.issuer, in + 56, RR_CERT_FP_BYTES);
	r.name = (const char *) (in + RR_CERT_ROW_FIXED);

	if (len - RR_CERT_ROW_FIXED < r.name_len || !rr_cert_row_valid(&r)) {
		return RR_ERR_CORRUPT;
	}

	*out = r;
	*used = rr_cert_row_size(&r);
	return RR_OK;
}

/* True when the key of b orders after the key of a. */
static bool ascends(uint8_t kind_a, const uint8_t *fp_a, uint8_t kind_b, const uint8_t *fp_b)
{
	return rr_cert_key_cmp(kind_a, fp_a, kind_b, fp_b) < 0;
}

static bool del_valid(const rr_cert_del_t *d)
{
	return d->kind == RR_CERT_KIND_LEAF || d->kind == RR_CERT_KIND_CA;
}

/* True when the sorted puts and deletes share no key. */
static bool disjoint(const rr_cert_seen_t *s)
{
	size_t j = 0;

	for (size_t i = 0; i < s->put_count && j < s->del_count; i++) {
		const rr_cert_row_t *p = &s->puts[i];
		int c = -1;

		while (j < s->del_count &&
		       (c = rr_cert_key_cmp(s->dels[j].kind, s->dels[j].fp, p->kind, p->fp)) < 0) {
			j++;
		}

		if (j < s->del_count && c == 0) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_cert_seen_encode(const rr_cert_seen_t *s, uint8_t *out, size_t cap, size_t *len)
{
	size_t total = RR_CERT_SEEN_FIXED;

	if (s->put_count + s->del_count == 0 || s->put_count > UINT16_MAX ||
	    s->del_count > UINT16_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < s->put_count; i++) {
		const rr_cert_row_t *r = &s->puts[i];
		const rr_cert_row_t *prev = i > 0 ? &s->puts[i - 1] : NULL;

		if (!rr_cert_row_valid(r) ||
		    (prev != NULL && !ascends(prev->kind, prev->fp, r->kind, r->fp))) {
			return RR_ERR_INVALID;
		}

		total += rr_cert_row_size(r);
	}

	for (size_t i = 0; i < s->del_count; i++) {
		const rr_cert_del_t *d = &s->dels[i];
		const rr_cert_del_t *prev = i > 0 ? &s->dels[i - 1] : NULL;

		if (!del_valid(d) || (prev != NULL && !ascends(prev->kind, prev->fp, d->kind, d->fp))) {
			return RR_ERR_INVALID;
		}

		total += RR_CERT_DELETE_BYTES;
	}

	if (total > RR_CERT_SEEN_MAX_BYTES || total > cap || !disjoint(s)) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, RR_CERT_SEEN_FIXED);
	out[0] = RR_CERT_SEEN_VERSION;
	rr_put_le16(out + 2, (uint16_t) s->put_count);
	rr_put_le16(out + 4, (uint16_t) s->del_count);

	size_t p = RR_CERT_SEEN_FIXED;

	for (size_t i = 0; i < s->put_count; i++) {
		rr_cert_row_encode(&s->puts[i], out + p);
		p += rr_cert_row_size(&s->puts[i]);
	}

	for (size_t i = 0; i < s->del_count; i++) {
		memset(out + p, 0, RR_CERT_DELETE_BYTES);
		out[p] = s->dels[i].kind;
		memcpy(out + p + 4, s->dels[i].fp, RR_CERT_FP_BYTES);
		p += RR_CERT_DELETE_BYTES;
	}

	*len = p;
	return RR_OK;
}

void rr_cert_seen_del(const rr_cert_seen_view_t *v, size_t i, rr_cert_del_t *out)
{
	const uint8_t *d = v->dels + i * RR_CERT_DELETE_BYTES;

	out->kind = d[0];
	memcpy(out->fp, d + 4, RR_CERT_FP_BYTES);
}

bool rr_cert_seen_next_put(const rr_cert_seen_view_t *v, size_t *pos, rr_cert_row_t *out)
{
	size_t span = (size_t) (v->dels - v->puts);
	size_t used = 0;

	if (*pos >= span || rr_cert_row_decode(v->puts + *pos, span - *pos, out, &used) != RR_OK) {
		return false;
	}

	*pos += used;
	return true;
}

/* The deletes of a view whose put span is set: each valid, ascending, and not a put key. */
static rr_status_t check_dels(const rr_cert_seen_view_t *v)
{
	size_t pos = 0;
	rr_cert_row_t put;
	bool have = rr_cert_seen_next_put(v, &pos, &put);

	for (size_t i = 0; i < v->del_count; i++) {
		const uint8_t *raw = v->dels + i * RR_CERT_DELETE_BYTES;
		rr_cert_del_t d;

		if (raw[1] != 0 || raw[2] != 0 || raw[3] != 0) {
			return RR_ERR_CORRUPT;
		}

		rr_cert_seen_del(v, i, &d);

		if (!del_valid(&d)) {
			return RR_ERR_CORRUPT;
		}

		if (i > 0) {
			rr_cert_del_t prev;

			rr_cert_seen_del(v, i - 1, &prev);

			if (!ascends(prev.kind, prev.fp, d.kind, d.fp)) {
				return RR_ERR_CORRUPT;
			}
		}

		int c = -1;

		while (have && (c = rr_cert_key_cmp(put.kind, put.fp, d.kind, d.fp)) < 0) {
			have = rr_cert_seen_next_put(v, &pos, &put);
		}

		if (have && c == 0) {
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}

rr_status_t rr_cert_seen_decode(const uint8_t *in, size_t len, rr_cert_seen_view_t *out)
{
	if (len < RR_CERT_SEEN_FIXED || len > RR_CERT_SEEN_MAX_BYTES || in[0] != RR_CERT_SEEN_VERSION ||
	    in[1] != 0 || rr_get_le16(in + 6) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_cert_seen_view_t v;

	v.put_count = rr_get_le16(in + 2);
	v.del_count = rr_get_le16(in + 4);
	v.puts = in + RR_CERT_SEEN_FIXED;

	if (v.put_count == 0 && v.del_count == 0) {
		return RR_ERR_CORRUPT;
	}

	size_t p = RR_CERT_SEEN_FIXED;
	rr_cert_row_t prev;

	for (size_t i = 0; i < v.put_count; i++) {
		rr_cert_row_t r;
		size_t used = 0;

		if (rr_cert_row_decode(in + p, len - p, &r, &used) != RR_OK ||
		    (i > 0 && !ascends(prev.kind, prev.fp, r.kind, r.fp))) {
			return RR_ERR_CORRUPT;
		}

		prev = r;
		p += used;
	}

	if ((len - p) / RR_CERT_DELETE_BYTES != v.del_count || (len - p) % RR_CERT_DELETE_BYTES != 0) {
		return RR_ERR_CORRUPT;
	}

	v.dels = in + p;

	rr_status_t st = check_dels(&v);

	if (st == RR_OK) {
		*out = v;
	}

	return st;
}
