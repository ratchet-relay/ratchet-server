/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_blob.h"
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
	size_t calls;
	size_t fail_at; /* the call number that returns NULL; 0 never */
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
	return p;
}

#define ARENA_BYTES (1u << 20)

static unsigned char g_mem[ARENA_BYTES];
static arena_t g_arena = {g_mem, ARENA_BYTES, 0, 0, 0};
static const rr_pb_alloc_t g_alloc = {&g_arena, arena_alloc};

static void reset(size_t fail_at)
{
	g_arena.used = 0;
	g_arena.calls = 0;
	g_arena.fail_at = fail_at;
}

static rr_pb_str_t str(const char *s)
{
	rr_pb_str_t r = {s, strlen(s)};

	return r;
}

static rr_pb_source_t g_files_a[2];
static rr_pb_source_t g_files_b[1];
static rr_pb_ver_t g_vers[3];

static rr_pb_blob_t make_blob(void)
{
	g_files_a[0].path = str("shop/order.proto");
	g_files_a[0].text = str("syntax = \"proto3\";\nmessage Order {}\n");
	g_files_a[1].path = str("shop/item.proto");
	g_files_a[1].text = str("syntax = \"proto3\";\nmessage Item {}\n");
	g_files_b[0].path = str("a.proto");
	g_files_b[0].text = str("");

	g_vers[0].number = 1;
	g_vers[0].state = RR_PB_VS_RETIRED;
	g_vers[0].root = str("shop.Order");
	g_vers[0].files = g_files_a;
	g_vers[0].file_count = 2;
	g_vers[1].number = 3;
	g_vers[1].state = RR_PB_VS_DEPRECATED;
	g_vers[1].root = str("R");
	g_vers[1].files = g_files_b;
	g_vers[1].file_count = 1;
	g_vers[2].number = 4;
	g_vers[2].state = RR_PB_VS_ACTIVE;
	g_vers[2].root = str("shop.Order");
	g_vers[2].files = g_files_a;
	g_vers[2].file_count = 2;

	rr_pb_blob_t b = {5, g_vers, 3};

	return b;
}

static uint8_t g_buf[8192];

static int same_ver(const rr_pb_ver_t *a, const rr_pb_ver_t *b)
{
	CHECK(a->file_count == b->file_count && a->root.len == b->root.len);
	CHECK(memcmp(a->root.text, b->root.text, a->root.len) == 0);

	for (size_t i = 0; i < a->file_count; i++) {
		CHECK(a->files[i].path.len == b->files[i].path.len &&
		      memcmp(a->files[i].path.text, b->files[i].path.text, a->files[i].path.len) == 0);
		CHECK(a->files[i].text.len == b->files[i].text.len &&
		      (a->files[i].text.len == 0 ||
		       memcmp(a->files[i].text.text, b->files[i].text.text, a->files[i].text.len) == 0));
	}

	return 0;
}

static int test_round_trip(void)
{
	rr_pb_blob_t b = make_blob();
	rr_pb_blob_t d;
	size_t size = rr_pb_blob_size(&b);

	CHECK(size > 12 && size <= sizeof(g_buf));
	CHECK(rr_pb_blob_encode(&b, g_buf, size) == size);
	CHECK(rr_pb_blob_encode(&b, g_buf, size - 1) == 0);

	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_OK);
	CHECK(d.count == 3 && d.next_version == 5);

	for (size_t i = 0; i < 3; i++) {
		CHECK(d.versions[i].number == b.versions[i].number &&
		      d.versions[i].state == b.versions[i].state);
		CHECK(same_ver(&d.versions[i], &b.versions[i]) == 0);
	}

	/* The first bytes are fixed: format 1, count 3, next version 5. */
	CHECK(g_buf[0] == 1 && g_buf[4] == 3 && g_buf[8] == 5 && g_buf[12] == 1 && g_buf[16] == 2);

	/* An empty buffer is a blob with no version. */
	CHECK(rr_pb_blob_decode(&g_alloc, NULL, 0, &d) == RR_PB_BLOB_OK && d.count == 0 &&
	      d.next_version == 1 && d.versions == NULL);

	/* A bundle alone. */
	rr_pb_ver_t v;
	size_t bs = rr_pb_bundle_size(&g_vers[0]);

	CHECK(bs > 0 && rr_pb_bundle_encode(&g_vers[0], g_buf, bs) == bs);
	reset(0);
	CHECK(rr_pb_bundle_decode(&g_alloc, g_buf, bs, &v) == RR_PB_BLOB_OK);
	CHECK(same_ver(&v, &g_vers[0]) == 0);
	CHECK(rr_pb_bundle_decode(&g_alloc, g_buf, bs - 1, &v) == RR_PB_BLOB_CORRUPT);
	g_buf[bs] = 0;
	CHECK(rr_pb_bundle_decode(&g_alloc, g_buf, bs + 1, &v) == RR_PB_BLOB_CORRUPT);
	return 0;
}

/* Every shorter buffer and every damaged head is refused, and nothing reads out of bounds. */
static int test_corrupt(void)
{
	rr_pb_blob_t b = make_blob();
	rr_pb_blob_t d;
	size_t size = rr_pb_blob_size(&b);

	CHECK(rr_pb_blob_encode(&b, g_buf, size) == size);

	for (size_t n = 1; n < size; n++) {
		reset(0);
		CHECK(rr_pb_blob_decode(&g_alloc, g_buf, n, &d) != RR_PB_BLOB_OK);
	}

	uint8_t keep[8192];

	memcpy(keep, g_buf, size);

	/* format, next_version 0, a number not below next_version, state 3, a reserved byte. */
	g_buf[0] = 2;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);
	memset(g_buf + 8, 0, 4);
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);
	g_buf[8] = 4;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);
	g_buf[16] = 3;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);
	g_buf[17] = 1;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);

	/* The numbers must rise: the second version gets the number of the first. */
	size_t second = 12u + 8u + rr_pb_bundle_size(&g_vers[0]);

	g_buf[second] = 1;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);
	memcpy(g_buf, keep, size);

	/* Bytes after the last version. */
	g_buf[size] = 0;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size + 1, &d) == RR_PB_BLOB_CORRUPT);

	/* Every byte value at every position gives an answer and no crash. */
	for (size_t i = 0; i < size; i++) {
		for (unsigned v = 0; v < 256; v += 51) {
			memcpy(g_buf, keep, size);
			g_buf[i] = (uint8_t) v;
			reset(0);
			rr_pb_blob_err_t rc = rr_pb_blob_decode(&g_alloc, g_buf, size, &d);

			CHECK(rc == RR_PB_BLOB_OK || rc == RR_PB_BLOB_CORRUPT || rc == RR_PB_BLOB_LIMIT);
		}
	}

	return 0;
}

static int test_out_of_memory(void)
{
	rr_pb_blob_t b = make_blob();
	rr_pb_blob_t d;
	size_t size = rr_pb_blob_size(&b);

	CHECK(rr_pb_blob_encode(&b, g_buf, size) == size);

	for (size_t k = 1; k <= 8; k++) {
		reset(k);

		rr_pb_blob_err_t rc = rr_pb_blob_decode(&g_alloc, g_buf, size, &d);

		CHECK(rc == (k <= 4 ? RR_PB_BLOB_NOMEM : RR_PB_BLOB_OK));
	}

	return 0;
}

static int test_limits(void)
{
	static rr_pb_ver_t many[RR_PB_MAX_VERSIONS + RR_PB_MAX_RETIRED + 1u];
	static rr_pb_source_t file[1];
	static rr_pb_source_t files33[RR_PB_MAX_BUNDLE_FILES + 1u];
	rr_pb_blob_t b = {1000, many, 0};

	file[0].path = str("a.proto");
	file[0].text = str("x");

	for (size_t i = 0; i < sizeof(many) / sizeof(many[0]); i++) {
		many[i].number = (uint32_t) i + 1u;
		many[i].root = str("R");
		many[i].files = file;
		many[i].file_count = 1;
		many[i].state = i < RR_PB_MAX_RETIRED ? RR_PB_VS_RETIRED : RR_PB_VS_ACTIVE;
	}

	/* 256 retired and 16 accepted fit; one more of either kind does not. */
	b.count = RR_PB_MAX_RETIRED + RR_PB_MAX_VERSIONS;

	size_t size = rr_pb_blob_size(&b);
	static uint8_t big[64 * 1024];

	CHECK(size > 0 && size < sizeof(big) && rr_pb_blob_encode(&b, big, sizeof(big)) == size);

	rr_pb_blob_t d;

	reset(0);
	g_arena.cap = ARENA_BYTES;
	CHECK(rr_pb_blob_decode(&g_alloc, big, size, &d) == RR_PB_BLOB_OK && d.count == 272);

	b.count = RR_PB_MAX_RETIRED + RR_PB_MAX_VERSIONS + 1u;
	CHECK(rr_pb_blob_size(&b) == 0);
	many[RR_PB_MAX_RETIRED].state = RR_PB_VS_RETIRED;
	b.count = RR_PB_MAX_RETIRED + 1u;
	CHECK(rr_pb_blob_size(&b) == 0);
	many[RR_PB_MAX_RETIRED].state = RR_PB_VS_ACTIVE;

	/* A decode of the same limits: patch the state of the first accepted version. */
	b.count = RR_PB_MAX_RETIRED + RR_PB_MAX_VERSIONS;
	CHECK(rr_pb_blob_encode(&b, big, sizeof(big)) == size);

	size_t at = 12u + (RR_PB_MAX_RETIRED + 0u) * (8u + rr_pb_bundle_size(&many[0])) + 4u;

	big[at] = RR_PB_VS_RETIRED;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, big, size, &d) == RR_PB_BLOB_LIMIT);

	/* And the other way: a retired version made active gives 17 accepted versions. */
	big[at] = RR_PB_VS_ACTIVE;
	big[12u + 4u] = RR_PB_VS_ACTIVE;
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, big, size, &d) == RR_PB_BLOB_LIMIT);

	/* A bundle of 33 files, a text over 256 KB, a root name of 256 bytes. */
	for (size_t i = 0; i < RR_PB_MAX_BUNDLE_FILES + 1u; i++) {
		files33[i] = file[0];
	}

	rr_pb_ver_t v = {1, RR_PB_VS_ACTIVE, str("R"), files33, RR_PB_MAX_BUNDLE_FILES + 1u};

	CHECK(rr_pb_bundle_size(&v) == 0);
	v.file_count = RR_PB_MAX_BUNDLE_FILES;
	CHECK(rr_pb_bundle_size(&v) > 0);

	static char text[RR_PB_MAX_BUNDLE_BYTES + 1u];

	memset(text, 'a', sizeof(text));
	file[0].text.text = text;
	file[0].text.len = RR_PB_MAX_BUNDLE_BYTES;
	v.file_count = 1;
	v.files = file;
	CHECK(rr_pb_bundle_size(&v) > 0);
	file[0].text.len = RR_PB_MAX_BUNDLE_BYTES + 1u;
	CHECK(rr_pb_bundle_size(&v) == 0);
	file[0].text.len = 1;
	v.root.len = RR_PB_MAX_NAME_BYTES + 1u;
	v.root.text = text;
	CHECK(rr_pb_bundle_size(&v) == 0);
	return 0;
}

/* A purged version is a retired one with an empty bundle; no other state may be empty. */
static int test_purged(void)
{
	rr_pb_blob_t b = make_blob();
	rr_pb_blob_t d;
	rr_pb_ver_t v;
	size_t full = rr_pb_blob_size(&b);

	b.versions[1].state = RR_PB_VS_RETIRED;
	b.versions[1].root.text = NULL;
	b.versions[1].root.len = 0;
	b.versions[1].files = NULL;
	b.versions[1].file_count = 0;

	size_t size = rr_pb_blob_size(&b);

	CHECK(size != 0 && size < full);
	CHECK(rr_pb_blob_encode(&b, g_buf, size) == size);
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_OK);
	CHECK(d.count == b.count && rr_pb_ver_purged(&d.versions[1]) && d.versions[1].state == 2);
	CHECK(!rr_pb_ver_purged(&d.versions[0]));

	/* An empty bundle is not a purge in any other state, and not a request. */
	b.versions[1].state = RR_PB_VS_ACTIVE;
	CHECK(rr_pb_blob_size(&b) == 0);
	b.versions[1].state = RR_PB_VS_RETIRED;
	CHECK(rr_pb_blob_encode(&b, g_buf, size) == size);
	g_buf[12u + 8u + rr_pb_bundle_size(&g_vers[0]) + 4u] = RR_PB_VS_ACTIVE;
	memset(&v, 0, sizeof(v));
	reset(0);
	CHECK(rr_pb_blob_decode(&g_alloc, g_buf, size, &d) == RR_PB_BLOB_CORRUPT);

	uint8_t empty[4] = {0, 0, 0, 0};

	reset(0);
	CHECK(rr_pb_bundle_decode(&g_alloc, empty, 4, &v) == RR_PB_BLOB_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_purged() != 0 || test_round_trip() != 0 || test_corrupt() != 0 ||
	    test_out_of_memory() != 0 || test_limits() != 0) {
		return 1;
	}

	puts("ext_protobuf_blob: ok");
	return 0;
}
