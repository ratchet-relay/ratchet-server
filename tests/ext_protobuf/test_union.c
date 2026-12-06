/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_union.h"
#include "rr_protobuf_validate.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

typedef struct {
	unsigned char *mem;
	size_t cap;
	size_t used;
} arena_t;

static void *arena_alloc(void *ctx, size_t size)
{
	arena_t *a = ctx;
	size_t rounded = (size + 15) & ~(size_t) 15;

	if (a->cap - a->used < rounded) {
		return NULL;
	}

	void *p = a->mem + a->used;

	a->used += rounded;
	memset(p, 0, rounded);
	return p;
}

#define ARENA_BYTES (4u * 1024 * 1024)
#define BIG ARENA_BYTES

static unsigned char g_out_mem[ARENA_BYTES];
static unsigned char g_scratch_mem[ARENA_BYTES];
static unsigned char g_table_mem[ARENA_BYTES];
static arena_t g_out = {g_out_mem, ARENA_BYTES, 0};
static arena_t g_scratch = {g_scratch_mem, ARENA_BYTES, 0};
static arena_t g_table = {g_table_mem, ARENA_BYTES, 0};

static const rr_pb_schema_t *g_schemas[RR_PB_MAX_VERSIONS + 2];
static rr_pb_viol_t g_items[16];
static rr_pb_viol_list_t g_viol = {g_items, 16, 0, 0};

#define HEAD "syntax = \"proto3\";\n"

static rr_pb_perr_t compile_all(const char *const *texts, const char *const *roots, size_t n)
{
	g_out.used = 0;

	for (size_t i = 0; i < n; i++) {
		rr_pb_source_t f;
		rr_pb_bundle_t b;
		rr_pb_schema_t *s;
		rr_pb_error_t err;
		const char *root = roots != NULL ? roots[i] : "R";
		static char full[16384];

		if (strncmp(texts[i], "syntax", 6) == 0) {
			snprintf(full, sizeof(full), "%s", texts[i]);
		} else {
			snprintf(full, sizeof(full), "%s%s", HEAD, texts[i]);
		}

		f.path.text = "a.proto";
		f.path.len = 7;
		f.text.text = full;
		f.text.len = strlen(full);
		b.files = &f;
		b.count = 1;
		b.root_file = 0;
		b.root_message.text = root;
		b.root_message.len = strlen(root);

		g_scratch.used = 0;
		g_scratch.cap = BIG;

		rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
		rr_pb_alloc_t out = {&g_out, arena_alloc};
		rr_pb_perr_t rc = rr_pb_compile(&scratch, &out, &b, &s, &err);

		if (rc != RR_PB_PERR_OK) {
			fprintf(stderr, "compile of version %zu failed with %d\n%s\n", i, (int) rc, texts[i]);
			return rc;
		}

		g_schemas[i] = s;
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t merge_caps(size_t n, size_t scratch_cap, size_t table_cap, rr_pb_vtable_t **t)
{
	g_scratch.used = 0;
	g_scratch.cap = scratch_cap;
	g_table.used = 0;
	g_table.cap = table_cap;

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t table = {&g_table, arena_alloc};

	return rr_pb_vtable_merge(&table, &scratch, g_schemas, n, t, &g_viol);
}

static rr_pb_perr_t merge(const char *const *texts, const char *const *roots, size_t n,
                          rr_pb_vtable_t **t)
{
	*t = NULL;

	if (compile_all(texts, roots, n) != RR_PB_PERR_OK) {
		return RR_PB_PERR_SYNTAX;
	}

	return merge_caps(n, BIG, BIG, t);
}

static int accepts(const char *v1, const char *v2)
{
	const char *texts[2] = {v1, v2};
	rr_pb_vtable_t *t;
	rr_pb_perr_t rc = merge(texts, NULL, 2, &t);

	if (rc != RR_PB_PERR_OK || t == NULL) {
		fprintf(stderr, "accept case failed with %d (violations %zu)\n%s\n--\n%s\n", (int) rc,
		        g_viol.total, v1, v2);
		return 1;
	}

	return 0;
}

static int rejects(const char *v1, const char *v2, rr_pb_viol_code_t code, unsigned number,
                   int in_enum)
{
	const char *texts[2] = {v1, v2};
	rr_pb_vtable_t *t;
	rr_pb_perr_t rc = merge(texts, NULL, 2, &t);

	if (rc != RR_PB_PERR_COMPAT || t != NULL || g_viol.count == 0 || g_viol.items[0].code != code ||
	    g_viol.items[0].number != number || g_viol.items[0].in_enum != in_enum ||
	    g_viol.items[0].slot != 1 || g_viol.items[0].name.len == 0) {
		fprintf(stderr, "reject case failed: rc %d count %zu code %d number %u\n%s\n--\n%s\n",
		        (int) rc, g_viol.count, g_viol.count != 0 ? (int) g_viol.items[0].code : -1,
		        g_viol.count != 0 ? (unsigned) g_viol.items[0].number : 0u, v1, v2);
		return 1;
	}

	return 0;
}

typedef struct {
	uint8_t b[512];
	size_t n;
} buf_t;

static void put_varint(buf_t *x, uint64_t v)
{
	while (v >= 0x80) {
		x->b[x->n++] = (uint8_t) ((v & 0x7F) | 0x80);
		v >>= 7;
	}

	x->b[x->n++] = (uint8_t) v;
}

static void f_varint(buf_t *x, unsigned num, uint64_t v)
{
	put_varint(x, (uint64_t) num << 3);
	put_varint(x, v);
}

static void f_bytes(buf_t *x, unsigned num, const void *p, size_t n)
{
	put_varint(x, ((uint64_t) num << 3) | 2);
	put_varint(x, n);
	memcpy(x->b + x->n, p, n);
	x->n += n;
}

static void f_msg(buf_t *x, unsigned num, const buf_t *sub)
{
	f_bytes(x, num, sub->b, sub->n);
}

static void f_fixed64(buf_t *x, unsigned num)
{
	put_varint(x, ((uint64_t) num << 3) | 1);
	memset(x->b + x->n, 0, 8);
	x->n += 8;
}

/* The expected result of a validation: OK with a version index, or another code. */
static int verdict(const rr_pb_vtable_t *t, const buf_t *x, rr_pb_vcode_t code, unsigned version)
{
	rr_pb_verdict_t v;

	rr_pb_validate(t, x->b, x->n, &v);

	if (v.code != code || (code == RR_PB_V_OK && v.version != version)) {
		fprintf(stderr, "verdict: code %d version %u, wanted %d %u\n", (int) v.code,
		        (unsigned) v.version, (int) code, version);
		return 1;
	}

	return 0;
}

static const rr_pb_vfield_t *vfield(const rr_pb_vtable_t *t, unsigned msg, unsigned number)
{
	const rr_pb_vmsg_t *m = &t->msgs[msg];

	for (uint16_t i = 0; i < m->field_count; i++) {
		if (m->fields[i].number == number) {
			return &m->fields[i];
		}
	}

	return NULL;
}

static const char *const evo1 =
    HEAD "message R {\n"
         "  int32 a = 1; string s = 2; Item it = 3; repeated int32 r = 4;\n"
         "  oneof p { int32 x = 5; string y = 6; }\n"
         "  map<string, int32> m = 7; Color c = 8; optional int32 o = 9;\n"
         "  reserved 20 to 30;\n"
         "}\n"
         "message Item { bytes sku = 1; }\n"
         "enum Color { C0 = 0; RED = 1; }\n";

static const char *const evo2 =
    HEAD "message R {\n"
         "  int32 a = 1; string s2 = 2; Item2 it = 3; repeated int32 r = 4;\n"
         "  oneof q { int32 x = 5; string y = 6; bool z = 10; }\n"
         "  map<string, int32> m = 7; Color c = 8; int32 o = 9; int64 n = 11;\n"
         "  reserved 20 to 30;\n"
         "}\n"
         "message Item2 { bytes sku = 1; double price = 2; }\n"
         "enum Color { C0 = 0; RED = 1; GREEN = 2; }\n";

static const char *const evo3 =
    HEAD "message R {\n"
         "  reserved 1;\n"
         "  string s2 = 2; Item2 it = 3; repeated int32 r = 4;\n"
         "  oneof q { int32 x = 5; string y = 6; bool z = 10; }\n"
         "  map<string, int32> m = 7; Color c = 8; int32 o = 9; int64 n = 11;\n"
         "}\n"
         "message Item2 { reserved 2; bytes sku = 1; }\n"
         "enum Color { reserved 1; C0 = 0; GREEN = 2; }\n";

static int test_evolution(void)
{
	const char *texts[3] = {evo1, evo2, evo3};
	rr_pb_vtable_t *t;

	CHECK(merge(texts, NULL, 3, &t) == RR_PB_PERR_OK && t != NULL);
	CHECK(t->live == 7 && t->root == 0 && g_viol.total == 0);

	CHECK(vfield(t, 0, 1)->mask == 3 && vfield(t, 0, 2)->mask == 7);
	CHECK(vfield(t, 0, 4)->mask == 7 && vfield(t, 0, 10)->mask == 6);
	CHECK(vfield(t, 0, 11)->mask == 6 && vfield(t, 0, 9)->mask == 7);
	CHECK(vfield(t, 0, 5)->oneof == vfield(t, 0, 10)->oneof);
	CHECK(vfield(t, 0, 5)->oneof == vfield(t, 0, 6)->oneof && vfield(t, 0, 1)->oneof == 255);

	unsigned item = vfield(t, 0, 3)->index;
	unsigned color = vfield(t, 0, 8)->index;

	CHECK(vfield(t, item, 1)->mask == 7 && vfield(t, item, 2)->mask == 2);
	CHECK(t->enums[color].count == 3);
	CHECK(t->enums[color].numbers[0] == 0 && t->enums[color].masks[0] == 7);
	CHECK(t->enums[color].numbers[1] == 1 && t->enums[color].masks[1] == 3);
	CHECK(t->enums[color].numbers[2] == 2 && t->enums[color].masks[2] == 6);

	buf_t x = {{0}, 0};

	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	x.n = 0;
	f_varint(&x, 1, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	x.n = 0;
	f_varint(&x, 11, 5);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	f_varint(&x, 1, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	x.n = 0;
	f_varint(&x, 8, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	x.n = 0;
	f_varint(&x, 8, 2);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	x.n = 0;
	f_varint(&x, 8, 0);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	x.n = 0;
	f_varint(&x, 8, 3);
	CHECK(verdict(t, &x, RR_PB_V_UNKNOWN_ENUM, 0) == 0);

	buf_t sub = {{0}, 0};

	f_fixed64(&sub, 2);
	x.n = 0;
	f_msg(&x, 3, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	sub.n = 0;
	f_bytes(&sub, 1, "k", 1);
	x.n = 0;
	f_msg(&x, 3, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	buf_t entry = {{0}, 0};

	f_bytes(&entry, 1, "k", 1);
	f_varint(&entry, 2, 1);
	x.n = 0;
	f_msg(&x, 7, &entry);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	x.n = 0;
	f_varint(&x, 10, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	f_varint(&x, 5, 1);
	CHECK(verdict(t, &x, RR_PB_V_ONEOF, 0) == 0);

	x.n = 0;
	f_varint(&x, 5, 1);
	f_bytes(&x, 6, "a", 1);
	CHECK(verdict(t, &x, RR_PB_V_ONEOF, 0) == 0);

	x.n = 0;
	f_varint(&x, 9, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 2) == 0);

	x.n = 0;
	f_varint(&x, 25, 1);
	CHECK(verdict(t, &x, RR_PB_V_UNKNOWN_FIELD, 0) == 0);
	return 0;
}

static int test_accepts(void)
{
	CHECK(accepts("message R { int32 a = 1; }", "message R { int32 a = 1; }") == 0);
	CHECK(accepts("message R { int32 a = 1; }", "message R { optional int32 a = 1; }") == 0);
	CHECK(accepts("message R { optional int32 a = 1; }", "message R { int32 a = 1; }") == 0);
	CHECK(accepts("message R { int32 a = 1; int32 b = 2; }",
	              "message R { reserved 2; int32 a = 1; }") == 0);
	CHECK(accepts("message R { oneof o { int32 a = 1; } }",
	              "message R { oneof o { int32 a = 1; int32 b = 2; } }") == 0);
	CHECK(accepts("message R { oneof o { int32 a = 1; int32 b = 2; } }",
	              "message R { reserved 2; oneof o { int32 a = 1; } }") == 0);
	CHECK(accepts("message R { oneof o { int32 a = 1; } }",
	              "message R { oneof o { int32 a = 1; } oneof p { int32 b = 2; int32 c = 3; } }") ==
	      0);
	CHECK(accepts("enum E { Z = 0; A = 1; } message R { E e = 1; }",
	              "enum F { Z = 0; B = 1; C = 2; } message R { F e = 1; }") == 0);
	CHECK(accepts("enum E { Z = 0; A = 1; } message R { E e = 1; }",
	              "enum E { reserved 1; Z = 0; } message R { E e = 1; }") == 0);
	CHECK(accepts("message R { map<string, M> m = 1; } message M { int32 a = 1; }",
	              "message R { map<string, N> m = 1; } message N { int32 a = 1; int32 b = 2; }") ==
	      0);
	CHECK(accepts("message R { M m = 1; } message M { int32 a = 1; }",
	              "message R { M m = 1; M n = 2; } message M { int32 a = 1; }") == 0);
	CHECK(accepts("message R { int32 a = 1; reserved 5; }", "message R { int32 a = 1; }") == 0);
	return 0;
}

static int test_order_free(void)
{
	CHECK(accepts("message R { U u = 5; } message U { int32 x = 1; }",
	              "message R { F n = 2; F u = 5; } message F { int32 x = 1; }") == 0);
	CHECK(accepts("message R { U u = 5; } message U { int32 x = 1; }",
	              "message R { F u = 5; F n = 9; } message F { int32 x = 1; }") == 0);
	CHECK(
	    accepts(
	        "message R { U u = 5; V v = 6; } message U { int32 x = 1; } message V { int32 y = 1; }",
	        "message R { G n = 1; G u = 5; H v = 6; } message G { int32 x = 1; }"
	        " message H { int32 y = 1; }") == 0);
	return 0;
}

static int test_rejects(void)
{
	CHECK(rejects("message R { int32 a = 1; }", "message R { int64 a = 1; }", RR_PB_VIOL_FIELD_TYPE,
	              1, 0) == 0);
	CHECK(rejects("message R { int32 a = 1; }", "message R { sint32 a = 1; }",
	              RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { int32 a = 1; }", "message R { repeated int32 a = 1; }",
	              RR_PB_VIOL_CARDINALITY, 1, 0) == 0);
	CHECK(rejects("message R { repeated int32 a = 1; }", "message R { int32 a = 1; }",
	              RR_PB_VIOL_CARDINALITY, 1, 0) == 0);
	CHECK(rejects("message R { int32 a = 1; }", "message R { oneof o { int32 a = 1; } }",
	              RR_PB_VIOL_ONEOF, 1, 0) == 0);
	CHECK(rejects("message R { oneof o { int32 a = 1; } }", "message R { int32 a = 1; }",
	              RR_PB_VIOL_ONEOF, 1, 0) == 0);
	CHECK(rejects("message R { oneof o { int32 a = 1; int32 b = 2; } }",
	              "message R { oneof o { int32 a = 1; } oneof p { int32 b = 2; } }",
	              RR_PB_VIOL_ONEOF, 2, 0) == 0);
	CHECK(rejects("message R { oneof o { int32 a = 1; } oneof p { int32 b = 2; } }",
	              "message R { oneof o { int32 a = 1; int32 b = 2; } }", RR_PB_VIOL_ONEOF, 2,
	              0) == 0);
	CHECK(rejects("message R { int32 a = 1; int32 b = 2; }", "message R { int32 a = 1; }",
	              RR_PB_VIOL_REMOVED, 2, 0) == 0);
	CHECK(rejects("message R { int32 a = 1; reserved 5; }",
	              "message R { int32 a = 1; int32 b = 5; }", RR_PB_VIOL_RESERVED, 5, 0) == 0);
	CHECK(rejects("enum E { Z = 0; A = 1; } message R { E e = 1; }",
	              "enum E { Z = 0; } message R { E e = 1; }", RR_PB_VIOL_REMOVED, 1, 1) == 0);
	CHECK(rejects("enum E { Z = 0; reserved 3; } message R { E e = 1; }",
	              "enum E { Z = 0; X = 3; } message R { E e = 1; }", RR_PB_VIOL_RESERVED, 3,
	              1) == 0);
	CHECK(rejects("message R { map<string, int32> m = 1; }",
	              "message R { repeated M m = 1; } message M { string key = 1; int32 value = 2; }",
	              RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { repeated M m = 1; } message M { string key = 1; int32 value = 2; }",
	              "message R { map<string, int32> m = 1; }", RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { map<string, int32> m = 1; }",
	              "message R { map<int32, int32> m = 1; }", RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { map<string, int32> m = 1; }",
	              "message R { map<string, int64> m = 1; }", RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { M m = 1; } message M { int32 x = 1; }",
	              "message R { E m = 1; } enum E { Z = 0; }", RR_PB_VIOL_FIELD_TYPE, 1, 0) == 0);
	CHECK(rejects("message R { M m = 1; } message M { int32 x = 1; }",
	              "message R { M m = 1; } message M { string x = 1; }", RR_PB_VIOL_FIELD_TYPE, 1,
	              0) == 0);
	return 0;
}

static int test_type_merge(void)
{
	CHECK(rejects("message R { X x = 1; Y y = 2; } message X { int32 a = 1; }"
	              " message Y { int32 b = 1; }",
	              "message R { Z x = 1; Z y = 2; } message Z { int32 a = 1; }",
	              RR_PB_VIOL_TYPE_MERGE, 2, 0) == 0);
	CHECK(rejects("message R { Z x = 1; Z y = 2; } message Z { int32 a = 1; }",
	              "message R { X x = 1; Y y = 2; } message X { int32 a = 1; }"
	              " message Y { int32 a = 1; }",
	              RR_PB_VIOL_TYPE_MERGE, 2, 0) == 0);
	CHECK(rejects("message R { A a = 1; B b = 2; } message A { N n = 1; } message B { N n = 1; }"
	              " message N { int32 v = 1; }",
	              "message R { A a = 1; B b = 2; } message A { N n = 1; } message B { M n = 1; }"
	              " message N { int32 v = 1; } message M { int32 v = 1; }",
	              RR_PB_VIOL_TYPE_MERGE, 1, 0) == 0);
	return 0;
}

/* Append fields from to to: plain int32 fields, or each in a oneof of its own. */
static void text_fields(char *out, size_t cap, int from, int to, int in_oneof)
{
	size_t n = strlen(out);

	for (int i = from; i <= to; i++) {
		if (in_oneof) {
			n += (size_t) snprintf(out + n, cap - n, "oneof g%d { int32 f%d = %d; } ", i, i, i);
		} else {
			n += (size_t) snprintf(out + n, cap - n, "int32 f%d = %d; ", i, i);
		}
	}
}

static int test_limits(void)
{
	static char v1[8192];
	static char v2[8192];
	const char *texts[2] = {v1, v2};
	rr_pb_vtable_t *t;

	snprintf(v1, sizeof(v1), "%s", HEAD "message R { ");
	text_fields(v1, sizeof(v1), 1, 100, 0);
	strcat(v1, "}");
	snprintf(v2, sizeof(v2), "%s", HEAD "message R { reserved 1 to 100; ");
	text_fields(v2, sizeof(v2), 101, 200, 0);
	strcat(v2, "}");
	CHECK(merge(texts, NULL, 2, &t) == RR_PB_PERR_COMPAT && t == NULL);
	CHECK(g_viol.count >= 1 && g_viol.items[0].code == RR_PB_VIOL_LIMIT);

	snprintf(v1, sizeof(v1), "%s", HEAD "message R { ");
	text_fields(v1, sizeof(v1), 1, 16, 1);
	strcat(v1, "}");
	snprintf(v2, sizeof(v2), "%s", HEAD "message R { reserved 16; ");
	text_fields(v2, sizeof(v2), 1, 15, 1);
	strcat(v2, "oneof g17 { int32 f17 = 17; } }");
	CHECK(merge(texts, NULL, 2, &t) == RR_PB_PERR_COMPAT && t == NULL);
	CHECK(g_viol.count == 1 && g_viol.items[0].code == RR_PB_VIOL_LIMIT);
	CHECK(g_viol.items[0].number == 17);

	const char *same = "message R { int32 a = 1; }";
	const char *many[RR_PB_MAX_VERSIONS + 1];

	for (size_t i = 0; i < RR_PB_MAX_VERSIONS + 1; i++) {
		many[i] = same;
	}

	CHECK(merge(many, NULL, RR_PB_MAX_VERSIONS, &t) == RR_PB_PERR_OK && t->live == 0xFFFF);
	CHECK(vfield(t, 0, 1)->mask == 0xFFFF);

	buf_t x = {{0}, 0};

	f_varint(&x, 1, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 15) == 0);

	CHECK(compile_all(many, NULL, RR_PB_MAX_VERSIONS + 1) == RR_PB_PERR_OK);
	CHECK(merge_caps(RR_PB_MAX_VERSIONS + 1, BIG, BIG, &t) == RR_PB_PERR_LIMIT && t == NULL);
	CHECK(g_viol.total == 0);
	CHECK(merge_caps(0, BIG, BIG, &t) == RR_PB_PERR_SCHEMA && t == NULL);
	return 0;
}

static int test_violation_list(void)
{
	const char *texts[2] = {"message R { int32 a = 1; int32 b = 2; }",
	                        "message R { int64 a = 1; int64 b = 2; }"};
	rr_pb_vtable_t *t;
	rr_pb_viol_t one[1];
	rr_pb_viol_list_t small = {one, 1, 0, 0};

	CHECK(compile_all(texts, NULL, 2) == RR_PB_PERR_OK);

	g_scratch.used = 0;
	g_scratch.cap = BIG;
	g_table.used = 0;
	g_table.cap = BIG;

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t table = {&g_table, arena_alloc};

	CHECK(rr_pb_vtable_merge(&table, &scratch, g_schemas, 2, &t, &small) == RR_PB_PERR_COMPAT);
	CHECK(t == NULL && small.count == 1 && small.total == 2 && one[0].number == 1);
	CHECK(one[0].old_kind == RR_PB_T_INT32 && one[0].new_kind == RR_PB_T_INT64);

	g_table.used = 0;
	CHECK(rr_pb_vtable_merge(&table, &scratch, g_schemas, 2, &t, NULL) == RR_PB_PERR_COMPAT);
	CHECK(t == NULL);
	return 0;
}

static int test_nested(void)
{
	const char *grow[2] = {"message R { In i = 1; } message In { int32 a = 1; }",
	                       "message R { In i = 1; } message In { int32 a = 1; int32 b = 2; }"};
	const char *swap[2] = {"message R { In i = 1; } message In { int32 a = 1; }",
	                       "message R { In i = 1; } message In { reserved 1; int32 b = 2; }"};
	rr_pb_vtable_t *t;
	buf_t x = {{0}, 0};
	buf_t sub = {{0}, 0};

	CHECK(merge(grow, NULL, 2, &t) == RR_PB_PERR_OK);
	f_varint(&sub, 1, 1);
	f_msg(&x, 1, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	sub.n = 0;
	x.n = 0;
	f_varint(&sub, 2, 1);
	f_msg(&x, 1, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	CHECK(merge(swap, NULL, 2, &t) == RR_PB_PERR_OK);

	sub.n = 0;
	x.n = 0;
	f_varint(&sub, 1, 1);
	f_msg(&x, 1, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 0) == 0);

	sub.n = 0;
	x.n = 0;
	f_varint(&sub, 2, 1);
	f_msg(&x, 1, &sub);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	f_varint(&sub, 1, 1);
	x.n = 0;
	f_msg(&x, 1, &sub);
	CHECK(verdict(t, &x, RR_PB_V_NO_VERSION, 0) == 0);
	return 0;
}

static int test_recursion_and_root(void)
{
	const char *rec[2] = {"message R { R next = 1; int32 a = 2; }",
	                      "message R { R next = 1; int32 a = 2; int32 b = 3; }"};
	const char *ren[2] = {"message R { int32 a = 1; }", "message Q { int32 a = 1; int32 b = 2; }"};
	const char *roots[2] = {"R", "Q"};
	rr_pb_vtable_t *t;
	buf_t x = {{0}, 0};
	buf_t in = {{0}, 0};
	buf_t mid = {{0}, 0};

	CHECK(merge(rec, NULL, 2, &t) == RR_PB_PERR_OK && t->msg_count == 1);
	f_varint(&in, 3, 1);
	f_msg(&mid, 1, &in);
	f_msg(&x, 1, &mid);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);

	CHECK(merge(ren, roots, 2, &t) == RR_PB_PERR_OK && t->msg_count == 1);
	x.n = 0;
	f_varint(&x, 1, 1);
	CHECK(verdict(t, &x, RR_PB_V_OK, 1) == 0);
	return 0;
}

static int test_one_is_build(void)
{
	const char *texts[1] = {evo1};
	rr_pb_vtable_t *a;
	rr_pb_vtable_t *b;

	CHECK(merge(texts, NULL, 1, &a) == RR_PB_PERR_OK);

	g_table.used = 0;
	g_scratch.used = 0;

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t table = {&g_table, arena_alloc};

	CHECK(rr_pb_vtable_build(&table, &scratch, g_schemas[0], &b) == RR_PB_PERR_OK);
	CHECK(a->live == 1 && b->live == 1 && a->msg_count == b->msg_count);
	CHECK(a->enum_count == b->enum_count && a->msgs[0].field_count == b->msgs[0].field_count);
	return 0;
}

static int test_nomem(void)
{
	const char *texts[3] = {evo1, evo2, evo3};
	rr_pb_vtable_t *t;
	size_t table_need = 0;
	size_t scratch_need = 0;

	CHECK(compile_all(texts, NULL, 3) == RR_PB_PERR_OK);

	for (size_t cap = 0; cap < 65536; cap += 64) {
		rr_pb_perr_t rc = merge_caps(3, BIG, cap, &t);

		if (rc == RR_PB_PERR_OK) {
			table_need = cap;
			CHECK(t != NULL);
			break;
		}

		CHECK(rc == RR_PB_PERR_NOMEM && t == NULL);
	}

	for (size_t cap = 0; cap < 262144; cap += 256) {
		rr_pb_perr_t rc = merge_caps(3, cap, BIG, &t);

		if (rc == RR_PB_PERR_OK) {
			scratch_need = cap;
			CHECK(t != NULL);
			break;
		}

		CHECK(rc == RR_PB_PERR_NOMEM && t == NULL);
	}

	CHECK(table_need != 0 && scratch_need != 0);
	return 0;
}

int main(void)
{
	return test_evolution() || test_accepts() || test_order_free() || test_rejects() ||
	       test_type_merge() || test_limits() || test_violation_list() || test_nested() ||
	       test_recursion_and_root() || test_one_is_build() || test_nomem();
}
