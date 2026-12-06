/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_compile.h"
#include "rr_protobuf_limits.h"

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

#define ARENA_BYTES (16u * 1024 * 1024)

static arena_t g_scratch;
static arena_t g_out;

static rr_pb_perr_t run_caps(size_t scratch_cap, size_t out_cap, const char *const *paths,
                             const char *const *texts, size_t n, size_t root_file, const char *root,
                             rr_pb_schema_t **s, rr_pb_error_t *err)
{
	rr_pb_source_t files[RR_PB_MAX_BUNDLE_FILES + 2];
	rr_pb_bundle_t b;

	for (size_t i = 0; i < n; i++) {
		files[i].path.text = paths[i];
		files[i].path.len = strlen(paths[i]);
		files[i].text.text = texts[i];
		files[i].text.len = strlen(texts[i]);
	}

	b.files = files;
	b.count = n;
	b.root_file = root_file;
	b.root_message.text = root;
	b.root_message.len = strlen(root);

	g_scratch.used = 0;
	g_scratch.cap = scratch_cap;
	g_out.used = 0;
	g_out.cap = out_cap;

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t out = {&g_out, arena_alloc};

	return rr_pb_compile(&scratch, &out, &b, s, err);
}

static rr_pb_perr_t run(const char *const *paths, const char *const *texts, size_t n,
                        size_t root_file, const char *root, rr_pb_schema_t **s, rr_pb_error_t *err)
{
	return run_caps(ARENA_BYTES, ARENA_BYTES, paths, texts, n, root_file, root, s, err);
}

static rr_pb_perr_t run1(const char *text, const char *root, rr_pb_schema_t **s, rr_pb_error_t *err)
{
	const char *paths[1] = {"a.proto"};
	const char *texts[1] = {text};

	return run(paths, texts, 1, 0, root, s, err);
}

static rr_pb_perr_t code1(const char *text, const char *root)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	return run1(text, root, &s, &err);
}

static int is(rr_pb_str_t s, const char *text)
{
	return s.len == strlen(text) && memcmp(s.text, text, s.len) == 0;
}

#define HEAD "syntax = \"proto3\";\n"

static const char *sample = HEAD "package shop.v1;\n"
                                 "import \"google/protobuf/timestamp.proto\";\n"
                                 "message Order {\n"
                                 "  string id = 1;\n"
                                 "  repeated Item items = 3;\n"
                                 "  optional Status status = 4;\n"
                                 "  map<string, int64> counts = 8;\n"
                                 "  map<int32, Item> by_id = 9;\n"
                                 "  oneof pay { string card = 10; int32 voucher = 11; }\n"
                                 "  google.protobuf.Timestamp at = 12;\n"
                                 "  message Inner { Order parent = 1; }\n"
                                 "  Inner inner = 13;\n"
                                 "  reserved 20 to 30;\n"
                                 "}\n"
                                 "message Item { bytes sku = 1; double price = 2; }\n"
                                 "enum Status { UNKNOWN = 0; OK = 2; DONE = 1; }\n"
                                 "message Unused { int32 x = 1; }\n";

static int test_sample(void)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	CHECK(run1(sample, "shop.v1.Order", &s, &err) == RR_PB_PERR_OK && s != NULL);
	CHECK(s->msg_count == 4 && s->enum_count == 1 && s->root == 0);
	CHECK(is(s->msgs[0].name, "shop.v1.Order") && is(s->msgs[1].name, "shop.v1.Item"));
	CHECK(is(s->msgs[2].name, "google.protobuf.Timestamp"));
	CHECK(is(s->msgs[3].name, "shop.v1.Order.Inner"));
	CHECK(is(s->enums[0].name, "shop.v1.Status") && s->enums[0].count == 3);
	CHECK(s->enums[0].numbers[0] == 0 && s->enums[0].numbers[1] == 1 &&
	      s->enums[0].numbers[2] == 2);
	CHECK(s->depth == 2);

	const rr_pb_cmsg_t *m = &s->msgs[0];

	CHECK(m->field_count == 9 && m->oneof_count == 1 && m->max_number == 13);

	static const uint16_t numbers[9] = {1, 3, 4, 8, 9, 10, 11, 12, 13};

	for (int i = 0; i < 9; i++) {
		CHECK(m->fields[i].number == numbers[i]);
	}

	CHECK(is(m->fields[0].name, "id") && m->fields[0].kind == RR_PB_T_STRING);
	CHECK(m->fields[1].kind == RR_PB_K_MESSAGE && m->fields[1].index == 1);
	CHECK(m->fields[1].flags == RR_PB_FIELD_REPEATED);
	CHECK(m->fields[2].kind == RR_PB_K_ENUM && m->fields[2].index == 0);
	CHECK(m->fields[2].flags == RR_PB_FIELD_OPTIONAL);
	CHECK(m->fields[3].kind == RR_PB_K_MAP && m->fields[3].key_kind == RR_PB_T_STRING);
	CHECK(m->fields[3].value_kind == RR_PB_T_INT64);
	CHECK(m->fields[4].kind == RR_PB_K_MAP && m->fields[4].key_kind == RR_PB_T_INT32);
	CHECK(m->fields[4].value_kind == RR_PB_K_MESSAGE && m->fields[4].index == 1);
	CHECK(m->fields[5].oneof == 0 && m->fields[5].flags == RR_PB_FIELD_ONEOF);
	CHECK(m->fields[6].oneof == 0 && m->fields[0].oneof == RR_PB_NO_ONEOF);
	CHECK(m->fields[7].kind == RR_PB_K_MESSAGE && m->fields[7].index == 2);
	CHECK(m->fields[8].kind == RR_PB_K_MESSAGE && m->fields[8].index == 3);
	CHECK(s->msgs[2].field_count == 2 && s->msgs[2].fields[0].kind == RR_PB_T_INT64);
	CHECK(s->msgs[3].fields[0].kind == RR_PB_K_MESSAGE && s->msgs[3].fields[0].index == 0);
	CHECK(m->reserved_count == 1 && m->reserved[0].lo == 20 && m->reserved[0].hi == 30);
	CHECK(s->msgs[1].reserved_count == 0 && s->msgs[1].reserved == NULL);
	CHECK(s->enums[0].reserved_count == 0 && s->enums[0].reserved == NULL);
	return 0;
}

static int test_reserved(void)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	CHECK(run1(HEAD "message R { int32 a = 1; reserved 5, 7 to 9, 100 to max; reserved \"x\"; }",
	           "R", &s, &err) == RR_PB_PERR_OK);
	CHECK(s->msgs[0].reserved_count == 3);
	CHECK(s->msgs[0].reserved[0].lo == 5 && s->msgs[0].reserved[0].hi == 5);
	CHECK(s->msgs[0].reserved[1].lo == 7 && s->msgs[0].reserved[1].hi == 9);
	CHECK(s->msgs[0].reserved[2].lo == 100 && s->msgs[0].reserved[2].hi == 2047);

	CHECK(run1(HEAD "message R { E e = 1; }\n"
	                "enum E { Z = 0; reserved 3 to 4, 9; reserved 20 to max; }",
	           "R", &s, &err) == RR_PB_PERR_OK);
	CHECK(s->enum_count == 1 && s->enums[0].reserved_count == 3);
	CHECK(s->enums[0].reserved[0].lo == 3 && s->enums[0].reserved[0].hi == 4);
	CHECK(s->enums[0].reserved[1].lo == 9 && s->enums[0].reserved[1].hi == 9);
	CHECK(s->enums[0].reserved[2].lo == 20 && s->enums[0].reserved[2].hi == 65535);
	return 0;
}

static int test_independent_of_source(void)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;
	char *copy = malloc(strlen(sample) + 1);

	CHECK(copy != NULL);
	strcpy(copy, sample);

	const char *paths[1] = {"a.proto"};
	const char *texts[1] = {copy};

	CHECK(run(paths, texts, 1, 0, "shop.v1.Order", &s, &err) == RR_PB_PERR_OK);
	memset(copy, 'x', strlen(copy));
	memset(g_scratch.mem, 0xAA, g_scratch.used);
	CHECK(is(s->msgs[0].name, "shop.v1.Order") && is(s->msgs[0].fields[0].name, "id"));
	CHECK(is(s->msgs[3].name, "shop.v1.Order.Inner") && is(s->enums[0].name, "shop.v1.Status"));
	free(copy);
	return 0;
}

static int errs(const char *const *paths, const char *const *texts, size_t n, const char *root,
                rr_pb_perr_t code, size_t file, const char *text_part)
{
	rr_pb_schema_t *s = (rr_pb_schema_t *) 1;
	rr_pb_error_t err;

	CHECK(run(paths, texts, n, 0, root, &s, &err) == code);
	CHECK(s == NULL && err.code == code && err.file == file);
	CHECK(text_part == NULL || strstr(err.text, text_part) != NULL);
	return 0;
}

static int err1(const char *text, const char *root, rr_pb_perr_t code, const char *text_part,
                const char *subject)
{
	rr_pb_schema_t *s = (rr_pb_schema_t *) 1;
	rr_pb_error_t err;

	CHECK(run1(text, root, &s, &err) == code);
	CHECK(s == NULL && err.code == code);
	CHECK(text_part == NULL || strstr(err.text, text_part) != NULL);
	CHECK(subject == NULL || is(err.subject, subject));
	return 0;
}

static int test_imports(void)
{
	const char *paths[3] = {"main.proto", "mid.proto", "base.proto"};
	const char *base = HEAD "package base; message B { int32 x = 1; }";
	const char *mid_pub =
	    HEAD "package mid; import public \"base.proto\"; message M { base.B b = 1; }";
	const char *mid_priv = HEAD "package mid; import \"base.proto\"; message M { base.B b = 1; }";
	const char *main_uses_b =
	    HEAD "package main; import \"mid.proto\"; message R { mid.M m = 1; base.B b = 2; }";
	const char *main_ok = HEAD "package main; import \"mid.proto\"; message R { mid.M m = 1; }";
	const char *texts[3];
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	texts[0] = main_uses_b;
	texts[1] = mid_pub;
	texts[2] = base;
	CHECK(run(paths, texts, 3, 0, "main.R", &s, &err) == RR_PB_PERR_OK);
	CHECK(s->msg_count == 3 && is(s->msgs[0].name, "main.R"));

	texts[1] = mid_priv;
	CHECK(errs(paths, texts, 3, "main.R", RR_PB_PERR_IMPORT, 0, "not imported") == 0);

	texts[0] = main_ok;
	CHECK(run(paths, texts, 3, 0, "main.R", &s, &err) == RR_PB_PERR_OK && s->msg_count == 3);

	texts[0] = HEAD "message R { int32 x = 1; } import \"nope.proto\";";
	CHECK(errs(paths, texts, 3, "R", RR_PB_PERR_IMPORT, 0, "not in the bundle") == 0);

	texts[0] = HEAD "import \"main.proto\"; message R { int32 x = 1; }";
	CHECK(errs(paths, texts, 3, "R", RR_PB_PERR_IMPORT, 0, "cycle") == 0);

	texts[0] = HEAD "import \"mid.proto\"; message R { int32 x = 1; }";
	texts[1] = HEAD "import \"base.proto\"; message M { int32 x = 1; }";
	texts[2] = HEAD "import \"mid.proto\"; message B { int32 x = 1; }";
	CHECK(errs(paths, texts, 3, "R", RR_PB_PERR_IMPORT, 1, "cycle") == 0);

	texts[0] = HEAD "message R { int32 x = 1; }";
	texts[1] = HEAD "message M { int32 x = 1; }";
	texts[2] = HEAD "message B { int32 x = 1; }";
	CHECK(errs(paths, texts, 3, "M", RR_PB_PERR_SCHEMA, 0, "root file") == 0);
	CHECK(errs(paths, texts, 3, "Nope", RR_PB_PERR_SCHEMA, 0, "root file") == 0);
	CHECK(errs(paths, texts, 3, "", RR_PB_PERR_SCHEMA, 0, "root file") == 0);
	return 0;
}

static int test_wellknown(void)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	CHECK(run1(HEAD "import \"google/protobuf/duration.proto\";\n"
	                "import \"google/protobuf/empty.proto\";\n"
	                "import \"google/protobuf/any.proto\";\n"
	                "message R { google.protobuf.Duration d = 1; google.protobuf.Empty e = 2;\n"
	                "  google.protobuf.Any a = 3; }",
	           "R", &s, &err) == RR_PB_PERR_OK);
	CHECK(s->msg_count == 4 && is(s->msgs[1].name, "google.protobuf.Duration"));
	CHECK(is(s->msgs[2].name, "google.protobuf.Empty") && s->msgs[2].field_count == 0);
	CHECK(is(s->msgs[3].name, "google.protobuf.Any") && s->msgs[3].field_count == 2);

	CHECK(err1(HEAD "message R { google.protobuf.Timestamp t = 1; }", "R", RR_PB_PERR_UNRESOLVED,
	           "no type", "google.protobuf.Timestamp") == 0);
	CHECK(err1(HEAD "import \"google/protobuf/struct.proto\"; message R { int32 x = 1; }", "R",
	           RR_PB_PERR_IMPORT, "not in the bundle", "google/protobuf/struct.proto") == 0);

	CHECK(err1(HEAD "package google.protobuf; message Timestamp {}\n"
	                "import \"google/protobuf/timestamp.proto\";",
	           "google.protobuf.Timestamp", RR_PB_PERR_DUPLICATE, "same full name",
	           "Timestamp") == 0);
	return 0;
}

static int test_scopes(void)
{
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	/* The nearest scope wins: Inner.T is used inside Outer, not the T at the top. */
	CHECK(run1(HEAD "package p; message T { int32 a = 1; }\n"
	                "message Outer { message T { int64 b = 1; } T t = 1; }",
	           "p.Outer", &s, &err) == RR_PB_PERR_OK);
	CHECK(is(s->msgs[1].name, "p.Outer.T"));

	CHECK(run1(HEAD "package p; message T { int32 a = 1; }\n"
	                "message Outer { message T { int64 b = 1; } .p.T t = 1; }",
	           "p.Outer", &s, &err) == RR_PB_PERR_OK);
	CHECK(is(s->msgs[1].name, "p.T"));

	CHECK(run1(HEAD "package p; message Outer { message A { message B { int32 x = 1; } }\n"
	                "A.B ab = 1; p.Outer.A a = 2; }",
	           "p.Outer", &s, &err) == RR_PB_PERR_OK);
	CHECK(s->msg_count == 3);

	/* A name that starts like a package of another file resolves in that package. */
	const char *paths[2] = {"a.proto", "b.proto"};
	const char *texts[2] = {
	    HEAD "package a.b; import \"b.proto\"; message R { c.T t = 1; }",
	    HEAD "package a.c; message T { int32 x = 1; }",
	};

	CHECK(run(paths, texts, 2, 0, "a.b.R", &s, &err) == RR_PB_PERR_OK);
	CHECK(is(s->msgs[1].name, "a.c.T"));

	CHECK(err1(HEAD "package p; message R { Nope n = 1; }", "p.R", RR_PB_PERR_UNRESOLVED, "no type",
	           "Nope") == 0);
	CHECK(err1(HEAD "package p; message R { p.Nope n = 1; }", "p.R", RR_PB_PERR_UNRESOLVED, NULL,
	           "p.Nope") == 0);
	CHECK(err1(HEAD "package p; message R { .Nope n = 1; }", "p.R", RR_PB_PERR_UNRESOLVED, NULL,
	           ".Nope") == 0);
	/* A bad name in a message that the root does not reach is still an error. */
	CHECK(err1(HEAD "message R { int32 x = 1; } message U { Nope n = 1; }", "R",
	           RR_PB_PERR_UNRESOLVED, NULL, "Nope") == 0);
	CHECK(err1(HEAD "message R { int32 x = 1; } message R { int32 y = 1; }", "R",
	           RR_PB_PERR_DUPLICATE, "same full name", "R") == 0);
	CHECK(err1(HEAD "message R { int32 x = 1; } enum R { A = 0; }", "R", RR_PB_PERR_DUPLICATE,
	           "same full name", "R") == 0);
	return 0;
}

static int test_rules(void)
{
	CHECK(err1(HEAD "message R { int32 a = 1; int32 a = 2; }", "R", RR_PB_PERR_DUPLICATE,
	           "same name", "a") == 0);
	CHECK(err1(HEAD "message R { int32 a = 1; int32 b = 1; }", "R", RR_PB_PERR_DUPLICATE,
	           "same number", "b") == 0);
	CHECK(err1(HEAD "message R { reserved 5 to 9; int32 a = 7; }", "R", RR_PB_PERR_DUPLICATE,
	           "number is reserved", "a") == 0);
	CHECK(err1(HEAD "message R { reserved \"a\"; int32 a = 7; }", "R", RR_PB_PERR_DUPLICATE,
	           "name is reserved", "a") == 0);
	CHECK(code1(HEAD "message R { reserved 5 to 9; int32 a = 4; int32 b = 10; }", "R") ==
	      RR_PB_PERR_OK);

	CHECK(err1(HEAD "enum E { A = 1; } message R { E e = 1; }", "R", RR_PB_PERR_SCHEMA, "must be 0",
	           "A") == 0);
	CHECK(err1(HEAD "enum E { } message R { E e = 1; }", "R", RR_PB_PERR_SCHEMA, "at least one",
	           "E") == 0);
	CHECK(err1(HEAD "enum E { A = 0; B = 0; } message R { int32 x = 1; }", "R",
	           RR_PB_PERR_DUPLICATE, "same number", "B") == 0);
	CHECK(err1(HEAD "enum E { A = 0; A = 1; } message R { int32 x = 1; }", "R",
	           RR_PB_PERR_DUPLICATE, "same name", "A") == 0);
	CHECK(err1(HEAD "enum E { A = 0; reserved 1; B = 1; } message R { int32 x = 1; }", "R",
	           RR_PB_PERR_DUPLICATE, "reserved", "B") == 0);
	CHECK(err1(HEAD "enum E { A = 0; reserved \"B\"; B = 1; } message R { int32 x = 1; }", "R",
	           RR_PB_PERR_DUPLICATE, "reserved", "B") == 0);

	CHECK(err1(HEAD "message R { int32 x = 1 ", "R", RR_PB_PERR_SYNTAX, NULL, NULL) == 0);
	return 0;
}

static int test_bundle_limits(void)
{
	const char *paths[RR_PB_MAX_BUNDLE_FILES + 2];
	const char *texts[RR_PB_MAX_BUNDLE_FILES + 2];
	char names[RR_PB_MAX_BUNDLE_FILES + 2][16];
	char bodies[RR_PB_MAX_BUNDLE_FILES + 2][64];
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	for (size_t i = 0; i < RR_PB_MAX_BUNDLE_FILES + 2; i++) {
		(void) sprintf(names[i], "f%zu.proto", i);
		paths[i] = names[i];
		(void) sprintf(bodies[i], HEAD "message R%zu { int32 x = 1; }", i);
		texts[i] = bodies[i];
	}

	CHECK(run(paths, texts, RR_PB_MAX_BUNDLE_FILES, 0, "R0", &s, &err) == RR_PB_PERR_OK);
	CHECK(errs(paths, texts, RR_PB_MAX_BUNDLE_FILES + 1, "R0", RR_PB_PERR_LIMIT, 0, "1 to 32") ==
	      0);
	CHECK(errs(paths, texts, 0, "R0", RR_PB_PERR_LIMIT, 0, "1 to 32") == 0);

	paths[1] = paths[0];
	CHECK(errs(paths, texts, 2, "R0", RR_PB_PERR_DUPLICATE, 1, "same path") == 0);
	paths[1] = "";
	CHECK(errs(paths, texts, 2, "R0", RR_PB_PERR_SCHEMA, 1, "path") == 0);

	rr_pb_source_t big[2];
	rr_pb_bundle_t b;
	char *text = malloc(RR_PB_MAX_BUNDLE_BYTES + 1);

	CHECK(text != NULL);
	memset(text, ' ', RR_PB_MAX_BUNDLE_BYTES + 1);
	big[0].path.text = "a.proto";
	big[0].path.len = 7;
	big[0].text.text = text;
	big[0].text.len = RR_PB_MAX_BUNDLE_BYTES;
	big[1].path.text = "b.proto";
	big[1].path.len = 7;
	big[1].text.text = "";
	big[1].text.len = 1;
	b.files = big;
	b.count = 2;
	b.root_file = 0;
	b.root_message.text = "R";
	b.root_message.len = 1;

	g_scratch.used = g_out.used = 0;
	g_scratch.cap = g_out.cap = ARENA_BYTES;

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t out = {&g_out, arena_alloc};

	CHECK(rr_pb_compile(&scratch, &out, &b, &s, &err) == RR_PB_PERR_LIMIT && s == NULL);
	CHECK(strstr(err.text, "256 KB") != NULL);
	free(text);
	return 0;
}

static int chain(unsigned levels, int back_edge, rr_pb_perr_t want)
{
	static char src[64 * 1024];
	size_t n = (size_t) sprintf(src, HEAD);

	for (unsigned i = 0; i < levels; i++) {
		if (i + 1 < levels) {
			n += (size_t) sprintf(src + n, "message M%u { M%u next = 1; }\n", i, i + 1);
		} else if (back_edge) {
			n += (size_t) sprintf(src + n, "message M%u { M0 next = 1; }\n", i);
		} else {
			n += (size_t) sprintf(src + n, "message M%u { int32 leaf = 1; }\n", i);
		}
	}

	CHECK(code1(src, "M0") == want);
	return 0;
}

static int test_depth_and_counts(void)
{
	CHECK(chain(RR_PB_MAX_NEST, 0, RR_PB_PERR_OK) == 0);
	CHECK(chain(RR_PB_MAX_NEST + 1, 0, RR_PB_PERR_SCHEMA) == 0);
	CHECK(chain(RR_PB_MAX_NEST + 1, 1, RR_PB_PERR_OK) == 0);
	CHECK(chain(200, 1, RR_PB_PERR_OK) == 0);

	rr_pb_schema_t *s;
	rr_pb_error_t err;
	static char src[256 * 1024];
	size_t n;

	CHECK(chain(1, 0, RR_PB_PERR_OK) == 0);

	/* Self-recursion is one level. */
	CHECK(run1(HEAD "message R { R r = 1; }", "R", &s, &err) == RR_PB_PERR_OK && s->depth == 1);

	for (unsigned total = RR_PB_MAX_MESSAGES; total <= RR_PB_MAX_MESSAGES + 1; total++) {
		unsigned links = total - 129;

		n = (size_t) sprintf(src, HEAD "message R {");

		for (unsigned i = 0; i < 128; i++) {
			n += (size_t) sprintf(src + n, " A%u a%u = %u;", i, i, i + 1);
		}

		n += (size_t) sprintf(src + n, " }\n");

		for (unsigned i = 0; i < 128; i++) {
			if (i < links) {
				n += (size_t) sprintf(src + n, "message A%u { B%u b = 1; }\n", i, i);
			} else {
				n += (size_t) sprintf(src + n, "message A%u { int32 b = 1; }\n", i);
			}

			n += (size_t) sprintf(src + n, "message B%u { int32 x = 1; }\n", i);
		}

		CHECK(code1(src, "R") == (total == RR_PB_MAX_MESSAGES ? RR_PB_PERR_OK : RR_PB_PERR_LIMIT));
	}

	for (unsigned total = RR_PB_MAX_ENUMS; total <= RR_PB_MAX_ENUMS + 1; total++) {
		n = (size_t) sprintf(src, HEAD "message R {");

		for (unsigned i = 0; i < 127; i++) {
			n += (size_t) sprintf(src + n, " E%u e%u = %u;", i, i, i + 1);
		}

		n += (size_t) sprintf(src + n, " S s = 200; }\nmessage S {");

		for (unsigned i = 127; i < total; i++) {
			n += (size_t) sprintf(src + n, " E%u e%u = %u;", i, i, i - 126);
		}

		n += (size_t) sprintf(src + n, " }\n");

		for (unsigned i = 0; i < total; i++) {
			n += (size_t) sprintf(src + n, "enum E%u { Z%u = 0; }\n", i, i);
		}

		CHECK(code1(src, "R") == (total == RR_PB_MAX_ENUMS ? RR_PB_PERR_OK : RR_PB_PERR_LIMIT));
	}

	return 0;
}

static int test_names(void)
{
	char src[2048];
	char pkg[512];
	size_t n = 0;

	for (unsigned parts = RR_PB_MAX_NAME_PARTS - 1; parts <= RR_PB_MAX_NAME_PARTS; parts++) {
		n = 0;

		for (unsigned i = 0; i < parts; i++) {
			n += (size_t) sprintf(pkg + n, "%sp%u", i == 0 ? "" : ".", i);
		}

		(void) sprintf(src, HEAD "package %s; message R { int32 x = 1; }", pkg);

		char root[600];

		(void) sprintf(root, "%s.R", pkg);
		CHECK(code1(src, root) ==
		      (parts == RR_PB_MAX_NAME_PARTS - 1 ? RR_PB_PERR_OK : RR_PB_PERR_LIMIT));
	}

	memset(pkg, 'a', 255);
	pkg[255] = '\0';
	(void) sprintf(src, HEAD "message %s { int32 x = 1; }", pkg);
	CHECK(code1(src, pkg) == RR_PB_PERR_OK);
	(void) sprintf(src, HEAD "message %sa { int32 x = 1; }", pkg);
	CHECK(code1(src, pkg) == RR_PB_PERR_LIMIT);
	return 0;
}

static int test_nomem(void)
{
	const char *paths[1] = {"a.proto"};
	const char *texts[1] = {sample};
	rr_pb_schema_t *s;
	rr_pb_error_t err;

	CHECK(run(paths, texts, 1, 0, "shop.v1.Order", &s, &err) == RR_PB_PERR_OK);

	size_t scratch_need = g_scratch.used;
	size_t out_need = g_out.used;

	for (size_t cap = 0; cap <= scratch_need; cap += 64) {
		rr_pb_perr_t rc = run_caps(cap, ARENA_BYTES, paths, texts, 1, 0, "shop.v1.Order", &s, &err);

		CHECK(rc == RR_PB_PERR_OK || rc == RR_PB_PERR_NOMEM);
		CHECK((rc == RR_PB_PERR_OK) == (s != NULL));
	}

	for (size_t cap = 0; cap <= out_need; cap += 16) {
		rr_pb_perr_t rc = run_caps(ARENA_BYTES, cap, paths, texts, 1, 0, "shop.v1.Order", &s, &err);

		CHECK(cap < out_need ? rc == RR_PB_PERR_NOMEM : rc == RR_PB_PERR_OK);
	}

	return 0;
}

static int test_mutations(void)
{
	size_t len = strlen(sample);
	char *buf = malloc(len + 1);
	unsigned state = 4242;

	CHECK(buf != NULL);

	for (int iter = 0; iter < 20000; iter++) {
		memcpy(buf, sample, len + 1);

		for (int k = 0; k < 3; k++) {
			state = state * 1103515245u + 12345u;
			size_t pos = (state >> 8) % len;

			state = state * 1103515245u + 12345u;
			buf[pos] = (char) ("{};=. 1x\"/*aZ\n"[(state >> 8) % 14]);
		}

		rr_pb_perr_t rc = code1(buf, "shop.v1.Order");

		CHECK(rc >= RR_PB_PERR_OK && rc <= RR_PB_PERR_SCHEMA);
	}

	for (size_t cut = 0; cut < len; cut += 7) {
		buf[0] = '\0';
		memcpy(buf, sample, cut);
		buf[cut] = '\0';
		rr_pb_perr_t rc = code1(buf, "shop.v1.Order");

		CHECK(rc >= RR_PB_PERR_OK && rc <= RR_PB_PERR_SCHEMA);
	}

	free(buf);
	return 0;
}

int main(void)
{
	g_scratch.mem = malloc(ARENA_BYTES);
	g_out.mem = malloc(ARENA_BYTES);

	if (g_scratch.mem == NULL || g_out.mem == NULL) {
		return 1;
	}

	int rc = test_sample() || test_reserved() || test_independent_of_source() || test_imports() ||
	         test_wellknown() || test_scopes() || test_rules() || test_bundle_limits() ||
	         test_depth_and_counts() || test_names() || test_nomem() || test_mutations();

	free(g_scratch.mem);
	free(g_out.mem);
	return rc;
}
