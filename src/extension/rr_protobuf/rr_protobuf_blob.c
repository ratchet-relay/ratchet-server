/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "rr_protobuf_blob.h"
#include "rr_protobuf_limits.h"

#define HEAD_BYTES 12u
#define VERSION_HEAD_BYTES 8u

typedef struct {
	const uint8_t *p;
	size_t left;
} reader_t;

static bool take(reader_t *r, size_t n, const uint8_t **out)
{
	if (r->left < n) {
		return false;
	}

	*out = r->p;
	r->p += n;
	r->left -= n;
	return true;
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t) b[0] | ((uint32_t) b[1] << 8) | ((uint32_t) b[2] << 16) |
	       ((uint32_t) b[3] << 24);
}

static bool get16(reader_t *r, uint32_t *v)
{
	const uint8_t *b;

	if (!take(r, 2, &b)) {
		return false;
	}

	*v = (uint32_t) b[0] | ((uint32_t) b[1] << 8);
	return true;
}

static bool get32(reader_t *r, uint32_t *v)
{
	const uint8_t *b;

	if (!take(r, 4, &b)) {
		return false;
	}

	*v = le32(b);
	return true;
}

static void put16(uint8_t *o, uint32_t v)
{
	o[0] = (uint8_t) v;
	o[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t *o, uint32_t v)
{
	put16(o, v);
	put16(o + 2, v >> 16);
}

static void *alloc_zeroed(const rr_pb_alloc_t *a, size_t n, size_t each)
{
	void *p = a->alloc(a->ctx, n * each);

	if (p != NULL) {
		memset(p, 0, n * each);
	}

	return p;
}

static rr_pb_blob_err_t read_bundle(const rr_pb_alloc_t *alloc, reader_t *r, rr_pb_ver_t *out,
                                    bool allow_purged)
{
	uint32_t root_len;
	uint32_t files;
	const uint8_t *b;
	size_t text_total = 0;

	if (!get16(r, &root_len) || root_len > RR_PB_MAX_NAME_BYTES || !take(r, root_len, &b)) {
		return RR_PB_BLOB_CORRUPT;
	}

	if (root_len == 0) {
		uint32_t none;

		if (!allow_purged || !get16(r, &none) || none != 0) {
			return RR_PB_BLOB_CORRUPT;
		}

		return RR_PB_BLOB_OK;
	}

	out->root.text = (const char *) b;
	out->root.len = root_len;

	if (!get16(r, &files) || files == 0) {
		return RR_PB_BLOB_CORRUPT;
	}

	if (files > RR_PB_MAX_BUNDLE_FILES) {
		return RR_PB_BLOB_LIMIT;
	}

	out->files = alloc_zeroed(alloc, files, sizeof(*out->files));

	if (out->files == NULL) {
		return RR_PB_BLOB_NOMEM;
	}

	out->file_count = (uint16_t) files;

	for (uint32_t i = 0; i < files; i++) {
		uint32_t name_len;
		uint32_t text_len;
		const uint8_t *name;
		const uint8_t *text;

		if (!get16(r, &name_len) || !get32(r, &text_len) || name_len == 0 ||
		    name_len > RR_PB_MAX_NAME_BYTES) {
			return RR_PB_BLOB_CORRUPT;
		}

		if (text_len > RR_PB_MAX_BUNDLE_BYTES - text_total) {
			return RR_PB_BLOB_LIMIT;
		}

		text_total += text_len;

		if (!take(r, name_len, &name) || !take(r, text_len, &text)) {
			return RR_PB_BLOB_CORRUPT;
		}

		out->files[i].path.text = (const char *) name;
		out->files[i].path.len = name_len;
		out->files[i].text.text = (const char *) text;
		out->files[i].text.len = text_len;
	}

	return RR_PB_BLOB_OK;
}

rr_pb_blob_err_t rr_pb_bundle_decode(const rr_pb_alloc_t *alloc, const uint8_t *buf, size_t len,
                                     rr_pb_ver_t *out)
{
	reader_t r = {buf, len};

	memset(out, 0, sizeof(*out));

	rr_pb_blob_err_t rc = read_bundle(alloc, &r, out, false);

	return rc == RR_PB_BLOB_OK && r.left != 0 ? RR_PB_BLOB_CORRUPT : rc;
}

size_t rr_pb_bundle_size(const rr_pb_ver_t *v)
{
	size_t total = 4u + v->root.len;
	size_t text_total = 0;

	if (rr_pb_ver_purged(v)) {
		return 4;
	}

	if (v->root.len == 0 || v->root.len > RR_PB_MAX_NAME_BYTES || v->file_count == 0 ||
	    v->file_count > RR_PB_MAX_BUNDLE_FILES) {
		return 0;
	}

	for (size_t i = 0; i < v->file_count; i++) {
		const rr_pb_source_t *f = &v->files[i];

		if (f->path.len == 0 || f->path.len > RR_PB_MAX_NAME_BYTES ||
		    f->text.len > RR_PB_MAX_BUNDLE_BYTES - text_total) {
			return 0;
		}

		text_total += f->text.len;
		total += 6u + f->path.len + f->text.len;
	}

	return total;
}

size_t rr_pb_bundle_encode(const rr_pb_ver_t *v, uint8_t *out, size_t cap)
{
	size_t size = rr_pb_bundle_size(v);
	uint8_t *o = out;

	if (size == 0 || size > cap) {
		return 0;
	}

	if (rr_pb_ver_purged(v)) {
		memset(o, 0, 4);
		return 4;
	}

	put16(o, (uint32_t) v->root.len);
	memcpy(o + 2, v->root.text, v->root.len);
	o += 2u + v->root.len;
	put16(o, v->file_count);
	o += 2;

	for (size_t i = 0; i < v->file_count; i++) {
		const rr_pb_source_t *f = &v->files[i];

		put16(o, (uint32_t) f->path.len);
		put32(o + 2, (uint32_t) f->text.len);
		memcpy(o + 6, f->path.text, f->path.len);
		memcpy(o + 6 + f->path.len, f->text.text, f->text.len);
		o += 6u + f->path.len + f->text.len;
	}

	return size;
}

rr_pb_blob_err_t rr_pb_blob_decode(const rr_pb_alloc_t *alloc, const uint8_t *buf, size_t len,
                                   rr_pb_blob_t *out)
{
	reader_t r = {buf, len};
	uint32_t format;
	uint32_t count;
	uint32_t accepted = 0;
	uint32_t retired = 0;

	memset(out, 0, sizeof(*out));
	out->next_version = 1;

	if (len == 0) {
		return RR_PB_BLOB_OK;
	}

	if (len > RR_PB_MAX_BLOB_BYTES) {
		return RR_PB_BLOB_LIMIT;
	}

	if (!get32(&r, &format) || !get32(&r, &count) || !get32(&r, &out->next_version) ||
	    format != RR_PB_BLOB_FORMAT || out->next_version == 0) {
		return RR_PB_BLOB_CORRUPT;
	}

	if (count > RR_PB_MAX_VERSIONS + RR_PB_MAX_RETIRED) {
		return RR_PB_BLOB_LIMIT;
	}

	if (count > 0) {
		out->versions = alloc_zeroed(alloc, count, sizeof(*out->versions));

		if (out->versions == NULL) {
			return RR_PB_BLOB_NOMEM;
		}
	}

	for (uint32_t i = 0; i < count; i++) {
		rr_pb_ver_t *v = &out->versions[i];
		const uint8_t *head;

		if (!take(&r, VERSION_HEAD_BYTES, &head)) {
			return RR_PB_BLOB_CORRUPT;
		}

		uint32_t number = le32(head);

		if (number == 0 || number >= out->next_version || head[4] > RR_PB_VS_RETIRED ||
		    head[5] != 0 || head[6] != 0 || head[7] != 0 ||
		    (i > 0 && number <= out->versions[i - 1].number)) {
			return RR_PB_BLOB_CORRUPT;
		}

		accepted += head[4] == RR_PB_VS_RETIRED ? 0u : 1u;
		retired += head[4] == RR_PB_VS_RETIRED ? 1u : 0u;

		if (accepted > RR_PB_MAX_VERSIONS || retired > RR_PB_MAX_RETIRED) {
			return RR_PB_BLOB_LIMIT;
		}

		rr_pb_blob_err_t rc = read_bundle(alloc, &r, v, head[4] == RR_PB_VS_RETIRED);

		if (rc != RR_PB_BLOB_OK) {
			return rc;
		}

		v->number = number;
		v->state = head[4];
	}

	out->count = count;
	return r.left != 0 ? RR_PB_BLOB_CORRUPT : RR_PB_BLOB_OK;
}

size_t rr_pb_blob_size(const rr_pb_blob_t *b)
{
	size_t total = HEAD_BYTES;
	uint32_t accepted = 0;
	uint32_t retired = 0;

	if (b->count > RR_PB_MAX_VERSIONS + RR_PB_MAX_RETIRED || b->next_version == 0) {
		return 0;
	}

	for (uint32_t i = 0; i < b->count; i++) {
		const rr_pb_ver_t *v = &b->versions[i];
		size_t bundle = rr_pb_bundle_size(v);

		if (bundle == 0 || v->state > RR_PB_VS_RETIRED ||
		    (rr_pb_ver_purged(v) && v->state != RR_PB_VS_RETIRED) || v->number == 0 ||
		    v->number >= b->next_version || (i > 0 && v->number <= b->versions[i - 1].number)) {
			return 0;
		}

		accepted += v->state == RR_PB_VS_RETIRED ? 0u : 1u;
		retired += v->state == RR_PB_VS_RETIRED ? 1u : 0u;
		total += VERSION_HEAD_BYTES + bundle;

		if (accepted > RR_PB_MAX_VERSIONS || retired > RR_PB_MAX_RETIRED ||
		    total > RR_PB_MAX_BLOB_BYTES) {
			return 0;
		}
	}

	return total;
}

size_t rr_pb_blob_encode(const rr_pb_blob_t *b, uint8_t *out, size_t cap)
{
	size_t size = rr_pb_blob_size(b);
	uint8_t *o = out;

	if (size == 0 || size > cap) {
		return 0;
	}

	put32(o, RR_PB_BLOB_FORMAT);
	put32(o + 4, b->count);
	put32(o + 8, b->next_version);
	o += HEAD_BYTES;

	for (uint32_t i = 0; i < b->count; i++) {
		const rr_pb_ver_t *v = &b->versions[i];

		put32(o, v->number);
		o[4] = v->state;
		o[5] = 0;
		o[6] = 0;
		o[7] = 0;
		o += VERSION_HEAD_BYTES;
		o += rr_pb_bundle_encode(v, o, (size_t) (out + size - o));
	}

	return size;
}
