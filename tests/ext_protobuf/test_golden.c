/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_limits.h"
#include "rr_protobuf_union.h"
#include "rr_protobuf_validate.h"

/* Reads the files that gen_ratchet_proto_verdicts.py wrote. It runs nothing else. */

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ARENA_BYTES (1024u * 1024)
#define LINE_BYTES (1u << 16)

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

static const char *const code_names[] = {
    "OK",    "MALFORMED",         "UNKNOWN_FIELD", "WIRE_TYPE", "UNKNOWN_ENUM", "UTF8",
    "RANGE", "REPEATED_SINGULAR", "ONEOF",         "DEPTH",     "NO_VERSION"};

static const char *const perr_names[] = {"OK",         "LEX",       "SYNTAX", "UNSUPPORTED",
                                         "LIMIT",      "NUMBER",    "NOMEM",  "IMPORT",
                                         "UNRESOLVED", "DUPLICATE", "SCHEMA"};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int name_index(const char *const *names, size_t n, const char *s)
{
	for (size_t i = 0; i < n; i++) {
		if (strcmp(names[i], s) == 0) {
			return (int) i;
		}
	}

	return -1;
}

static char *read_file(const char *name, char *buf, size_t cap, size_t *len)
{
	char path[1024];

	(void) snprintf(path, sizeof(path), "%s/%s", EXT_PB_TESTDATA, name);

	FILE *fh = fopen(path, "rb");

	if (fh == NULL) {
		fprintf(stderr, "cannot open %s\n", path);
		return NULL;
	}

	size_t n = fread(buf, 1, cap - 1, fh);
	fclose(fh);

	if (n == cap - 1) {
		return NULL;
	}

	buf[n] = '\0';
	*len = n;
	return buf;
}

static char *next_tok(char **p)
{
	char *s = *p;

	while (*s == ' ') {
		s++;
	}

	if (*s == '\0') {
		return NULL;
	}

	char *e = s;

	while (*e != '\0' && *e != ' ') {
		e++;
	}

	if (*e != '\0') {
		*e++ = '\0';
	}

	*p = e;
	return s;
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}

	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}

	return -1;
}

static int decode_hex(const char *hex, uint8_t *out, size_t cap, size_t *n)
{
	*n = 0;

	if (strcmp(hex, "-") == 0) {
		return 0;
	}

	size_t len = strlen(hex);

	if (len % 2 != 0 || len / 2 > cap) {
		return -1;
	}

	for (size_t i = 0; i < len; i += 2) {
		int hi = hex_val(hex[i]);
		int lo = hex_val(hex[i + 1]);

		if (hi < 0 || lo < 0) {
			return -1;
		}

		out[i / 2] = (uint8_t) (hi * 16 + lo);
	}

	*n = len / 2;
	return 0;
}

static char g_all[1u << 20];
static char g_text[1u << 16];
static unsigned char g_scratch_mem[ARENA_BYTES];
static unsigned char g_out_mem[ARENA_BYTES];

#define MULTI_MAX 4u
#define VERSION_TEXT_BYTES 4096u
#define VERSION_OUT_BYTES (256u * 1024)

static char g_vtext[MULTI_MAX][VERSION_TEXT_BYTES];
static unsigned char g_vout[MULTI_MAX][VERSION_OUT_BYTES];

static rr_pb_perr_t compile_file(const char *file, const char *root, char *textbuf, size_t textcap,
                                 unsigned char *outmem, size_t outcap, rr_pb_schema_t **s)
{
	size_t len = 0;
	char *text = read_file(file, textbuf, textcap, &len);
	arena_t sc = {g_scratch_mem, ARENA_BYTES, 0};
	arena_t out = {outmem, outcap, 0};
	rr_pb_alloc_t scratch = {&sc, arena_alloc};
	rr_pb_alloc_t outa = {&out, arena_alloc};
	rr_pb_source_t src;
	rr_pb_bundle_t b;
	rr_pb_error_t err;

	if (text == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	src.path.text = file;
	src.path.len = strlen(file);
	src.text.text = text;
	src.text.len = len;
	b.files = &src;
	b.count = 1;
	b.root_file = 0;
	b.root_message.text = root;
	b.root_message.len = strlen(root);
	return rr_pb_compile(&scratch, &outa, &b, s, &err);
}

static int test_golden(void)
{
	size_t len;
	char *all = read_file("verdicts.txt", g_all, sizeof(g_all), &len);
	rr_pb_vtable_t *vt = NULL;
	size_t cases = 0;
	size_t schemas = 0;
	size_t rejects = 0;
	size_t bad = 0;
	size_t mcases = 0;
	size_t nver = 0;
	const rr_pb_schema_t *vers[MULTI_MAX];
	rr_pb_vtable_t *mvt = NULL;
	static uint8_t data[LINE_BYTES];

	CHECK(all != NULL);

	for (char *line = strtok(all, "\n"); line != NULL; line = strtok(NULL, "\n")) {
		char *p = line;
		char *kind = next_tok(&p);

		if (kind == NULL || kind[0] == '#') {
			continue;
		}

		if (strcmp(kind, "multi") == 0) {
			nver = 0;
			mvt = NULL;
			continue;
		}

		if (strcmp(kind, "version") == 0) {
			char *file = next_tok(&p);
			char *root = next_tok(&p);
			rr_pb_schema_t *s = NULL;

			CHECK(file != NULL && root != NULL && nver < MULTI_MAX && mvt == NULL);
			CHECK(compile_file(file, root, g_vtext[nver], VERSION_TEXT_BYTES, g_vout[nver],
			                   VERSION_OUT_BYTES, &s) == RR_PB_PERR_OK);
			vers[nver++] = s;
			continue;
		}

		if (strcmp(kind, "mcase") == 0) {
			char *label = next_tok(&p);
			char *res = next_tok(&p);
			char *hex = next_tok(&p);
			size_t n;

			CHECK(label != NULL && res != NULL && hex != NULL && nver > 0);

			if (mvt == NULL) {
				arena_t mo = {g_out_mem, ARENA_BYTES, 0};
				rr_pb_alloc_t ma = {&mo, arena_alloc};
				arena_t ms = {g_scratch_mem, ARENA_BYTES, 0};
				rr_pb_alloc_t msa = {&ms, arena_alloc};

				CHECK(rr_pb_vtable_merge(&ma, &msa, vers, nver, &mvt, NULL) == RR_PB_PERR_OK);
			}

			CHECK(decode_hex(hex, data, sizeof(data), &n) == 0);

			rr_pb_verdict_t v;
			rr_pb_vcode_t got = rr_pb_validate(mvt, data, n, &v);
			int accepted = res[0] != '-';

			if ((got == RR_PB_V_OK) != accepted ||
			    (accepted && v.version != (uint8_t) strtoul(res, NULL, 10))) {
				fprintf(stderr, "FAIL mcase %s: got %s version %u, want %s\n", label,
				        code_names[got], (unsigned) v.version, res);
				return 1;
			}

			mcases++;
			continue;
		}

		if (strcmp(kind, "schema") == 0 || strcmp(kind, "reject") == 0) {
			char *file = next_tok(&p);
			char *root = next_tok(&p);
			rr_pb_schema_t *s = NULL;

			CHECK(file != NULL && root != NULL);

			rr_pb_perr_t rc =
			    compile_file(file, root, g_text, sizeof(g_text), g_out_mem, ARENA_BYTES, &s);

			if (kind[0] == 's') {
				CHECK(rc == RR_PB_PERR_OK);

				arena_t vo = {g_out_mem + ARENA_BYTES / 2, ARENA_BYTES / 2, 0};
				rr_pb_alloc_t va = {&vo, arena_alloc};
				arena_t sv = {g_scratch_mem, ARENA_BYTES, 0};
				rr_pb_alloc_t sva = {&sv, arena_alloc};

				CHECK(rr_pb_vtable_build(&va, &sva, s, &vt) == RR_PB_PERR_OK);
				schemas++;
			} else {
				char *want = next_tok(&p);

				CHECK(want != NULL);

				if ((int) rc != name_index(perr_names, COUNT(perr_names), want)) {
					fprintf(stderr, "FAIL reject %s: got %s want %s\n", file,
					        rc < COUNT(perr_names) ? perr_names[rc] : "?", want);
					bad++;
				}

				rejects++;
			}

			continue;
		}

		CHECK(strcmp(kind, "case") == 0 && vt != NULL);

		char *label = next_tok(&p);
		char *code = next_tok(&p);
		char *field = next_tok(&p);
		char *path = next_tok(&p);
		char *hex = next_tok(&p);
		size_t n;

		CHECK(label != NULL && code != NULL && field != NULL && path != NULL && hex != NULL);
		CHECK(decode_hex(hex, data, sizeof(data), &n) == 0);

		rr_pb_verdict_t v;
		rr_pb_vcode_t got = rr_pb_validate(vt, data, n, &v);
		int want = name_index(code_names, COUNT(code_names), code);
		char gotpath[128] = "-";
		size_t at = 0;

		for (unsigned i = 0; i < v.depth; i++) {
			at += (size_t) snprintf(gotpath + at, sizeof(gotpath) - at, i ? ",%u" : "%u",
			                        (unsigned) v.path[i]);
		}

		if ((int) got != want || v.field != (uint32_t) strtoul(field, NULL, 10) ||
		    strcmp(gotpath, path) != 0) {
			fprintf(stderr, "FAIL case %s: got %s field %u path %s, want %s field %s path %s\n",
			        label, code_names[got], (unsigned) v.field, gotpath, code, field, path);
			return 1;
		}

		cases++;
	}

	CHECK(bad == 0);
	CHECK(schemas == 4 && rejects >= 10 && cases > 1000 && mcases > 200);
	printf("golden: %zu schemas, %zu cases, %zu multi cases, %zu rejects\n", schemas, cases, mcases,
	       rejects);
	return 0;
}

static int test_limits(void)
{
	static const struct {
		const char *name;
		unsigned long value;
	} want[] = {
	    {"MAX_FIELD_NUMBER", RR_PB_MAX_FIELD_NUMBER},
	    {"MAX_FIELDS", RR_PB_MAX_FIELDS},
	    {"MAX_ONEOFS", RR_PB_MAX_ONEOFS},
	    {"MAX_ENUM_VALUES", RR_PB_MAX_ENUM_VALUES},
	    {"MAX_ENUM_NUMBER", RR_PB_MAX_ENUM_NUMBER},
	    {"MAX_NEST", RR_PB_MAX_NEST},
	    {"MAX_MESSAGES", RR_PB_MAX_MESSAGES},
	    {"MAX_ENUMS", RR_PB_MAX_ENUMS},
	    {"MAX_BUNDLE_FILES", RR_PB_MAX_BUNDLE_FILES},
	    {"MAX_BUNDLE_BYTES", RR_PB_MAX_BUNDLE_BYTES},
	    {"MAX_NAME_BYTES", RR_PB_MAX_NAME_BYTES},
	    {"MAX_NAME_PARTS", RR_PB_MAX_NAME_PARTS},
	    {"MAX_VERSIONS", RR_PB_MAX_VERSIONS},
	};
	size_t len;
	char *all = read_file("limits", g_all, sizeof(g_all), &len);
	size_t found = 0;

	CHECK(all != NULL);

	for (char *line = strtok(all, "\n"); line != NULL; line = strtok(NULL, "\n")) {
		char *p = line;
		char *name = next_tok(&p);
		char *value = next_tok(&p);
		size_t i = 0;

		CHECK(name != NULL && value != NULL);

		while (i < COUNT(want) && strcmp(want[i].name, name) != 0) {
			i++;
		}

		if (i == COUNT(want) || want[i].value != strtoul(value, NULL, 10)) {
			fprintf(stderr, "FAIL limit %s = %s does not match the header\n", name, value);
			return 1;
		}

		found++;
	}

	CHECK(found == COUNT(want));
	return 0;
}

int main(void)
{
	CHECK(test_limits() == 0);
	CHECK(test_golden() == 0);
	printf("ext_protobuf_golden ok\n");
	return 0;
}
