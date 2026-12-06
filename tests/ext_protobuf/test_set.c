/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rr_protobuf_set.h"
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
	size_t calls;
	size_t fail_at;
} arena_t;

static void *arena_alloc(void *ctx, size_t size)
{
	arena_t *a = ctx;
	size_t rounded = (size + 15) & ~(size_t) 15;

	a->calls++;

	if ((a->fail_at != 0 && a->calls == a->fail_at) || a->cap - a->used < rounded) {
		return NULL;
	}

	void *p = a->mem + a->used;

	a->used += rounded;
	memset(p, 0, rounded);
	return p;
}

#define ARENA_BYTES (4u * 1024 * 1024)

static unsigned char g_out_mem[ARENA_BYTES];
static unsigned char g_scratch_mem[ARENA_BYTES];
static arena_t g_out = {g_out_mem, ARENA_BYTES, 0, 0, 0};
static arena_t g_scratch = {g_scratch_mem, ARENA_BYTES, 0, 0, 0};
static const rr_pb_alloc_t g_out_alloc = {&g_out, arena_alloc};
static const rr_pb_alloc_t g_scratch_alloc = {&g_scratch, arena_alloc};

static rr_pb_viol_t g_items[8];
static rr_pb_diag_t g_diag = {{0}, 0, {g_items, 8, 0, 0}};

static void reset(size_t fail_at)
{
	g_out.used = 0;
	g_out.calls = 0;
	g_out.fail_at = fail_at;
	g_scratch.used = 0;
	g_scratch.calls = 0;
	g_scratch.fail_at = 0;
}

#define HEAD "syntax = \"proto3\";\n"

static const char *const V_A = HEAD "message R { int32 a = 1; }\n";
static const char *const V_AB = HEAD "message R { int32 a = 1; string b = 2; }\n";
static const char *const V_BAD_TYPE = HEAD "message R { string a = 1; }\n";
static const char *const V_SYNTAX = HEAD "message R { int32 a = ; }\n";

typedef struct {
	rr_pb_source_t file;
	rr_pb_ver_t ver;
} entry_t;

static void fill(entry_t *e, uint32_t number, uint8_t state, const char *text)
{
	e->file.path.text = "r.proto";
	e->file.path.len = 7;
	e->file.text.text = text;
	e->file.text.len = strlen(text);
	e->ver.number = number;
	e->ver.state = state;
	e->ver.root.text = "R";
	e->ver.root.len = 1;
	e->ver.files = &e->file;
	e->ver.file_count = 1;
}

static entry_t g_e[RR_PB_MAX_VERSIONS + 2];
static rr_pb_ver_t g_v[RR_PB_MAX_VERSIONS + 2];

static rr_pb_blob_t blob_of(size_t n, uint32_t next)
{
	for (size_t i = 0; i < n; i++) {
		g_v[i] = g_e[i].ver;
		g_v[i].files = &g_e[i].file;
	}

	rr_pb_blob_t b = {next, g_v, (uint32_t) n};

	return b;
}

static rr_pb_vcode_t check(const rr_pb_set_t *s, const uint8_t *msg, size_t len, uint32_t *version)
{
	rr_pb_verdict_t v;
	rr_pb_vcode_t rc = rr_pb_validate(s->table, msg, len, &v);

	*version = rc == RR_PB_V_OK ? s->versions[v.version] : 0;
	return rc;
}

static int test_empty(void)
{
	rr_pb_blob_t b = {1, NULL, 0};
	rr_pb_set_t s;

	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) == RR_PB_PERR_OK);
	CHECK(s.table == NULL && s.slot_count == 0);

	/* Only retired versions: no table, and their text is never compiled. */
	fill(&g_e[0], 1, RR_PB_VS_RETIRED, "not a schema at all");
	b = blob_of(1, 2);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) == RR_PB_PERR_OK);
	CHECK(s.table == NULL && s.slot_count == 0 && g_scratch.used == 0);
	return 0;
}

/* The slot of the validator maps to a version number, and a retired version has no slot. */
static int test_slots(void)
{
	static const uint8_t only_a[] = {0x08, 0x01};
	static const uint8_t uses_b[] = {0x08, 0x01, 0x12, 0x01, 'x'};
	static const uint8_t bad_b[] = {0x12, 0x01, 0xff};
	rr_pb_set_t s;
	uint32_t version = 0;

	fill(&g_e[0], 1, RR_PB_VS_RETIRED, V_A);
	fill(&g_e[1], 2, RR_PB_VS_DEPRECATED, V_A);
	fill(&g_e[2], 5, RR_PB_VS_ACTIVE, V_AB);

	rr_pb_blob_t b = blob_of(3, 6);

	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) == RR_PB_PERR_OK);
	CHECK(s.table != NULL && s.slot_count == 2 && s.versions[0] == 2 && s.versions[1] == 5);

	/* Valid under both: the newest one is the stamp. Valid under the newest only: the same. */
	CHECK(check(&s, only_a, sizeof(only_a), &version) == RR_PB_V_OK && version == 5);
	CHECK(check(&s, uses_b, sizeof(uses_b), &version) == RR_PB_V_OK && version == 5);
	CHECK(check(&s, bad_b, sizeof(bad_b), &version) != RR_PB_V_OK);

	/* Retire the newest: only the older one is left, and field 2 is unknown. */
	g_e[2].ver.state = RR_PB_VS_RETIRED;
	b = blob_of(3, 6);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) == RR_PB_PERR_OK);
	CHECK(s.slot_count == 1 && s.versions[0] == 2);
	CHECK(check(&s, only_a, sizeof(only_a), &version) == RR_PB_V_OK && version == 2);
	CHECK(check(&s, uses_b, sizeof(uses_b), &version) == RR_PB_V_UNKNOWN_FIELD);
	return 0;
}

/* A new version that is added by extra: it takes the last slot, or it is refused with a reason. */
static int test_extra(void)
{
	static const uint8_t uses_b[] = {0x08, 0x01, 0x12, 0x01, 'x'};
	rr_pb_set_t s;
	uint32_t version = 0;
	entry_t extra;

	fill(&g_e[0], 1, RR_PB_VS_ACTIVE, V_A);

	rr_pb_blob_t b = blob_of(1, 2);

	fill(&extra, 2, RR_PB_VS_ACTIVE, V_AB);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, &extra.ver, &s, &g_diag) ==
	      RR_PB_PERR_OK);
	CHECK(s.slot_count == 2 && s.versions[1] == 2);
	CHECK(check(&s, uses_b, sizeof(uses_b), &version) == RR_PB_V_OK && version == 2);

	/* A field type change: COMPAT, the violation is about the extra version. */
	fill(&extra, 2, RR_PB_VS_ACTIVE, V_BAD_TYPE);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, &extra.ver, &s, &g_diag) ==
	      RR_PB_PERR_COMPAT);
	CHECK(s.table == NULL && s.slot_count == 0 && g_diag.version == 2);
	CHECK(g_diag.viol.count >= 1 && g_diag.viol.items[0].code == RR_PB_VIOL_FIELD_TYPE &&
	      g_diag.viol.items[0].number == 1);

	/* A syntax error: its code and the version number. */
	fill(&extra, 2, RR_PB_VS_ACTIVE, V_SYNTAX);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, &extra.ver, &s, &g_diag) ==
	      RR_PB_PERR_SYNTAX);
	CHECK(g_diag.err.code == RR_PB_PERR_SYNTAX && g_diag.version == 2 && s.table == NULL);

	/* A stored version that does not compile is named too. */
	fill(&g_e[0], 1, RR_PB_VS_ACTIVE, V_SYNTAX);
	b = blob_of(1, 2);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) ==
	      RR_PB_PERR_SYNTAX);
	CHECK(g_diag.version == 1);
	return 0;
}

static int test_limit_and_memory(void)
{
	rr_pb_set_t s;
	entry_t extra;

	for (size_t i = 0; i < RR_PB_MAX_VERSIONS; i++) {
		fill(&g_e[i], (uint32_t) i + 1u, RR_PB_VS_ACTIVE, V_A);
	}

	rr_pb_blob_t b = blob_of(RR_PB_MAX_VERSIONS, 100);

	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag) == RR_PB_PERR_OK);
	CHECK(s.slot_count == RR_PB_MAX_VERSIONS);

	/* One more accepted version is too many, but the same version in place of a retired one fits.
	 */
	fill(&extra, 99, RR_PB_VS_ACTIVE, V_A);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, &extra.ver, &s, &g_diag) ==
	      RR_PB_PERR_LIMIT);
	CHECK(g_diag.version == 99);
	g_e[0].ver.state = RR_PB_VS_RETIRED;
	b = blob_of(RR_PB_MAX_VERSIONS, 100);
	reset(0);
	CHECK(rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, &extra.ver, &s, &g_diag) ==
	      RR_PB_PERR_OK);

	/* A failed allocation in the out allocator gives NOMEM and no table. */
	fill(&g_e[0], 1, RR_PB_VS_ACTIVE, V_AB);
	b = blob_of(1, 2);

	for (size_t k = 1; k < 40; k++) {
		reset(k);

		rr_pb_perr_t rc = rr_pb_set_build(&g_out_alloc, &g_scratch_alloc, &b, NULL, &s, &g_diag);

		CHECK(rc == RR_PB_PERR_OK || rc == RR_PB_PERR_NOMEM);
		CHECK(rc == RR_PB_PERR_OK || s.table == NULL);
	}

	return 0;
}

int main(void)
{
	if (test_empty() != 0 || test_slots() != 0 || test_extra() != 0 ||
	    test_limit_and_memory() != 0) {
		return 1;
	}

	puts("ext_protobuf_set: ok");
	return 0;
}
