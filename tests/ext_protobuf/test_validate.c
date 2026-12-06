/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_utf8.h"
#include "rr_protobuf_validate.h"
#include "rr_protobuf_verdict.h"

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
	return p;
}

#define ARENA_BYTES (1024u * 1024)

static arena_t g_scratch;

enum { T_ORDER, T_SCALARS, T_NODE, T_WIDE, T_COUNT };

static rr_pb_vtable_t *g_tab[T_COUNT];

#define HEAD "syntax = \"proto3\";\npackage t;\n"

static const char *schema =
    HEAD "message Order {\n"
         "  string id = 1;\n"
         "  repeated Item items = 3;\n"
         "  optional Status status = 4;\n"
         "  map<string, int64> counts = 8;\n"
         "  map<int32, Item> by_id = 9;\n"
         "  oneof pay { string card = 10; int32 voucher = 11; }\n"
         "  Inner inner = 13;\n"
         "  message Inner { bytes b = 1; }\n"
         "}\n"
         "message Item { bytes sku = 1; double price = 2; }\n"
         "enum Status { UNKNOWN = 0; OK = 2; DONE = 1; }\n"
         "message Scalars {\n"
         "  int32 i32 = 1; int64 i64 = 2; uint32 u32 = 3; uint64 u64 = 4; sint32 s32 = 5;\n"
         "  sint64 s64 = 6; fixed32 f32 = 7; fixed64 f64 = 8; sfixed32 sf32 = 9;\n"
         "  sfixed64 sf64 = 10; bool b = 11; float fl = 12; double d = 13; string s = 14;\n"
         "  bytes by = 15; Status e = 16; repeated int32 ri = 17; repeated fixed32 rf = 18;\n"
         "  repeated Status re = 19; repeated string rs = 20; int32 far = 2000; int32 mid = 300;\n"
         "  repeated double rd = 21;\n"
         "}\n"
         "message Node { Node next = 1; }\n";

static int build(int idx, const char *text, const char *root)
{
	rr_pb_source_t file;
	rr_pb_bundle_t b;
	rr_pb_schema_t *s;
	rr_pb_error_t err;
	rr_pb_vtable_t *t;
	static unsigned char out_mem[T_COUNT][ARENA_BYTES];
	static arena_t outs[T_COUNT];
	arena_t *out = &outs[idx];

	out->mem = out_mem[idx];
	out->cap = ARENA_BYTES;
	out->used = 0;
	g_scratch.used = 0;

	file.path.text = "a.proto";
	file.path.len = 7;
	file.text.text = text;
	file.text.len = strlen(text);
	b.files = &file;
	b.count = 1;
	b.root_file = 0;
	b.root_message.text = root;
	b.root_message.len = strlen(root);

	rr_pb_alloc_t scratch = {&g_scratch, arena_alloc};
	rr_pb_alloc_t outa = {out, arena_alloc};

	CHECK(rr_pb_compile(&scratch, &outa, &b, &s, &err) == RR_PB_PERR_OK);
	g_scratch.used = 0;
	CHECK(rr_pb_vtable_build(&outa, &scratch, s, &t) == RR_PB_PERR_OK);
	g_tab[idx] = t;
	return 0;
}

typedef struct {
	uint8_t b[8192];
	size_t n;
} buf_t;

static void put(buf_t *x, unsigned c)
{
	x->b[x->n++] = (uint8_t) c;
}

static void varint(buf_t *x, uint64_t v)
{
	while (v >= 0x80) {
		put(x, (unsigned) (v & 0x7F) | 0x80u);
		v >>= 7;
	}

	put(x, (unsigned) v);
}

static void tag(buf_t *x, unsigned num, unsigned wt)
{
	varint(x, ((uint64_t) num << 3) | wt);
}

static void raw(buf_t *x, const void *p, size_t n)
{
	memcpy(x->b + x->n, p, n);
	x->n += n;
}

static void f_varint(buf_t *x, unsigned num, uint64_t v)
{
	tag(x, num, 0);
	varint(x, v);
}

static void f_bytes(buf_t *x, unsigned num, const void *p, size_t n)
{
	tag(x, num, 2);
	varint(x, n);
	raw(x, p, n);
}

static void f_str(buf_t *x, unsigned num, const char *s)
{
	f_bytes(x, num, s, strlen(s));
}

static void f_msg(buf_t *x, unsigned num, const buf_t *inner)
{
	f_bytes(x, num, inner->b, inner->n);
}

static void f_fixed(buf_t *x, unsigned num, unsigned wt, size_t size)
{
	uint8_t z[8] = {1, 2, 3, 4, 5, 6, 7, 8};

	tag(x, num, wt);
	raw(x, z, size);
}

static rr_pb_vcode_t run(int idx, const buf_t *x, rr_pb_verdict_t *v)
{
	return rr_pb_validate(g_tab[idx], x->b, x->n, v);
}

#define EXPECT(idx, x, want)                                                                       \
	do {                                                                                           \
		rr_pb_verdict_t v_;                                                                        \
		if (run((idx), &(x), &v_) != (want)) {                                                     \
			fprintf(stderr, "FAIL %s:%d got %d want %d\n", __FILE__, __LINE__, (int) v_.code,      \
			        (int) (want));                                                                 \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_utf8(void)
{
	static const uint8_t ok1[] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l'};
	static const uint8_t ok2[] = {0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80};
	static const uint8_t max[] = {0xF4, 0x8F, 0xBF, 0xBF};
	static const uint8_t over[] = {0xF4, 0x90, 0x80, 0x80};
	static const uint8_t overlong[] = {0xC0, 0x80};
	static const uint8_t overlong3[] = {0xE0, 0x80, 0x80};
	static const uint8_t surrogate[] = {0xED, 0xA0, 0x80};
	static const uint8_t trunc[] = {0xE2, 0x82};
	static const uint8_t lone[] = {0x80};
	static const uint8_t late[] = {'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a',
	                               'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 0xFF};

	CHECK(rr_pb_utf8_valid(ok1, sizeof(ok1)));
	CHECK(rr_pb_utf8_valid(ok1, 0));
	CHECK(rr_pb_utf8_valid(ok2, sizeof(ok2)));
	CHECK(rr_pb_utf8_valid(max, sizeof(max)));
	CHECK(!rr_pb_utf8_valid(over, sizeof(over)));
	CHECK(!rr_pb_utf8_valid(overlong, sizeof(overlong)));
	CHECK(!rr_pb_utf8_valid(overlong3, sizeof(overlong3)));
	CHECK(!rr_pb_utf8_valid(surrogate, sizeof(surrogate)));
	CHECK(!rr_pb_utf8_valid(trunc, sizeof(trunc)));
	CHECK(!rr_pb_utf8_valid(lone, sizeof(lone)));
	CHECK(!rr_pb_utf8_valid(late, sizeof(late)));
	return 0;
}

static int test_basic(void)
{
	buf_t x = {{0}, 0};
	rr_pb_verdict_t v;

	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);
	CHECK(v.version == 0 && v.depth == 0);

	f_str(&x, 1, "order-1");
	EXPECT(T_ORDER, x, RR_PB_V_OK);

	f_varint(&x, 4, 2);
	EXPECT(T_ORDER, x, RR_PB_V_OK);

	buf_t y = {{0}, 0};

	f_str(&y, 1, "caf\xC3\xA9 aaaaaaaaaaaaaaaaaaaaaaaa");
	EXPECT(T_ORDER, y, RR_PB_V_OK);

	buf_t z = {{0}, 0};

	f_str(&z, 1, "aaaaaaaaaaaaaaaaaaaaaaaa\xC0\x80");
	CHECK(run(T_ORDER, &z, &v) == RR_PB_V_UTF8);
	CHECK(v.field == 1);
	return 0;
}

static int test_unknown_and_wire(void)
{
	buf_t x = {{0}, 0};
	rr_pb_verdict_t v;

	f_varint(&x, 77, 1);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);
	CHECK(v.field == 77 && v.depth == 0);

	x.n = 0;
	f_varint(&x, 2, 1);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);

	x.n = 0;
	f_varint(&x, 1, 5);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	tag(&x, 1, 3);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	tag(&x, 1, 4);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	tag(&x, 1, 6);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 1, 7);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	put(&x, 0);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_MALFORMED);

	buf_t in = {{0}, 0};

	f_varint(&in, 5, 1);

	x.n = 0;
	f_msg(&x, 13, &in);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);
	CHECK(v.field == 5 && v.depth == 1 && v.path[0] == 13);

	x.n = 0;
	f_varint(&x, 13, 1);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	f_varint(&x, 536870911, 1);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);

	x.n = 0;
	f_varint(&x, 301, 1);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_UNKNOWN_FIELD);

	x.n = 0;
	f_varint(&x, 2000, 1);
	f_varint(&x, 300, 1);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);
	return 0;
}

static int test_enum(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};

	for (unsigned n = 0; n < 3; n++) {
		x.n = 0;
		f_varint(&x, 4, n);
		CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);
	}

	x.n = 0;
	f_varint(&x, 4, 3);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_ENUM);

	x.n = 0;
	f_varint(&x, 4, UINT64_MAX);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_ENUM);

	x.n = 0;
	f_varint(&x, 4, 65536);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_ENUM);
	return 0;
}

static int one_varint(unsigned num, uint64_t value, rr_pb_vcode_t want)
{
	buf_t x = {{0}, 0};
	rr_pb_verdict_t v;

	f_varint(&x, num, value);
	CHECK(run(T_SCALARS, &x, &v) == want);
	return 0;
}

static int test_ranges(void)
{
	CHECK(one_varint(1, 0x7FFFFFFF, RR_PB_V_OK) == 0);
	CHECK(one_varint(1, 0x80000000u, RR_PB_V_RANGE) == 0);
	CHECK(one_varint(1, 0xFFFFFFFFu, RR_PB_V_RANGE) == 0);
	CHECK(one_varint(1, UINT64_C(0xFFFFFFFF80000000), RR_PB_V_OK) == 0);
	CHECK(one_varint(1, UINT64_MAX, RR_PB_V_OK) == 0);
	CHECK(one_varint(2, UINT64_MAX, RR_PB_V_OK) == 0);
	CHECK(one_varint(3, 0xFFFFFFFFu, RR_PB_V_OK) == 0);
	CHECK(one_varint(3, UINT64_C(0x100000000), RR_PB_V_RANGE) == 0);
	CHECK(one_varint(4, UINT64_MAX, RR_PB_V_OK) == 0);
	CHECK(one_varint(5, 0xFFFFFFFFu, RR_PB_V_OK) == 0);
	CHECK(one_varint(5, UINT64_C(0x100000000), RR_PB_V_RANGE) == 0);
	CHECK(one_varint(6, UINT64_MAX, RR_PB_V_OK) == 0);
	CHECK(one_varint(11, 0, RR_PB_V_OK) == 0);
	CHECK(one_varint(11, 1, RR_PB_V_OK) == 0);
	CHECK(one_varint(11, 2, RR_PB_V_RANGE) == 0);
	return 0;
}

static int test_fixed_and_len(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};

	f_fixed(&x, 7, 5, 4);
	f_fixed(&x, 8, 1, 8);
	f_fixed(&x, 9, 5, 4);
	f_fixed(&x, 10, 1, 8);
	f_fixed(&x, 12, 5, 4);
	f_fixed(&x, 13, 1, 8);
	f_str(&x, 14, "text");
	f_str(&x, 15, "\xFF\xFE");
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	f_fixed(&x, 7, 1, 8);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	f_fixed(&x, 8, 5, 4);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	tag(&x, 7, 5);
	put(&x, 1);
	put(&x, 2);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 14, 2);
	varint(&x, 10);
	put(&x, 'a');
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 14, 2);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);
	return 0;
}

static int test_varint_limits(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};

	tag(&x, 4, 0);

	for (int i = 0; i < 10; i++) {
		put(&x, 0xFF);
	}

	put(&x, 0x01);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 4, 0);

	for (int i = 0; i < 9; i++) {
		put(&x, 0xFF);
	}

	put(&x, 0x02);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 4, 0);

	for (int i = 0; i < 9; i++) {
		put(&x, 0xFF);
	}

	put(&x, 0x01);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	tag(&x, 4, 0);
	put(&x, 0x80);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	tag(&x, 4, 0);
	put(&x, 0x85);
	put(&x, 0x00);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	put(&x, 0x80);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;

	for (int i = 0; i < 5; i++) {
		put(&x, 0xFF);
	}

	put(&x, 0x01);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);
	return 0;
}

static int test_presence(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};

	f_str(&x, 1, "a");
	f_str(&x, 1, "b");
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_REPEATED_SINGULAR);
	CHECK(v.field == 1);

	x.n = 0;
	f_str(&x, 10, "card");
	f_varint(&x, 11, 5);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_ONEOF);
	CHECK(v.field == 11);

	x.n = 0;
	f_varint(&x, 11, 5);
	f_str(&x, 10, "card");
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_ONEOF);

	x.n = 0;
	f_varint(&x, 11, 5);
	f_varint(&x, 11, 6);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_REPEATED_SINGULAR);

	x.n = 0;
	f_varint(&x, 11, 5);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	buf_t item = {{0}, 0};

	f_str(&item, 1, "sku");
	x.n = 0;
	f_msg(&x, 3, &item);
	f_msg(&x, 3, &item);
	f_msg(&x, 3, &item);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	f_msg(&x, 13, &item);
	f_msg(&x, 13, &item);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_REPEATED_SINGULAR);
	return 0;
}

static int test_wide(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};
	unsigned dup[] = {1, 63, 64, 65, 100, 128};

	for (size_t i = 0; i < sizeof(dup) / sizeof(dup[0]); i++) {
		x.n = 0;
		f_varint(&x, dup[i], 1);
		CHECK(run(T_WIDE, &x, &v) == RR_PB_V_OK);
		f_varint(&x, dup[i], 1);
		CHECK(run(T_WIDE, &x, &v) == RR_PB_V_REPEATED_SINGULAR);
		CHECK(v.field == dup[i]);
	}

	x.n = 0;

	for (unsigned n = 1; n <= 128; n++) {
		f_varint(&x, n, 1);
	}

	CHECK(run(T_WIDE, &x, &v) == RR_PB_V_OK);
	return 0;
}

static int test_packed(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};
	buf_t p = {{0}, 0};

	varint(&p, 1);
	varint(&p, 300);
	varint(&p, UINT64_MAX);
	f_bytes(&x, 17, p.b, p.n);
	f_varint(&x, 17, 5);
	f_bytes(&x, 17, p.b, p.n);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	p.n = 0;
	varint(&p, 1);
	varint(&p, 0x80000000u);
	x.n = 0;
	f_bytes(&x, 17, p.b, p.n);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_RANGE);

	p.n = 0;
	put(&p, 0x80);
	x.n = 0;
	f_bytes(&x, 17, p.b, p.n);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	f_bytes(&x, 17, "", 0);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	p.n = 0;
	raw(&p, "12345678", 8);
	x.n = 0;
	f_bytes(&x, 18, p.b, p.n);
	f_bytes(&x, 21, p.b, p.n);
	f_fixed(&x, 18, 5, 4);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	f_bytes(&x, 18, p.b, 7);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	x.n = 0;
	f_bytes(&x, 21, p.b, 4);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_MALFORMED);

	p.n = 0;
	varint(&p, 0);
	varint(&p, 2);
	x.n = 0;
	f_bytes(&x, 19, p.b, p.n);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	p.n = 0;
	varint(&p, 7);
	x.n = 0;
	f_bytes(&x, 19, p.b, p.n);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_UNKNOWN_ENUM);

	x.n = 0;
	f_str(&x, 20, "a");
	f_str(&x, 20, "b");
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	f_varint(&x, 20, 1);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_WIRE_TYPE);

	x.n = 0;
	f_str(&x, 20, "\xFF");
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_UTF8);

	x.n = 0;
	f_bytes(&x, 1, "ab", 2);
	CHECK(run(T_SCALARS, &x, &v) == RR_PB_V_WIRE_TYPE);
	return 0;
}

static int test_maps(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};
	buf_t e = {{0}, 0};

	f_str(&e, 1, "a");
	f_varint(&e, 2, 7);
	f_msg(&x, 8, &e);
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	e.n = 0;
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	e.n = 0;
	f_str(&e, 1, "a");
	f_varint(&e, 3, 1);
	x.n = 0;
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);
	CHECK(v.field == 3 && v.depth == 1 && v.path[0] == 8);

	e.n = 0;
	f_str(&e, 1, "a");
	f_str(&e, 1, "b");
	x.n = 0;
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_REPEATED_SINGULAR);

	e.n = 0;
	f_varint(&e, 1, 1);
	x.n = 0;
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_WIRE_TYPE);

	e.n = 0;
	f_str(&e, 1, "\xFF");
	x.n = 0;
	f_msg(&x, 8, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UTF8);

	buf_t item = {{0}, 0};

	f_str(&item, 1, "sku");
	e.n = 0;
	f_varint(&e, 1, 5);
	f_msg(&e, 2, &item);
	x.n = 0;
	f_msg(&x, 9, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	item.n = 0;
	f_varint(&item, 9, 1);
	e.n = 0;
	f_varint(&e, 1, 5);
	f_msg(&e, 2, &item);
	x.n = 0;
	f_msg(&x, 9, &e);
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_UNKNOWN_FIELD);
	CHECK(v.field == 9 && v.depth == 2 && v.path[0] == 9 && v.path[1] == 2);
	return 0;
}

static void nest(buf_t *x, unsigned levels)
{
	buf_t cur = {{0}, 0};

	for (unsigned i = 1; i < levels; i++) {
		buf_t up = {{0}, 0};

		f_msg(&up, 1, &cur);
		cur = up;
	}

	raw(x, cur.b, cur.n);
}

static int test_depth(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};

	nest(&x, RR_PB_MAX_NEST);
	CHECK(run(T_NODE, &x, &v) == RR_PB_V_OK);

	x.n = 0;
	nest(&x, RR_PB_MAX_NEST + 1);
	CHECK(run(T_NODE, &x, &v) == RR_PB_V_DEPTH);
	CHECK(v.field == 1 && v.depth == RR_PB_MAX_NEST - 1);
	return 0;
}

static int test_versions(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};
	rr_pb_vtable_t *t = g_tab[T_ORDER];
	rr_pb_vmsg_t *m = &t->msgs[t->root];

	f_str(&x, 1, "a");
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK && v.version == 0);

	t->live = 3;
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK && v.version == 0);

	m->fields[0].mask = 3;
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK && v.version == 1);

	m->fields[0].mask = 2;
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK && v.version == 1);

	m->fields[0].mask = 1;
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK && v.version == 0);

	m->fields[0].mask = 4;
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_NO_VERSION && v.field == 1);

	m->fields[0].mask = RR_PB_FIRST_VERSION_MASK;
	t->live = RR_PB_FIRST_VERSION_MASK;

	rr_pb_venum_t *e = &t->enums[0];

	x.n = 0;
	f_varint(&x, 4, 2);

	for (uint16_t i = 0; i < e->count; i++) {
		e->masks[i] = 0;
	}

	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_NO_VERSION);

	for (uint16_t i = 0; i < e->count; i++) {
		e->masks[i] = RR_PB_FIRST_VERSION_MASK;
	}

	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);
	return 0;
}

static int test_vtable_nomem(void)
{
	rr_pb_source_t file;
	rr_pb_bundle_t b;
	rr_pb_schema_t *s;
	rr_pb_error_t err;
	rr_pb_vtable_t *t;
	static unsigned char mem[ARENA_BYTES];
	static unsigned char out_mem[ARENA_BYTES];
	arena_t sc = {mem, ARENA_BYTES, 0};
	arena_t full = {out_mem, ARENA_BYTES, 0};

	file.path.text = "a.proto";
	file.path.len = 7;
	file.text.text = schema;
	file.text.len = strlen(schema);
	b.files = &file;
	b.count = 1;
	b.root_file = 0;
	b.root_message.text = "t.Order";
	b.root_message.len = 7;

	rr_pb_alloc_t scratch = {&sc, arena_alloc};
	rr_pb_alloc_t outa = {&full, arena_alloc};

	CHECK(rr_pb_compile(&scratch, &outa, &b, &s, &err) == RR_PB_PERR_OK);

	size_t need = 0;

	for (size_t cap = 0; cap < 4096; cap += 16) {
		arena_t small = {out_mem + ARENA_BYTES / 2, cap, 0};
		rr_pb_alloc_t sa = {&small, arena_alloc};
		sc.used = 0;

		rr_pb_perr_t rc = rr_pb_vtable_build(&sa, &scratch, s, &t);

		if (rc == RR_PB_PERR_OK) {
			need = cap;
			CHECK(t != NULL);
			break;
		}

		CHECK(rc == RR_PB_PERR_NOMEM && t == NULL);
	}

	CHECK(need != 0);
	return 0;
}

static uint32_t g_rng = 12345;

static unsigned rnd(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return g_rng >> 16;
}

static int test_hostile(void)
{
	rr_pb_verdict_t v;
	buf_t x = {{0}, 0};
	buf_t item = {{0}, 0};
	buf_t e = {{0}, 0};

	f_str(&item, 1, "sku");
	f_fixed(&item, 2, 1, 8);
	f_str(&x, 1, "id");
	f_msg(&x, 3, &item);
	f_msg(&x, 3, &item);
	f_varint(&x, 4, 2);
	f_str(&e, 1, "k");
	f_varint(&e, 2, 3);
	f_msg(&x, 8, &e);
	e.n = 0;
	f_varint(&e, 1, 1);
	f_msg(&e, 2, &item);
	f_msg(&x, 9, &e);
	f_str(&x, 10, "card");
	CHECK(run(T_ORDER, &x, &v) == RR_PB_V_OK);

	for (size_t n = 0; n < x.n; n++) {
		buf_t cut = x;

		cut.n = n;
		(void) run(T_ORDER, &cut, &v);
	}

	for (size_t i = 0; i < x.n; i++) {
		for (unsigned c = 0; c < 256; c++) {
			buf_t m = x;

			m.b[i] = (uint8_t) c;
			(void) run(T_ORDER, &m, &v);
		}
	}

	for (unsigned i = 0; i < 20000; i++) {
		buf_t m = {{0}, 0};
		size_t n = rnd() % 64;

		for (size_t k = 0; k < n; k++) {
			unsigned r = rnd();

			put(&m, (r % 3 == 0) ? (r >> 4) & 0xFF : (r >> 4) & 0x1F);
		}

		(void) run((int) (i % T_COUNT), &m, &v);
	}

	return 0;
}

/* The text of a rejection holds the reason and numbers, and is cut to fit. */
static int test_verdict_text(void)
{
	rr_pb_verdict_t v;
	char text[200];

	memset(&v, 0, sizeof(v));
	v.code = RR_PB_V_WIRE_TYPE;
	v.field = 14;
	v.offset = 120;
	CHECK(rr_pb_verdict_text(&v, text, sizeof(text)) == strlen(text));
	CHECK(strcmp(text, "wrong wire type for field 14, offset 120") == 0);

	v.depth = 3;
	v.path[0] = 3;
	v.path[1] = 17;
	v.path[2] = 2047;
	rr_pb_verdict_text(&v, text, sizeof(text));
	CHECK(strcmp(text, "wrong wire type for field 14 at path 3.17.2047, offset 120") == 0);

	v.code = RR_PB_V_NO_VERSION;
	v.field = 0;
	v.depth = 0;
	rr_pb_verdict_text(&v, text, sizeof(text));
	CHECK(strcmp(text, "no accepted version fits the message, offset 120") == 0);

	/* A small buffer: cut, and always ended with a zero byte. */
	for (size_t cap = 1; cap < 30; cap++) {
		char small[32];

		memset(small, 'x', sizeof(small));

		size_t n = rr_pb_verdict_text(&v, small, cap);

		CHECK(n == strlen(small) && n < cap && small[cap] == 'x');
	}

	CHECK(rr_pb_verdict_text(&v, text, 0) == 0);
	return 0;
}

int main(void)
{
	static unsigned char scratch_mem[ARENA_BYTES];
	char wide[4096];
	size_t at = (size_t) snprintf(wide, sizeof(wide), HEAD "message Wide {\n");

	for (unsigned n = 1; n <= 128; n++) {
		at += (size_t) snprintf(wide + at, sizeof(wide) - at, "int32 f%u = %u;\n", n, n);
	}

	(void) snprintf(wide + at, sizeof(wide) - at, "}\n");

	g_scratch.mem = scratch_mem;
	g_scratch.cap = ARENA_BYTES;

	CHECK(build(T_ORDER, schema, "t.Order") == 0);
	CHECK(build(T_SCALARS, schema, "t.Scalars") == 0);
	CHECK(build(T_NODE, schema, "t.Node") == 0);
	CHECK(build(T_WIDE, wide, "t.Wide") == 0);

	CHECK(test_utf8() == 0);
	CHECK(test_basic() == 0);
	CHECK(test_unknown_and_wire() == 0);
	CHECK(test_enum() == 0);
	CHECK(test_ranges() == 0);
	CHECK(test_fixed_and_len() == 0);
	CHECK(test_varint_limits() == 0);
	CHECK(test_presence() == 0);
	CHECK(test_wide() == 0);
	CHECK(test_packed() == 0);
	CHECK(test_maps() == 0);
	CHECK(test_depth() == 0);
	CHECK(test_vtable_nomem() == 0);
	CHECK(test_hostile() == 0);
	CHECK(test_versions() == 0);
	CHECK(test_verdict_text() == 0);

	printf("ext_protobuf_validate ok\n");
	return 0;
}
