/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_compile_internal.h"

rr_pb_perr_t rr_pbc_fail(rr_pbc_t *c, rr_pb_perr_t code, uint32_t file, uint32_t line, uint32_t col,
                         const char *text, rr_pb_str_t subject)
{
	if (c->err->code == RR_PB_PERR_OK) {
		c->err->code = code;
		c->err->file = file;
		c->err->line = line;
		c->err->col = col;
		c->err->text = text;
		c->err->subject = subject;
	}

	return code;
}

void *rr_pbc_new(rr_pbc_t *c, const rr_pb_alloc_t *a, size_t count, size_t size)
{
	rr_pb_str_t none = {NULL, 0};

	if (count == 0) {
		count = 1;
	}

	if (size != 0 && count > (size_t) 0x7fffffff / size) {
		rr_pbc_fail(c, RR_PB_PERR_NOMEM, 0, 0, 0, "out of memory", none);
		return NULL;
	}

	void *p = a->alloc(a->ctx, count * size);

	if (p == NULL) {
		rr_pbc_fail(c, RR_PB_PERR_NOMEM, 0, 0, 0, "out of memory", none);
		return NULL;
	}

	memset(p, 0, count * size);
	return p;
}

static bool str_eq(rr_pb_str_t a, rr_pb_str_t b)
{
	return a.len == b.len && (a.len == 0 || memcmp(a.text, b.text, a.len) == 0);
}

static rr_pb_perr_t parse_one(rr_pbc_t *c, uint32_t idx)
{
	rr_pbc_file_t *f = &c->files[idx];
	rr_pb_error_t perr;
	rr_pb_perr_t rc = rr_pb_parse(c->scratch, f->text.text, f->text.len, &f->tree, &perr);

	if (rc != RR_PB_PERR_OK) {
		rr_pbc_fail(c, rc, idx, perr.line, perr.col, perr.text, perr.subject);
	}

	return rc;
}

/* The index of the file for an import path, or -1. It loads a well-known file on first use. */
static rr_pb_perr_t find_import(rr_pbc_t *c, rr_pb_str_t path, int32_t *idx)
{
	for (uint32_t i = 0; i < c->file_count; i++) {
		if (str_eq(c->files[i].path, path)) {
			*idx = (int32_t) i;
			return RR_PB_PERR_OK;
		}
	}

	*idx = -1;

	for (size_t i = 0; i < rr_pbc_wellknown_count(); i++) {
		const rr_pbc_wellknown_t *w = rr_pbc_wellknown_get(i);
		rr_pb_str_t wpath = {w->path, strlen(w->path)};

		if (!str_eq(wpath, path)) {
			continue;
		}

		uint32_t n = c->file_count++;

		c->files[n].path = wpath;
		c->files[n].text.text = w->text;
		c->files[n].text.len = strlen(w->text);
		RR_PBC_TRY(parse_one(c, n));
		*idx = (int32_t) n;
		break;
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t link_imports(rr_pbc_t *c)
{
	for (uint32_t f = 0; f < c->file_count; f++) {
		for (const rr_pb_import_t *imp = c->files[f].tree->imports; imp != NULL; imp = imp->next) {
			int32_t idx;

			RR_PBC_TRY(find_import(c, imp->path, &idx));

			if (idx < 0) {
				return rr_pbc_fail(c, RR_PB_PERR_IMPORT, f, imp->line, imp->col,
				                   "the import is not in the bundle", imp->path);
			}

			c->files[f].direct |= (uint64_t) 1 << idx;

			if (imp->is_public) {
				c->files[f].pub |= (uint64_t) 1 << idx;
			}
		}
	}

	return RR_PB_PERR_OK;
}

/* Close every mask over itself: bit j of mask[i] pulls in mask[j]. */
static void close_masks(uint64_t *mask, uint32_t n)
{
	bool changed = true;

	while (changed) {
		changed = false;

		for (uint32_t i = 0; i < n; i++) {
			uint64_t before = mask[i];

			for (uint32_t j = 0; j < n; j++) {
				if ((before >> j) & 1) {
					mask[i] |= mask[j];
				}
			}

			if (mask[i] != before) {
				changed = true;
			}
		}
	}
}

static rr_pb_perr_t check_graph(rr_pbc_t *c)
{
	uint64_t reach[RR_PBC_FILES_MAX];
	uint64_t pubreach[RR_PBC_FILES_MAX];

	for (uint32_t i = 0; i < c->file_count; i++) {
		reach[i] = c->files[i].direct;
		pubreach[i] = c->files[i].pub;
	}

	close_masks(reach, c->file_count);
	close_masks(pubreach, c->file_count);

	for (uint32_t i = 0; i < c->file_count; i++) {
		if ((reach[i] >> i) & 1) {
			rr_pb_str_t path = c->files[i].path;

			return rr_pbc_fail(c, RR_PB_PERR_IMPORT, i, 1, 1, "the imports form a cycle", path);
		}

		uint64_t visible = (uint64_t) 1 << i | c->files[i].direct;

		for (uint32_t j = 0; j < c->file_count; j++) {
			if ((c->files[i].direct >> j) & 1) {
				visible |= pubreach[j];
			}
		}

		c->files[i].visible = visible;
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbc_load(rr_pbc_t *c)
{
	for (uint32_t i = 0; i < c->bundle_count; i++) {
		RR_PBC_TRY(parse_one(c, i));
	}

	RR_PBC_TRY(link_imports(c));
	return check_graph(c);
}

static rr_pb_perr_t check_bundle(rr_pbc_t *c, const rr_pb_bundle_t *b)
{
	rr_pb_str_t none = {NULL, 0};
	size_t total = 0;

	if (b->count == 0 || b->count > RR_PB_MAX_BUNDLE_FILES) {
		return rr_pbc_fail(c, RR_PB_PERR_LIMIT, 0, 0, 0, "a bundle has 1 to 32 files", none);
	}

	if (b->root_file >= b->count) {
		return rr_pbc_fail(c, RR_PB_PERR_SCHEMA, 0, 0, 0, "the root file is not in the bundle",
		                   none);
	}

	for (size_t i = 0; i < b->count; i++) {
		rr_pb_str_t path = b->files[i].path;

		if (path.len == 0 || path.len > RR_PB_MAX_NAME_BYTES) {
			return rr_pbc_fail(c, RR_PB_PERR_SCHEMA, (uint32_t) i, 0, 0,
			                   "a file path has 1 to 255 bytes", none);
		}

		for (size_t j = 0; j < i; j++) {
			if (str_eq(path, b->files[j].path)) {
				return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, (uint32_t) i, 0, 0,
				                   "two files have the same path", path);
			}
		}

		total += b->files[i].text.len;

		if (total > RR_PB_MAX_BUNDLE_BYTES) {
			return rr_pbc_fail(c, RR_PB_PERR_LIMIT, (uint32_t) i, 0, 0, "the bundle is over 256 KB",
			                   none);
		}
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pb_compile(const rr_pb_alloc_t *scratch, const rr_pb_alloc_t *out,
                           const rr_pb_bundle_t *bundle, rr_pb_schema_t **schema,
                           rr_pb_error_t *err)
{
	rr_pbc_t c;

	memset(&c, 0, sizeof(c));
	c.scratch = scratch;
	c.out = out;
	c.err = err;
	c.bundle = bundle;
	err->code = RR_PB_PERR_OK;
	err->line = 0;
	err->col = 0;
	err->text = "ok";
	err->file = 0;
	err->subject.text = NULL;
	err->subject.len = 0;
	*schema = NULL;

	if (check_bundle(&c, bundle) != RR_PB_PERR_OK) {
		return err->code;
	}

	c.bundle_count = (uint32_t) bundle->count;
	c.file_count = c.bundle_count;

	for (uint32_t i = 0; i < c.bundle_count; i++) {
		c.files[i].path = bundle->files[i].path;
		c.files[i].text = bundle->files[i].text;
	}

	if (rr_pbc_load(&c) != RR_PB_PERR_OK || rr_pbc_collect(&c) != RR_PB_PERR_OK) {
		return err->code;
	}

	int32_t root = rr_pbc_find(&c, bundle->root_message.text, bundle->root_message.len);

	if (root < 0 || c.syms[root].msg == NULL || c.syms[root].file != bundle->root_file) {
		rr_pbc_fail(&c, RR_PB_PERR_SCHEMA, (uint32_t) bundle->root_file, 0, 0,
		            "the root message is not in the root file", bundle->root_message);
		return err->code;
	}

	if (rr_pbc_resolve_all(&c) != RR_PB_PERR_OK || rr_pbc_check(&c) != RR_PB_PERR_OK ||
	    rr_pbc_build(&c, root, schema) != RR_PB_PERR_OK) {
		*schema = NULL;
		return err->code;
	}

	return RR_PB_PERR_OK;
}
