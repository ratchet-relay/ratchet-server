/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_limits.h"
#include "rr_protobuf_parse.h"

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

static unsigned char *g_mem;

static rr_pb_perr_t parse_in(arena_t *a, size_t cap, const char *src, size_t len, rr_pb_file_t **f,
                             rr_pb_error_t *err)
{
	rr_pb_alloc_t alloc = {a, arena_alloc};

	a->mem = g_mem;
	a->cap = cap;
	a->used = 0;
	return rr_pb_parse(&alloc, src, len, f, err);
}

static rr_pb_perr_t parse(const char *src, rr_pb_file_t **f, rr_pb_error_t *err)
{
	static arena_t a;

	return parse_in(&a, ARENA_BYTES, src, strlen(src), f, err);
}

static rr_pb_perr_t code_of(const char *src)
{
	rr_pb_file_t *f;
	rr_pb_error_t err;

	return parse(src, &f, &err);
}

static int is(const rr_pb_str_t *s, const char *text)
{
	return s->len == strlen(text) && memcmp(s->text, text, s->len) == 0;
}

#define HEAD "syntax = \"proto3\";\n"

static const char *sample =
    HEAD "package shop.v1;\n"
         "import \"other.proto\";\n"
         "import public \"third.proto\";\n"
         "option java_package = \"com.x\";\n"
         "message Order {\n"
         "  option deprecated = true;\n"
         "  reserved 2, 5 to 7, 100 to max;\n"
         "  reserved \"old\", \"gone\";\n"
         "  string id = 1;\n"
         "  repeated Item items = 3 [packed = true, (fk).topic = \"t\", (x) = { a: 1 b { c: \"d\" "
         "} }];\n"
         "  optional .shop.v1.Status status = 4;\n"
         "  map<string, int64> counts = 8;\n"
         "  map<int32, Item> by_id = 9;\n"
         "  oneof pay {\n"
         "    string card = 10;\n"
         "    int32 voucher = 11;\n"
         "  }\n"
         "  message Item { bytes sku = 1; double price = 2; }\n"
         "  enum Status { option allow_alias = true; reserved 3; reserved \"X\"; "
         "UNKNOWN = 0; OK = 1 [deprecated = true]; DONE = 0x2; }\n"
         "}\n"
         "enum Color { RED = 0; BLUE = 65535; }\n";

static int test_sample(void)
{
	rr_pb_file_t *f;
	rr_pb_error_t err;

	CHECK(parse(sample, &f, &err) == RR_PB_PERR_OK && f != NULL);
	CHECK(is(&f->package, "shop.v1"));
	CHECK(f->imports != NULL && is(&f->imports->path, "other.proto") && !f->imports->is_public);
	CHECK(f->imports->next != NULL && f->imports->next->is_public);
	CHECK(f->options.head != NULL && is(&f->options.head->text, "java_package = \"com.x\""));

	rr_pb_msg_t *m = f->msgs;

	CHECK(m != NULL && is(&m->name, "Order") && m->next == NULL);
	CHECK(m->line == 6 && m->col == 9);
	CHECK(m->options.head != NULL && is(&m->options.head->text, "deprecated = true"));
	CHECK(m->field_count == 7 && m->oneof_count == 1);

	rr_pb_range_t *r = m->reserved.ranges;

	CHECK(r != NULL && r->lo == 2 && r->hi == 2);
	CHECK(r->next != NULL && r->next->lo == 5 && r->next->hi == 7);
	CHECK(r->next->next != NULL && r->next->next->lo == 100 &&
	      r->next->next->hi == RR_PB_MAX_FIELD_NUMBER);
	CHECK(m->reserved.names != NULL && is(&m->reserved.names->name, "old"));
	CHECK(m->reserved.names->next != NULL && is(&m->reserved.names->next->name, "gone"));

	rr_pb_field_t *id = m->fields;

	CHECK(id != NULL && is(&id->name, "id") && id->type == RR_PB_T_STRING && id->number == 1);
	CHECK(id->label == RR_PB_LABEL_SINGULAR && id->oneof == -1);

	rr_pb_field_t *items = id->next;

	CHECK(is(&items->name, "items") && items->type == RR_PB_T_NAMED);
	CHECK(is(&items->type_name, "Item") && items->label == RR_PB_LABEL_REPEATED);
	CHECK(items->number == 3);
	CHECK(items->options.head != NULL && is(&items->options.head->text, "packed = true"));
	CHECK(items->options.head->next != NULL &&
	      is(&items->options.head->next->text, "(fk).topic = \"t\""));
	CHECK(items->options.head->next->next != NULL &&
	      is(&items->options.head->next->next->text, "(x) = { a: 1 b { c: \"d\" } }"));

	rr_pb_field_t *status = items->next;

	CHECK(status->label == RR_PB_LABEL_OPTIONAL && is(&status->type_name, ".shop.v1.Status"));

	rr_pb_field_t *counts = status->next;

	CHECK(counts->type == RR_PB_T_MAP && counts->key_type == RR_PB_T_STRING);
	CHECK(counts->value_type == RR_PB_T_INT64 && counts->number == 8);

	rr_pb_field_t *by_id = counts->next;

	CHECK(by_id->type == RR_PB_T_MAP && by_id->value_type == RR_PB_T_NAMED);
	CHECK(is(&by_id->value_name, "Item"));

	rr_pb_field_t *card = by_id->next;

	CHECK(is(&card->name, "card") && card->oneof == 0);
	CHECK(card->next != NULL && card->next->oneof == 0 && card->next->next == NULL);
	CHECK(is(&m->oneofs->name, "pay"));

	CHECK(m->msgs != NULL && is(&m->msgs->name, "Item") && m->msgs->field_count == 2);
	CHECK(m->msgs->fields->type == RR_PB_T_BYTES && m->msgs->fields->next->type == RR_PB_T_DOUBLE);

	rr_pb_enum_t *st = m->enums;

	CHECK(st != NULL && is(&st->name, "Status") && st->value_count == 3);
	CHECK(st->options.head != NULL && is(&st->options.head->text, "allow_alias = true"));
	CHECK(st->reserved.ranges != NULL && st->reserved.ranges->lo == 3);
	CHECK(st->reserved.names != NULL && is(&st->reserved.names->name, "X"));
	CHECK(is(&st->values->name, "UNKNOWN") && st->values->number == 0);
	CHECK(st->values->next->options.head != NULL);
	CHECK(st->values->next->next->number == 2);

	CHECK(f->enums != NULL && is(&f->enums->name, "Color") && f->enums->value_count == 2);
	CHECK(f->enums->values->next->number == 65535);
	return 0;
}

static int fails(const char *src, rr_pb_perr_t code, const char *text_part)
{
	rr_pb_file_t *f = (rr_pb_file_t *) 1;
	rr_pb_error_t err;

	CHECK(parse(src, &f, &err) == code);
	CHECK(f == NULL && err.code == code && err.line >= 1 && err.col >= 1);
	CHECK(text_part == NULL || strstr(err.text, text_part) != NULL);
	return 0;
}

static int test_rejects(void)
{
	CHECK(fails("", RR_PB_PERR_SYNTAX, "must start") == 0);
	CHECK(fails("message A {}", RR_PB_PERR_SYNTAX, "must start") == 0);
	CHECK(fails("syntax = \"proto2\";", RR_PB_PERR_UNSUPPORTED, "proto2") == 0);
	CHECK(fails("syntax = \"proto4\";", RR_PB_PERR_SYNTAX, "only proto3") == 0);
	CHECK(fails("syntax = \"proto3\"", RR_PB_PERR_SYNTAX, "';'") == 0);

	CHECK(fails(HEAD "service S {}", RR_PB_PERR_UNSUPPORTED, "service") == 0);
	CHECK(fails(HEAD "extend A {}", RR_PB_PERR_UNSUPPORTED, "extend") == 0);
	CHECK(fails(HEAD "import weak \"a\";", RR_PB_PERR_UNSUPPORTED, "weak") == 0);
	CHECK(fails(HEAD "message A { required int32 a = 1; }", RR_PB_PERR_UNSUPPORTED, "required") ==
	      0);
	CHECK(fails(HEAD "message A { extensions 100 to 199; }", RR_PB_PERR_UNSUPPORTED,
	            "extensions") == 0);
	CHECK(fails(HEAD "message A { group G = 1 {} }", RR_PB_PERR_UNSUPPORTED, "groups") == 0);
	CHECK(fails(HEAD "message A { optional group G = 1 {} }", RR_PB_PERR_UNSUPPORTED, "groups") ==
	      0);

	CHECK(fails(HEAD "package a; package b;", RR_PB_PERR_SYNTAX, "twice") == 0);
	CHECK(fails(HEAD "package a . b;", RR_PB_PERR_SYNTAX, NULL) == 0);
	CHECK(fails(HEAD "message A { a . B x = 1; }", RR_PB_PERR_SYNTAX, NULL) == 0);
	CHECK(fails(HEAD "message A { a.\nB x = 1; }", RR_PB_PERR_SYNTAX, "space") == 0);
	CHECK(fails(HEAD "message A { int32 x = 1 }", RR_PB_PERR_SYNTAX, "';'") == 0);
	CHECK(fails(HEAD "message A { int32 x = 1;", RR_PB_PERR_SYNTAX, "end of file") == 0);
	CHECK(fails(HEAD "message A { } }", RR_PB_PERR_SYNTAX, "unexpected") == 0);
	CHECK(fails(HEAD "message {}", RR_PB_PERR_SYNTAX, "name") == 0);
	CHECK(fails(HEAD "message A { int32 = 1; }", RR_PB_PERR_SYNTAX, NULL) == 0);
	CHECK(fails(HEAD "message A { int32 x = -1; }", RR_PB_PERR_SYNTAX, "number") == 0);
	CHECK(fails(HEAD "message A { int32 x = 1 [a]; }", RR_PB_PERR_SYNTAX, "'='") == 0);
	CHECK(fails(HEAD "message A { int32 x = 1 []; }", RR_PB_PERR_SYNTAX, NULL) == 0);
	CHECK(fails(HEAD "message A { int32 x = 1 [a = ]; }", RR_PB_PERR_SYNTAX, "value") == 0);
	CHECK(fails(HEAD "message A { int32 x = 1 [a = {]; }", RR_PB_PERR_SYNTAX, NULL) == 0);

	CHECK(fails(HEAD "message A { int32 x = 0; }", RR_PB_PERR_NUMBER, "start at 1") == 0);
	CHECK(fails(HEAD "message A { int32 x = 2048; }", RR_PB_PERR_NUMBER, "range") == 0);
	CHECK(fails(HEAD "message A { reserved 0; }", RR_PB_PERR_NUMBER, "range") == 0);
	CHECK(fails(HEAD "message A { reserved 2049; }", RR_PB_PERR_NUMBER, "range") == 0);
	CHECK(fails(HEAD "message A { reserved 5 to 3; }", RR_PB_PERR_SYNTAX, "backwards") == 0);
	CHECK(fails(HEAD "message A { reserved \"\"; }", RR_PB_PERR_SYNTAX, "reserved name") == 0);
	CHECK(fails(HEAD "message A { reserved \"a\\n\"; }", RR_PB_PERR_SYNTAX, "reserved name") == 0);

	CHECK(fails(HEAD "enum E { A = -1; }", RR_PB_PERR_NUMBER, "negative") == 0);
	CHECK(fails(HEAD "enum E { A = 65536; }", RR_PB_PERR_NUMBER, "range") == 0);
	CHECK(fails(HEAD "enum E { A 1; }", RR_PB_PERR_SYNTAX, "'='") == 0);

	CHECK(fails(HEAD "message A { map<float, int32> m = 1; }", RR_PB_PERR_SYNTAX, "key") == 0);
	CHECK(fails(HEAD "message A { map<bytes, int32> m = 1; }", RR_PB_PERR_SYNTAX, "key") == 0);
	CHECK(fails(HEAD "message A { map<Foo, int32> m = 1; }", RR_PB_PERR_SYNTAX, "key") == 0);
	CHECK(fails(HEAD "message A { repeated map<string, int32> m = 1; }", RR_PB_PERR_SYNTAX,
	            "label") == 0);
	CHECK(fails(HEAD "message A { map<string, map<string, int32>> m = 1; }", RR_PB_PERR_SYNTAX,
	            NULL) == 0);
	CHECK(fails(HEAD "message A { oneof o { repeated int32 x = 1; } }", RR_PB_PERR_SYNTAX,
	            "label") == 0);
	CHECK(fails(HEAD "message A { oneof o { map<string, int32> m = 1; } }", RR_PB_PERR_SYNTAX,
	            NULL) == 0);
	CHECK(fails(HEAD "message A { oneof o { } }", RR_PB_PERR_SYNTAX, "at least one") == 0);

	CHECK(fails("syntax = \"proto3\"; \x01", RR_PB_PERR_LEX, "unexpected character") == 0);
	CHECK(fails(HEAD "message A { string x = 1 [a = \"open]; }", RR_PB_PERR_LEX, "string") == 0);
	return 0;
}

static int test_ok_edges(void)
{
	CHECK(code_of(HEAD) == RR_PB_PERR_OK);
	CHECK(code_of(HEAD ";;message A{};") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { int32 x = 0x7FF; }") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { int32 x = 2047; }") == RR_PB_PERR_OK);
	CHECK(code_of("syntax = 'proto3';") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { int32 option = 1; string message = 2; }") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { map m = 1; }") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "enum E { option = 0; reserved = 1; }") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { int32 x = 1 [a = -1.5, b = inf, c = \"x\" \"y\"]; }") ==
	      RR_PB_PERR_OK);
	CHECK(code_of(HEAD "message A { /* c */ int32 /* c */ x // c\n = 1; }") == RR_PB_PERR_OK);
	CHECK(code_of(HEAD "option (a.b).c = 1;") == RR_PB_PERR_OK);
	return 0;
}

static int test_limits(void)
{
	char *src = malloc(64 * 1024);
	size_t n;

	CHECK(src != NULL);

	n = (size_t) sprintf(src, HEAD "message A {");

	for (unsigned i = 1; i <= RR_PB_MAX_FIELDS; i++) {
		n += (size_t) sprintf(src + n, " int32 f%u = %u;", i, i);
	}

	strcpy(src + n, " }");
	CHECK(code_of(src) == RR_PB_PERR_OK);

	n = (size_t) sprintf(src, HEAD "message A {");

	for (unsigned i = 1; i <= RR_PB_MAX_FIELDS + 1; i++) {
		n += (size_t) sprintf(src + n, " int32 f%u = %u;", i, i);
	}

	strcpy(src + n, " }");
	CHECK(fails(src, RR_PB_PERR_LIMIT, "too many fields") == 0);

	for (unsigned count = RR_PB_MAX_ONEOFS; count <= RR_PB_MAX_ONEOFS + 1; count++) {
		n = (size_t) sprintf(src, HEAD "message A {");

		for (unsigned i = 1; i <= count; i++) {
			n += (size_t) sprintf(src + n, " oneof o%u { int32 f%u = %u; }", i, i, i);
		}

		strcpy(src + n, " }");
		CHECK(count == RR_PB_MAX_ONEOFS ? code_of(src) == RR_PB_PERR_OK
		                                : fails(src, RR_PB_PERR_LIMIT, "oneofs") == 0);
	}

	for (unsigned count = RR_PB_MAX_ENUM_VALUES; count <= RR_PB_MAX_ENUM_VALUES + 1; count++) {
		n = (size_t) sprintf(src, HEAD "enum E {");

		for (unsigned i = 0; i < count; i++) {
			n += (size_t) sprintf(src + n, " V%u = %u;", i, i);
		}

		strcpy(src + n, " }");
		CHECK(count == RR_PB_MAX_ENUM_VALUES ? code_of(src) == RR_PB_PERR_OK
		                                     : fails(src, RR_PB_PERR_LIMIT, "values") == 0);
	}

	for (unsigned depth = RR_PB_MAX_NEST; depth <= RR_PB_MAX_NEST + 1; depth++) {
		n = (size_t) sprintf(src, HEAD);

		for (unsigned i = 0; i < depth; i++) {
			n += (size_t) sprintf(src + n, "message M%u {", i);
		}

		for (unsigned i = 0; i < depth; i++) {
			src[n++] = '}';
		}

		src[n] = '\0';
		CHECK(depth == RR_PB_MAX_NEST ? code_of(src) == RR_PB_PERR_OK
		                              : fails(src, RR_PB_PERR_LIMIT, "nested") == 0);
	}

	for (unsigned depth = RR_PB_MAX_NEST; depth <= RR_PB_MAX_NEST + 1; depth++) {
		n = (size_t) sprintf(src, HEAD "message A { int32 x = 1 [a = ");

		for (unsigned i = 0; i < depth; i++) {
			src[n++] = '{';
		}

		for (unsigned i = 0; i < depth; i++) {
			src[n++] = '}';
		}

		strcpy(src + n, "]; }");
		CHECK(depth == RR_PB_MAX_NEST ? code_of(src) == RR_PB_PERR_OK
		                              : fails(src, RR_PB_PERR_LIMIT, "nested") == 0);
	}

	free(src);
	return 0;
}

static int test_truncation(void)
{
	size_t len = strlen(sample);

	for (size_t i = 0; i < len; i++) {
		rr_pb_file_t *f;
		rr_pb_error_t err;
		static arena_t a;
		rr_pb_perr_t rc = parse_in(&a, ARENA_BYTES, sample, i, &f, &err);

		CHECK((rc == RR_PB_PERR_OK) == (f != NULL));
		CHECK(rc == err.code);
	}

	return 0;
}

static int test_nomem(void)
{
	size_t len = strlen(sample);
	arena_t a;
	rr_pb_file_t *f;
	rr_pb_error_t err;

	CHECK(parse_in(&a, ARENA_BYTES, sample, len, &f, &err) == RR_PB_PERR_OK);

	size_t need = a.used;

	for (size_t cap = 0; cap <= need; cap += 16) {
		rr_pb_perr_t rc = parse_in(&a, cap, sample, len, &f, &err);

		if (cap < need) {
			CHECK(rc == RR_PB_PERR_NOMEM && f == NULL);
		} else {
			CHECK(rc == RR_PB_PERR_OK && f != NULL);
		}
	}

	return 0;
}

static int test_soup(void)
{
	static const char *frag[] = {
	    "message", "enum",     "oneof",  "map",      "<",        ">",     "{",      "}",   "[",
	    "]",       "(",        ")",      "=",        ";",        ",",     ".",      "-",   "to",
	    "max",     "reserved", "option", "optional", "repeated", "int32", "string", "Foo", "x",
	    "1",       "0",        "2048",   "\"s\"",    "/*",       "*/",    "//",     "\n",  "group",
	    "import",  "package",  "public", "syntax",   "extend",
	};
	unsigned state = 777;

	for (int iter = 0; iter < 30000; iter++) {
		char buf[512];
		size_t n = (size_t) sprintf(buf, HEAD);
		unsigned pieces;

		state = state * 1103515245u + 12345u;
		pieces = (state >> 16) % 40;

		for (unsigned i = 0; i < pieces; i++) {
			state = state * 1103515245u + 12345u;
			n += (size_t) sprintf(buf + n, "%s ",
			                      frag[(state >> 16) % (sizeof(frag) / sizeof(frag[0]))]);
		}

		rr_pb_file_t *f;
		rr_pb_error_t err;
		static arena_t a;
		rr_pb_perr_t rc = parse_in(&a, ARENA_BYTES, buf, n, &f, &err);

		CHECK((rc == RR_PB_PERR_OK) == (f != NULL));
		CHECK(rc == err.code && (rc == RR_PB_PERR_OK || (err.line >= 1 && err.text != NULL)));
	}

	return 0;
}

int main(void)
{
	g_mem = malloc(ARENA_BYTES);

	if (g_mem == NULL) {
		return 1;
	}

	int rc = test_sample() || test_rejects() || test_ok_edges() || test_limits() ||
	         test_truncation() || test_nomem() || test_soup();

	free(g_mem);
	return rc;
}
