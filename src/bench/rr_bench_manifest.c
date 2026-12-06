/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define TEXT_MAX 2048u

rr_status_t bench_manifest_write(const bench_manifest_t *m)
{
	const bench_fixture_t *f = &m->f;
	char path[RR_PATH_MAX];
	char tmp[RR_PATH_MAX];
	char text[TEXT_MAX];
	rr_file_t file = {.fd = -1};
	int n = snprintf(text, sizeof(text),
	                 "# Written by rr_bench make-fixture. Sizes are in bytes.\n"
	                 "[fixture]\n"
	                 "version = %u\n"
	                 "topic = %s\n"
	                 "topic_id = %" PRIu32 "\n"
	                 "messages = %" PRIu64 "\n"
	                 "seed = %" PRIu64 "\n"
	                 "message_size = %" PRIu32 "\n"
	                 "partitions = %" PRIu32 "\n"
	                 "segment_size = %" PRIu64 "\n"
	                 "batch = %" PRIu32 "\n"
	                 "encryption = %s\n",
	                 BENCH_FIXTURE_VERSION, BENCH_FIXTURE_TOPIC, m->topic_id, m->messages, f->seed,
	                 f->message_bytes, f->partitions, f->segment_bytes, f->batch,
	                 f->encryption ? "on" : "off");
	rr_status_t st = n > 0 && (size_t) n < sizeof(text) ? RR_OK : RR_ERR_INVALID;

	if (st == RR_OK) {
		st = bench_join(path, sizeof(path), f->dir, BENCH_FIXTURE_MANIFEST);
	}

	if (st == RR_OK) {
		st = bench_join(tmp, sizeof(tmp), f->dir, BENCH_FIXTURE_MANIFEST ".tmp");
	}

	if (st == RR_OK) {
		st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &file);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&file, text, (size_t) n, 0);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&file);
	}

	rr_file_close(&file);

	if (st == RR_OK) {
		st = rr_file_rename(tmp, path);
	}

	return st == RR_OK ? rr_dir_sync(f->dir) : st;
}

enum {
	KEY_VERSION,
	KEY_TOPIC,
	KEY_TOPIC_ID,
	KEY_MESSAGES,
	KEY_SEED,
	KEY_MESSAGE_SIZE,
	KEY_PARTITIONS,
	KEY_SEGMENT_SIZE,
	KEY_BATCH,
	KEY_ENCRYPTION,
	KEY_COUNT
};

static const char *const key_names[KEY_COUNT] = {
    "version",      "topic",      "topic_id",     "messages", "seed",
    "message_size", "partitions", "segment_size", "batch",    "encryption"};

static int parse_u64(const char *s, uint64_t *out)
{
	uint64_t v = 0;

	if (*s == '\0') {
		return -1;
	}

	for (; *s != '\0'; s++) {
		if (*s < '0' || *s > '9' || v > (UINT64_MAX - (uint64_t) (*s - '0')) / 10u) {
			return -1;
		}

		v = v * 10u + (uint64_t) (*s - '0');
	}

	*out = v;
	return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
	uint64_t v = 0;

	if (parse_u64(s, &v) != 0 || v > UINT32_MAX) {
		return -1;
	}

	*out = (uint32_t) v;
	return 0;
}

static int take(bench_manifest_t *m, int key, const char *value)
{
	bench_fixture_t *f = &m->f;
	uint64_t version = 0;

	switch (key) {
		case KEY_VERSION:
			return parse_u64(value, &version) == 0 && version == BENCH_FIXTURE_VERSION ? 0 : -1;
		case KEY_TOPIC:
			return strcmp(value, BENCH_FIXTURE_TOPIC) == 0 ? 0 : -1;
		case KEY_TOPIC_ID:
			return parse_u32(value, &m->topic_id);
		case KEY_MESSAGES:
			return parse_u64(value, &m->messages);
		case KEY_SEED:
			return parse_u64(value, &f->seed);
		case KEY_MESSAGE_SIZE:
			return parse_u32(value, &f->message_bytes);
		case KEY_PARTITIONS:
			return parse_u32(value, &f->partitions);
		case KEY_SEGMENT_SIZE:
			return parse_u64(value, &f->segment_bytes);
		case KEY_BATCH:
			return parse_u32(value, &f->batch);
		default:
			f->encryption = strcmp(value, "on") == 0;
			return f->encryption || strcmp(value, "off") == 0 ? 0 : -1;
	}
}

/* One line without its newline. *seen marks the keys found so far. */
static int parse_line(bench_manifest_t *m, char *line, bool *section, unsigned *seen)
{
	if (line[0] == '\0' || line[0] == '#') {
		return 0;
	}

	if (strcmp(line, "[fixture]") == 0 && !*section) {
		*section = true;
		return 0;
	}

	char *eq = strstr(line, " = ");

	if (!*section || eq == NULL) {
		return -1;
	}

	*eq = '\0';

	for (int k = 0; k < KEY_COUNT; k++) {
		if (strcmp(line, key_names[k]) == 0 && (*seen & (1u << k)) == 0) {
			*seen |= 1u << k;
			return take(m, k, eq + 3);
		}
	}

	return -1;
}

static rr_status_t read_text(const char *path, char *text, size_t cap, size_t *len)
{
	rr_file_t file = {.fd = -1};
	uint64_t size = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &file);

	if (st == RR_OK) {
		st = rr_file_size(&file, &size);
	}

	if (st == RR_OK && size >= cap) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&file, text, (size_t) size, 0, len);
	}

	rr_file_close(&file);
	return st;
}

rr_status_t bench_manifest_load(const char *dir, bench_manifest_t *m)
{
	char path[RR_PATH_MAX];
	char text[TEXT_MAX];
	size_t len = 0;
	rr_status_t st = bench_join(path, sizeof(path), dir, BENCH_FIXTURE_MANIFEST);

	if (st == RR_OK) {
		st = read_text(path, text, sizeof(text), &len);
	}

	if (st == RR_ERR_NOT_FOUND) {
		fprintf(stderr, "rr_bench: no %s: the folder is not a complete fixture (--fixture = %s)\n",
		        BENCH_FIXTURE_MANIFEST, dir);
		return st;
	}

	memset(m, 0, sizeof(*m));
	m->f.dir = dir;
	text[len] = '\0';

	bool section = false;
	unsigned seen = 0;
	unsigned line_no = 0;

	for (char *line = text; st == RR_OK && line != NULL;) {
		char *next = strchr(line, '\n');

		if (next != NULL) {
			*next++ = '\0';
		}

		line_no++;

		if (parse_line(m, line, &section, &seen) != 0) {
			fprintf(stderr, "rr_bench: bad line %u in %s\n", line_no, path);
			st = RR_ERR_CORRUPT;
		}

		line = next;
	}

	if (st == RR_OK && seen != (1u << KEY_COUNT) - 1u) {
		fprintf(stderr, "rr_bench: %s lacks a key\n", path);
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK && (m->f.message_bytes == 0 || m->f.partitions == 0)) {
		fprintf(stderr, "rr_bench: %s has a zero size\n", path);
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		m->f.data_bytes = m->messages * m->f.message_bytes;
	} else if (st != RR_ERR_CORRUPT) {
		fprintf(stderr, "rr_bench: cannot read %s, status %d\n", path, (int) st);
	}

	return st;
}
