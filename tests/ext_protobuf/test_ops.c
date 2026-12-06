/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_blob.h"
#include "rr_protobuf_ops.h"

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

#define ARENA_BYTES (16u * 1024 * 1024)

static unsigned char g_mem[ARENA_BYTES];
static arena_t g_arena = {g_mem, ARENA_BYTES, 0, 0, 0};
static const rr_pb_alloc_t g_scratch = {&g_arena, arena_alloc};

/* The host as a fake: one blob and a version that moves with every stored blob. */
typedef struct {
	uint8_t *blob;
	size_t len;
	uint32_t version;
	int force;    /* a code that propose returns, 0 for none */
	int fail_get; /* blob_get returns RR_PB_BE_OTHER */
	int proposes;
	int released;
} store_t;

static store_t g_store;

static int fake_get(void *ctx, void **blob, size_t *len, uint32_t *version)
{
	store_t *s = ctx;

	if (s->fail_get != 0) {
		return RR_PB_BE_OTHER;
	}

	*len = s->len;
	*version = s->version;
	*blob = NULL;

	if (s->len != 0) {
		*blob = malloc(s->len);
		memcpy(*blob, s->blob, s->len);
	}

	return 0;
}

static int fake_propose(void *ctx, uint32_t expected, const void *blob, size_t len, uint32_t *nv)
{
	store_t *s = ctx;

	if (s->force != 0) {
		return s->force;
	}

	if (expected != s->version) {
		return RR_PB_BE_CONFLICT;
	}

	free(s->blob);
	s->blob = malloc(len);
	memcpy(s->blob, blob, len);
	s->len = len;
	s->proposes++;
	*nv = ++s->version;
	return 0;
}

static void fake_release(void *ctx, void *p)
{
	store_t *s = ctx;

	if (p != NULL) {
		s->released++;
	}

	free(p);
}

static const rr_pb_backend_t g_be = {&g_store, fake_get, fake_propose, fake_release};

static void reset_store(void)
{
	free(g_store.blob);
	memset(&g_store, 0, sizeof(g_store));
}

static uint8_t g_data[8192];
static char g_text[256];
static rr_pb_reply_t g_reply = {g_data, sizeof(g_data), 0, g_text, sizeof(g_text)};

#define HEAD "syntax = \"proto3\";\n"

static uint8_t g_req[4096];

static size_t bundle_of(const char *text)
{
	rr_pb_source_t f = {{"r.proto", 7}, {text, strlen(text)}};
	rr_pb_ver_t v = {0, 0, {"R", 1}, &f, 1};

	return rr_pb_bundle_encode(&v, g_req, sizeof(g_req));
}

static int reg(const char *text)
{
	size_t n = bundle_of(text);

	g_arena.used = 0;
	g_arena.calls = 0;
	return rr_pb_op_register(&g_be, &g_scratch, g_req, n, &g_reply);
}

static int by_number(int (*op)(const rr_pb_backend_t *, const rr_pb_alloc_t *, const uint8_t *,
                               size_t, rr_pb_reply_t *),
                     uint32_t number)
{
	uint8_t body[4] = {(uint8_t) number, (uint8_t) (number >> 8), 0, 0};

	g_arena.used = 0;
	g_arena.calls = 0;
	return op(&g_be, &g_scratch, body, 4, &g_reply);
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t) b[0] | ((uint32_t) b[1] << 8) | ((uint32_t) b[2] << 16) |
	       ((uint32_t) b[3] << 24);
}

static const char *const V_A = HEAD "message R { int32 a = 1; }\n";
static const char *const V_AB = HEAD "message R { int32 a = 1; string b = 2; }\n";
static const char *const V_STR = HEAD "message R { string a = 1; }\n";
static const char *const V_BAD = HEAD "message R { int32 a = ; }\n";

/* What the host holds now: the states of the versions, in order, as text. */
static int stored(char *out, size_t cap)
{
	rr_pb_blob_t b;

	g_arena.used = 0;
	CHECK(rr_pb_blob_decode(&g_scratch, g_store.blob, g_store.len, &b) == RR_PB_BLOB_OK);

	size_t n = 0;

	for (uint32_t i = 0; i < b.count && n + 4 < cap; i++) {
		out[n++] = (char) ('0' + b.versions[i].number % 10);
		out[n++] = ':';
		out[n++] = (char) ('0' + b.versions[i].state);
		out[n++] = ' ';
	}

	out[n] = '\0';
	return 0;
}

static int test_register(void)
{
	char state[128];

	reset_store();

	/* The first and a second version. */
	CHECK(reg(V_A) == RR_PB_OP_OK && g_reply.len == 4 && le32(g_data) == 1);
	CHECK(g_store.version == 1 && g_store.proposes == 1 && g_store.released == 0);
	CHECK(reg(V_AB) == RR_PB_OP_OK && le32(g_data) == 2 && g_store.version == 2);
	CHECK(stored(state, sizeof(state)) == 0 && strcmp(state, "1:0 2:0 ") == 0);

	/* A rule is broken: nothing is stored, and the text names the rule and the number. */
	CHECK(reg(V_STR) == RR_PB_OP_REFUSED && g_store.version == 2 && g_store.proposes == 2);
	CHECK(strstr(g_text, "not compatible") != NULL && strstr(g_text, "type of a field") != NULL);
	CHECK(strstr(g_text, "number 1 in R") != NULL);

	/* A schema that does not compile. */
	CHECK(reg(V_BAD) == RR_PB_OP_REFUSED && strstr(g_text, "the schema is refused") != NULL);
	CHECK(strstr(g_text, "line 2") != NULL);

	/* A request that is not a bundle. */
	g_arena.used = 0;
	CHECK(rr_pb_op_register(&g_be, &g_scratch, g_req, 3, &g_reply) == RR_PB_OP_BAD_REQUEST);
	CHECK(rr_pb_op_register(&g_be, &g_scratch, NULL, 0, &g_reply) == RR_PB_OP_BAD_REQUEST);

	/* The host says no. */
	g_store.force = RR_PB_BE_CONFLICT;
	CHECK(reg(V_AB) == RR_PB_OP_CONFLICT && strstr(g_text, "retry") != NULL);
	g_store.force = RR_PB_BE_BUSY;
	CHECK(reg(V_AB) == RR_PB_OP_CONFLICT);
	g_store.force = RR_PB_BE_NOT_LEADER;
	CHECK(reg(V_AB) == RR_PB_OP_NOT_LEADER);
	g_store.force = RR_PB_BE_TOO_BIG;
	CHECK(reg(V_AB) == RR_PB_OP_LIMIT);
	g_store.force = RR_PB_BE_OTHER;
	CHECK(reg(V_AB) == RR_PB_OP_INTERNAL);
	g_store.force = 0;
	g_store.fail_get = 1;
	CHECK(reg(V_AB) == RR_PB_OP_INTERNAL);
	g_store.fail_get = 0;

	/* A stored blob that does not decode is an internal error, not a crash. */
	g_store.blob[0] = 9;
	CHECK(reg(V_AB) == RR_PB_OP_INTERNAL && g_store.released >= 1);
	g_store.blob[0] = 1;
	return 0;
}

static int test_states(void)
{
	char state[128];

	reset_store();
	CHECK(reg(V_A) == RR_PB_OP_OK && reg(V_AB) == RR_PB_OP_OK);

	/* Deprecate, then again: the second changes nothing and stores nothing. */
	int before = g_store.proposes;

	CHECK(by_number(rr_pb_op_deprecate, 1) == RR_PB_OP_OK && g_store.proposes == before + 1);
	CHECK(stored(state, sizeof(state)) == 0 && strcmp(state, "1:1 2:0 ") == 0);
	CHECK(by_number(rr_pb_op_deprecate, 1) == RR_PB_OP_OK && g_store.proposes == before + 1);

	/* Retire, then again; a retired version cannot be deprecated. */
	CHECK(by_number(rr_pb_op_retire, 1) == RR_PB_OP_OK && g_store.proposes == before + 2);
	CHECK(by_number(rr_pb_op_retire, 1) == RR_PB_OP_OK && g_store.proposes == before + 2);
	CHECK(by_number(rr_pb_op_deprecate, 1) == RR_PB_OP_REFUSED &&
	      strstr(g_text, "cannot be restored") != NULL);
	CHECK(stored(state, sizeof(state)) == 0 && strcmp(state, "1:2 2:0 ") == 0);

	/* An unknown version, and a bad request. */
	CHECK(by_number(rr_pb_op_retire, 99) == RR_PB_OP_NO_VERSION);
	g_arena.used = 0;
	CHECK(rr_pb_op_retire(&g_be, &g_scratch, g_req, 3, &g_reply) == RR_PB_OP_BAD_REQUEST);

	/* A number is never used twice: retire the newest, and the next one is 3. */
	CHECK(by_number(rr_pb_op_retire, 2) == RR_PB_OP_OK);
	CHECK(reg(V_A) == RR_PB_OP_OK && le32(g_data) == 3);

	/* A conflict while a state changes. */
	g_store.force = RR_PB_BE_CONFLICT;
	CHECK(by_number(rr_pb_op_deprecate, 3) == RR_PB_OP_CONFLICT);
	g_store.force = 0;
	return 0;
}

static int test_show_list(void)
{
	rr_pb_ver_t v;

	reset_store();
	CHECK(reg(V_A) == RR_PB_OP_OK && reg(V_AB) == RR_PB_OP_OK);

	/* list: the count, then number and state of each version. */
	g_arena.used = 0;
	CHECK(rr_pb_op_list(&g_be, &g_scratch, NULL, 0, &g_reply) == RR_PB_OP_OK && g_reply.len == 20);
	CHECK(le32(g_data) == 2 && le32(g_data + 4) == 1 && g_data[8] == 0 && le32(g_data + 12) == 2);
	CHECK(rr_pb_op_list(&g_be, &g_scratch, g_req, 1, &g_reply) == RR_PB_OP_BAD_REQUEST);

	/* show 0 is the newest accepted version; show N is that version with its state. */
	CHECK(by_number(rr_pb_op_show, 0) == RR_PB_OP_OK && le32(g_data) == 2 && g_data[4] == 0);
	g_arena.used = 0;
	CHECK(rr_pb_bundle_decode(&g_scratch, g_data + 8, g_reply.len - 8, &v) == RR_PB_BLOB_OK);
	CHECK(v.file_count == 1 && v.files[0].text.len == strlen(V_AB) &&
	      memcmp(v.files[0].text.text, V_AB, v.files[0].text.len) == 0);
	CHECK(by_number(rr_pb_op_retire, 2) == RR_PB_OP_OK);
	CHECK(by_number(rr_pb_op_show, 0) == RR_PB_OP_OK && le32(g_data) == 1);

	/* A retired version can still be shown. All retired: show 0 has nothing. */
	CHECK(by_number(rr_pb_op_show, 2) == RR_PB_OP_OK && g_data[4] == RR_PB_VS_RETIRED);
	CHECK(by_number(rr_pb_op_retire, 1) == RR_PB_OP_OK);
	CHECK(by_number(rr_pb_op_show, 0) == RR_PB_OP_NO_VERSION);
	CHECK(by_number(rr_pb_op_show, 99) == RR_PB_OP_NO_VERSION);

	/* An empty topic lists nothing. */
	reset_store();
	g_arena.used = 0;
	CHECK(rr_pb_op_list(&g_be, &g_scratch, NULL, 0, &g_reply) == RR_PB_OP_OK && g_reply.len == 4);
	CHECK(le32(g_data) == 0 && by_number(rr_pb_op_show, 0) == RR_PB_OP_NO_VERSION);

	/* A reply buffer that is too small. */
	CHECK(reg(V_A) == RR_PB_OP_OK);

	rr_pb_reply_t tiny = {g_data, 6, 0, g_text, sizeof(g_text)};
	uint8_t body[4] = {1, 0, 0, 0};

	g_arena.used = 0;
	CHECK(rr_pb_op_show(&g_be, &g_scratch, body, 4, &tiny) == RR_PB_OP_LIMIT);
	return 0;
}

static int test_limits_and_memory(void)
{
	reset_store();

	for (int i = 0; i < 16; i++) {
		CHECK(reg(V_A) == RR_PB_OP_OK);
	}

	/* The 17th accepted version is refused, and retiring one makes room. */
	CHECK(reg(V_A) == RR_PB_OP_LIMIT && strstr(g_text, "retire one first") != NULL);
	CHECK(by_number(rr_pb_op_retire, 1) == RR_PB_OP_OK && reg(V_A) == RR_PB_OP_OK);
	CHECK(le32(g_data) == 17);

	/* A failed allocation at any point gives an error, never a crash or a half change. */
	reset_store();
	CHECK(reg(V_A) == RR_PB_OP_OK);

	uint32_t version = g_store.version;

	for (size_t k = 1; k < 60; k++) {
		size_t n = bundle_of(V_AB);

		g_arena.used = 0;
		g_arena.calls = 0;
		g_arena.fail_at = k;

		int rc = rr_pb_op_register(&g_be, &g_scratch, g_req, n, &g_reply);

		g_arena.fail_at = 0;
		CHECK(rc == RR_PB_OP_OK || rc == RR_PB_OP_INTERNAL || rc == RR_PB_OP_BAD_REQUEST ||
		      rc == RR_PB_OP_LIMIT);

		if (rc != RR_PB_OP_OK) {
			CHECK(g_store.version == version);
		} else {
			version = g_store.version;
		}
	}

	return 0;
}

static int test_purge(void)
{
	reset_store();
	CHECK(reg(V_A) == RR_PB_OP_OK && reg(V_AB) == RR_PB_OP_OK);

	/* Only a retired version can be purged. */
	CHECK(by_number(rr_pb_op_purge, 1) == RR_PB_OP_REFUSED && strstr(g_text, "retired") != NULL);
	CHECK(by_number(rr_pb_op_purge, 99) == RR_PB_OP_NO_VERSION);
	CHECK(rr_pb_op_purge(&g_be, &g_scratch, g_req, 3, &g_reply) == RR_PB_OP_BAD_REQUEST);

	size_t before = g_store.len;
	int proposes = g_store.proposes;

	CHECK(by_number(rr_pb_op_retire, 1) == RR_PB_OP_OK);
	CHECK(by_number(rr_pb_op_purge, 1) == RR_PB_OP_OK && g_store.proposes == proposes + 2);
	CHECK(g_store.len < before);

	/* A second purge does nothing. The number stays used, listed as retired, and has no text. */
	CHECK(by_number(rr_pb_op_purge, 1) == RR_PB_OP_OK && g_store.proposes == proposes + 2);
	CHECK(by_number(rr_pb_op_show, 1) == RR_PB_OP_NO_VERSION);
	g_arena.used = 0;
	CHECK(rr_pb_op_list(&g_be, &g_scratch, NULL, 0, &g_reply) == RR_PB_OP_OK && g_reply.len == 20);
	CHECK(le32(g_data) == 2 && g_data[8] == RR_PB_VS_RETIRED);
	CHECK(by_number(rr_pb_op_deprecate, 1) == RR_PB_OP_REFUSED);
	CHECK(reg(V_AB) == RR_PB_OP_OK && le32(g_data) == 3);
	return 0;
}

int main(void)
{
	int rc = test_purge() != 0 || test_register() != 0 || test_states() != 0 ||
	         test_show_list() != 0 || test_limits_and_memory() != 0;

	reset_store();

	if (rc == 0) {
		puts("ext_protobuf_ops: ok");
	}

	return rc;
}
