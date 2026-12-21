/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"

/*
 * The cost of one data-group checkpoint save (rr_meta_save) at a topic count, and of the per-topic
 * copy into the group's state that stays on the Raft thread at the finish.
 */

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR "bench_meta_save.data"
#define GROUP 2u
#define PARTS_MAX 64u
#define RUNS_MAX 100000u

static uint64_t times[RUNS_MAX];

static int parse_u64(const char *s, uint64_t *out)
{
	char *end = NULL;

	if (*s < '0' || *s > '9') {
		return 1;
	}

	*out = strtoull(s, &end, 10);
	return *end != '\0';
}

static uint64_t now_us(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us : 0;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *) a;
	uint64_t y = *(const uint64_t *) b;

	return x < y ? -1 : x > y;
}

static void report(const char *what, uint64_t *t, size_t n)
{
	qsort(t, n, sizeof(t[0]), cmp_u64);
	printf("  %-28s median %8llu us  p99 %8llu us  max %8llu us\n", what,
	       (unsigned long long) t[n / 2], (unsigned long long) t[(n * 99) / 100],
	       (unsigned long long) t[n - 1]);
}

/* A checkpoint of topics topics with parts partitions each, every topic with its definition. */
static int fill(rr_meta_t *m, uint32_t topics, uint32_t parts)
{
	uint64_t offsets[PARTS_MAX];
	uint64_t bytes[PARTS_MAX];

	for (uint32_t p = 0; p < parts; p++) {
		offsets[p] = 1000u + p;
		bytes[p] = 64u * 1024u + p;
	}

	m->applied_index = 1000000u;
	m->last_commit_time = 1700000000000000u;

	for (uint32_t t = 1; t <= topics; t++) {
		rr_topic_def_t def = {.topic_id = t,
		                      .group_id = GROUP,
		                      .partition_count = parts,
		                      .max_message_bytes = 1u << 20,
		                      .segment_bytes = 1ull << 30};

		snprintf(def.name, sizeof(def.name), "topic-%05u", (unsigned) t);
		CHECK(rr_meta_set_topic(m, t, 5000u + t, parts, offsets) == RR_OK);
		CHECK(rr_meta_set_topic_active_bytes(m, t, bytes, parts) == RR_OK);
		CHECK(rr_meta_set_topic_def(m, &def) == RR_OK);
		CHECK(rr_meta_set_topic_first_seq(m, t, 1) == RR_OK);
	}

	return 0;
}

/* The per-topic part of the copy that a finish makes into the group's state. */
static int copy_topics(const rr_meta_t *c, rr_meta_t *m)
{
	for (size_t i = 0; i < c->topic_count; i++) {
		const rr_meta_topic_t *t = &c->topics[i];
		rr_topic_def_t def;

		CHECK(rr_meta_set_topic(m, t->topic_id, t->next_seq, t->partition_count, t->next_offsets) ==
		      RR_OK);
		CHECK(rr_meta_set_topic_active_bytes(m, t->topic_id, t->active_bytes, t->partition_count) ==
		      RR_OK);
		CHECK(!rr_meta_topic_def(t, &def) || rr_meta_set_topic_def(m, &def) == RR_OK);
		CHECK(rr_meta_set_topic_first_seq(m, t->topic_id, t->first_seq) == RR_OK);
	}

	return 0;
}

static int run(uint32_t topics, uint32_t parts, uint32_t runs)
{
	rr_meta_t m;
	rr_meta_t state;
	rr_file_t f;
	uint64_t size = 0;

	rr_meta_init(&m, GROUP);
	rr_meta_init(&state, GROUP);
	CHECK(fill(&m, topics, parts) == 0);

	for (uint32_t r = 0; r < runs; r++) {
		uint64_t start = now_us();

		CHECK(rr_meta_save(DIR, &m) == RR_OK);
		times[r] = now_us() - start;
	}

	CHECK(rr_file_open(DIR "/meta.mta", RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);
	printf("%u topics x %u partitions, meta.mta %llu bytes, %u runs\n", (unsigned) topics,
	       (unsigned) parts, (unsigned long long) size, (unsigned) runs);
	report("save (off Raft after S3c)", times, runs);

	for (uint32_t r = 0; r < runs; r++) {
		uint64_t start = now_us();

		CHECK(copy_topics(&m, &state) == 0);
		times[r] = now_us() - start;
	}

	report("topic copy (stays on Raft)", times, runs);
	rr_meta_free(&m);
	rr_meta_free(&state);
	return 0;
}

static void usage(void)
{
	fprintf(stderr, "usage: bench_meta_save [--topics=N] [--partitions=N] [--runs=N]\n"
	                "  --topics=N      topics in the checkpoint (default 1000)\n"
	                "  --partitions=N  partitions per topic, at most 64 (default 1)\n"
	                "  --runs=N        saves timed, at most 100000 (default 200)\n");
}

int main(int argc, char **argv)
{
	uint64_t topics = 1000;
	uint64_t parts = 1;
	uint64_t runs = 200;

	for (int a = 1; a < argc; a++) {
		const char *arg = argv[a];
		int bad = 0;

		if (strncmp(arg, "--topics=", 9) == 0) {
			bad = parse_u64(arg + 9, &topics) != 0 || topics == 0 || topics > UINT32_MAX;
		} else if (strncmp(arg, "--partitions=", 13) == 0) {
			bad = parse_u64(arg + 13, &parts) != 0 || parts == 0 || parts > PARTS_MAX;
		} else if (strncmp(arg, "--runs=", 7) == 0) {
			bad = parse_u64(arg + 7, &runs) != 0 || runs == 0 || runs > RUNS_MAX;
		} else {
			bad = 1;
		}

		if (bad) {
			usage();
			return 2;
		}
	}

	CHECK(rr_dir_create_all(DIR) == RR_OK);

	int failed = run((uint32_t) topics, (uint32_t) parts, (uint32_t) runs);

	rr_file_unlink(DIR "/meta.mta");
	rr_dir_remove(DIR);
	return failed;
}
