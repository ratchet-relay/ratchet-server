/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_compile_internal.h"

/* The two-part key a||b against q: the same order as comparing the joined bytes. */
static int cmp_key(const char *a, size_t alen, const char *b, size_t blen, rr_pb_str_t q)
{
	size_t total = alen + blen;
	size_t n = total < q.len ? total : q.len;

	for (size_t i = 0; i < n; i++) {
		unsigned char x = (unsigned char) (i < alen ? a[i] : b[i - alen]);
		unsigned char y = (unsigned char) q.text[i];

		if (x != y) {
			return x < y ? -1 : 1;
		}
	}

	if (total == q.len) {
		return 0;
	}

	return total < q.len ? -1 : 1;
}

static int cmp_sym(const rr_pbc_t *c, uint32_t i, uint32_t j)
{
	return cmp_key(c->syms[i].qname.text, c->syms[i].qname.len, NULL, 0, c->syms[j].qname);
}

static void sift_down(const rr_pbc_t *c, uint32_t *a, uint32_t root, uint32_t end)
{
	for (;;) {
		uint32_t child = 2 * root + 1;

		if (child >= end) {
			return;
		}

		if (child + 1 < end && cmp_sym(c, a[child], a[child + 1]) < 0) {
			child++;
		}

		if (cmp_sym(c, a[root], a[child]) >= 0) {
			return;
		}

		uint32_t tmp = a[root];

		a[root] = a[child];
		a[child] = tmp;
		root = child;
	}
}

static void sort_order(const rr_pbc_t *c)
{
	uint32_t n = c->sym_count;
	uint32_t *a = c->order;

	for (uint32_t start = n / 2; start > 0; start--) {
		sift_down(c, a, start - 1, n);
	}

	for (uint32_t end = n; end > 1; end--) {
		uint32_t tmp = a[0];

		a[0] = a[end - 1];
		a[end - 1] = tmp;
		sift_down(c, a, 0, end - 1);
	}
}

static int32_t find2(const rr_pbc_t *c, const char *a, size_t alen, const char *b, size_t blen)
{
	uint32_t lo = 0;
	uint32_t hi = c->sym_count;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		const rr_pbc_sym_t *s = &c->syms[c->order[mid]];
		int r = cmp_key(a, alen, b, blen, s->qname);

		if (r == 0) {
			return (int32_t) c->order[mid];
		}

		if (r < 0) {
			hi = mid;
		} else {
			lo = mid + 1;
		}
	}

	return -1;
}

int32_t rr_pbc_find(const rr_pbc_t *c, const char *name, size_t len)
{
	return find2(c, name, len, NULL, 0);
}

static bool is_package(const rr_pbc_t *c, const char *a, size_t alen, const char *b, size_t blen)
{
	size_t len = alen + blen;

	for (uint32_t f = 0; f < c->file_count; f++) {
		rr_pb_str_t pkg = c->files[f].tree->package;
		bool same = pkg.len >= len;

		for (size_t i = 0; same && i < len; i++) {
			same = (i < alen ? a[i] : b[i - alen]) == pkg.text[i];
		}

		if (same && (pkg.len == len || pkg.text[len] == '.')) {
			return true;
		}
	}

	return false;
}

static uint32_t count_msg(const rr_pb_msg_t *m)
{
	uint32_t n = 1;

	for (const rr_pb_enum_t *e = m->enums; e != NULL; e = e->next) {
		n++;
	}

	for (const rr_pb_msg_t *child = m->msgs; child != NULL; child = child->next) {
		n += count_msg(child);
	}

	return n;
}

static uint32_t count_file(const rr_pb_file_t *f)
{
	uint32_t n = 0;

	for (const rr_pb_msg_t *m = f->msgs; m != NULL; m = m->next) {
		n += count_msg(m);
	}

	for (const rr_pb_enum_t *e = f->enums; e != NULL; e = e->next) {
		n++;
	}

	return n;
}

static rr_pb_perr_t make_qname(rr_pbc_t *c, uint32_t file, rr_pb_str_t prefix, rr_pb_str_t name,
                               uint32_t line, uint32_t col, rr_pb_str_t *out)
{
	size_t len = prefix.len + (prefix.len != 0 ? 1 : 0) + name.len;
	size_t parts = 1;

	if (len > RR_PB_MAX_NAME_BYTES) {
		return rr_pbc_fail(c, RR_PB_PERR_LIMIT, file, line, col, "a full name is over 255 bytes",
		                   name);
	}

	char *q = rr_pbc_new(c, c->scratch, len, 1);

	if (q == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	if (prefix.len != 0) {
		memcpy(q, prefix.text, prefix.len);
		q[prefix.len] = '.';
		memcpy(q + prefix.len + 1, name.text, name.len);
	} else {
		memcpy(q, name.text, name.len);
	}

	for (size_t i = 0; i < len; i++) {
		if (q[i] == '.') {
			parts++;
		}
	}

	if (parts > RR_PB_MAX_NAME_PARTS) {
		return rr_pbc_fail(c, RR_PB_PERR_LIMIT, file, line, col,
		                   "a full name has more than 16 parts", name);
	}

	out->text = q;
	out->len = len;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t add_enum(rr_pbc_t *c, uint32_t file, rr_pb_str_t prefix, const rr_pb_enum_t *e)
{
	rr_pb_str_t q = {NULL, 0};

	RR_PBC_TRY(make_qname(c, file, prefix, e->name, e->line, e->col, &q));

	rr_pbc_sym_t *s = &c->syms[c->sym_count++];

	s->qname = q;
	s->file = file;
	s->enm = e;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t add_msg(rr_pbc_t *c, uint32_t file, rr_pb_str_t prefix, const rr_pb_msg_t *m)
{
	rr_pb_str_t q = {NULL, 0};

	RR_PBC_TRY(make_qname(c, file, prefix, m->name, m->line, m->col, &q));

	rr_pbc_sym_t *s = &c->syms[c->sym_count++];

	s->qname = q;
	s->file = file;
	s->msg = m;
	s->res = rr_pbc_new(c, c->scratch, m->field_count, sizeof(int32_t));

	if (s->res == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	for (uint32_t i = 0; i < m->field_count; i++) {
		s->res[i] = -1;
	}

	for (const rr_pb_enum_t *e = m->enums; e != NULL; e = e->next) {
		RR_PBC_TRY(add_enum(c, file, q, e));
	}

	for (const rr_pb_msg_t *child = m->msgs; child != NULL; child = child->next) {
		RR_PBC_TRY(add_msg(c, file, q, child));
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t find_duplicates(rr_pbc_t *c)
{
	for (uint32_t i = 1; i < c->sym_count; i++) {
		uint32_t a = c->order[i - 1];
		uint32_t b = c->order[i];

		if (cmp_sym(c, a, b) != 0) {
			continue;
		}

		const rr_pbc_sym_t *later = &c->syms[a > b ? a : b];
		rr_pb_str_t name = later->msg != NULL ? later->msg->name : later->enm->name;
		uint32_t line = later->msg != NULL ? later->msg->line : later->enm->line;
		uint32_t col = later->msg != NULL ? later->msg->col : later->enm->col;

		return rr_pbc_fail(c, RR_PB_PERR_DUPLICATE, later->file, line, col,
		                   "two types have the same full name", name);
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbc_collect(rr_pbc_t *c)
{
	uint32_t total = 0;

	for (uint32_t f = 0; f < c->file_count; f++) {
		total += count_file(c->files[f].tree);
	}

	c->syms = rr_pbc_new(c, c->scratch, total, sizeof(*c->syms));
	c->order = rr_pbc_new(c, c->scratch, total, sizeof(*c->order));

	if (c->syms == NULL || c->order == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	for (uint32_t f = 0; f < c->file_count; f++) {
		const rr_pb_file_t *tree = c->files[f].tree;

		for (const rr_pb_msg_t *m = tree->msgs; m != NULL; m = m->next) {
			RR_PBC_TRY(add_msg(c, f, tree->package, m));
		}

		for (const rr_pb_enum_t *e = tree->enums; e != NULL; e = e->next) {
			RR_PBC_TRY(add_enum(c, f, tree->package, e));
		}
	}

	for (uint32_t i = 0; i < c->sym_count; i++) {
		c->order[i] = i;
	}

	sort_order(c);
	return find_duplicates(c);
}

static int32_t resolve_name(const rr_pbc_t *c, rr_pb_str_t scope, rr_pb_str_t name)
{
	char buf[RR_PB_MAX_NAME_BYTES + 2];

	if (name.text[0] == '.') {
		return find2(c, name.text + 1, name.len - 1, NULL, 0);
	}

	size_t first = 0;

	while (first < name.len && name.text[first] != '.') {
		first++;
	}

	buf[0] = '.';
	memcpy(buf + 1, name.text, name.len);

	size_t k = scope.len;

	for (;;) {
		bool hit;
		int32_t full;

		if (k > 0) {
			hit = find2(c, scope.text, k, buf, 1 + first) >= 0 ||
			      is_package(c, scope.text, k, buf, 1 + first);
			full = hit ? find2(c, scope.text, k, buf, 1 + name.len) : -1;
		} else {
			hit = find2(c, name.text, first, NULL, 0) >= 0 ||
			      is_package(c, name.text, first, NULL, 0);
			full = hit ? find2(c, name.text, name.len, NULL, 0) : -1;
		}

		if (hit) {
			return full;
		}

		if (k == 0) {
			return -1;
		}

		while (k > 0 && scope.text[k - 1] != '.') {
			k--;
		}

		if (k > 0) {
			k--;
		}
	}
}

static rr_pb_perr_t resolve_field(rr_pbc_t *c, rr_pbc_sym_t *s, uint32_t idx,
                                  const rr_pb_field_t *f)
{
	rr_pb_str_t name = {NULL, 0};

	if (f->type == RR_PB_T_NAMED) {
		name = f->type_name;
	} else if (f->type == RR_PB_T_MAP && f->value_type == RR_PB_T_NAMED) {
		name = f->value_name;
	}

	if (name.len == 0) {
		return RR_PB_PERR_OK;
	}

	if (name.len > RR_PB_MAX_NAME_BYTES) {
		return rr_pbc_fail(c, RR_PB_PERR_LIMIT, s->file, f->line, f->col,
		                   "a type name is over 255 bytes", name);
	}

	int32_t r = resolve_name(c, s->qname, name);

	if (r < 0) {
		return rr_pbc_fail(c, RR_PB_PERR_UNRESOLVED, s->file, f->line, f->col,
		                   "no type has this name", name);
	}

	if (((c->files[s->file].visible >> c->syms[r].file) & 1) == 0) {
		return rr_pbc_fail(c, RR_PB_PERR_IMPORT, s->file, f->line, f->col,
		                   "the type is in a file that is not imported", name);
	}

	s->res[idx] = r;
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pbc_resolve_all(rr_pbc_t *c)
{
	for (uint32_t i = 0; i < c->sym_count; i++) {
		rr_pbc_sym_t *s = &c->syms[i];

		if (s->msg == NULL || s->file >= c->bundle_count) {
			continue;
		}

		uint32_t idx = 0;

		for (const rr_pb_field_t *f = s->msg->fields; f != NULL; f = f->next) {
			RR_PBC_TRY(resolve_field(c, s, idx, f));
			idx++;
		}
	}

	return RR_PB_PERR_OK;
}
