/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/platform/thread.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PATH "test_io_stats.tmp"
#define THREADS 4u
#define LOOPS 20000u

static int test_file_calls(void)
{
	rr_file_t f;
	rr_io_stats_t a;
	rr_io_stats_t b;
	uint8_t buf[100] = {0};
	size_t n = 0;

	rr_file_unlink(PATH);
	CHECK(rr_file_open(PATH, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_io_stats_get(&a);

	CHECK(rr_file_pwrite(&f, buf, 100, 0) == RR_OK);
	CHECK(rr_file_pwrite(&f, buf, 50, 100) == RR_OK);
	CHECK(rr_file_pread(&f, buf, 30, 0, &n) == RR_OK && n == 30);
	CHECK(rr_file_sync(&f) == RR_OK);
	CHECK(rr_dir_sync(".") == RR_OK);

	rr_io_stats_get(&b);
	CHECK(b.write_calls - a.write_calls == 2 && b.write_bytes - a.write_bytes == 150);
	CHECK(b.read_calls - a.read_calls == 1 && b.read_bytes - a.read_bytes == 30);
	CHECK(b.sync_calls - a.sync_calls == 2);

	rr_file_close(&f);

	/* A failed call does not count. */
	CHECK(rr_file_pwrite(&f, buf, 10, 0) == RR_ERR_IO);
	CHECK(rr_file_pread(&f, buf, 10, 0, &n) == RR_ERR_IO);
	CHECK(rr_file_sync(&f) == RR_ERR_IO);
	rr_io_stats_get(&a);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);

	rr_file_unlink(PATH);
	return 0;
}

static void *count_loop(void *arg)
{
	RR_UNUSED(arg);

	for (uint32_t i = 0; i < LOOPS; i++) {
		rr_io_stats_write(3);
		rr_io_stats_read(5);
		rr_io_stats_sync();
	}

	return NULL;
}

static int test_threads(void)
{
	rr_thread_t t[THREADS];
	rr_io_stats_t a;
	rr_io_stats_t b;
	uint64_t calls = (uint64_t) THREADS * LOOPS;

	rr_io_stats_get(&a);

	for (uint32_t i = 0; i < THREADS; i++) {
		CHECK(rr_thread_create(&t[i], count_loop, NULL) == RR_OK);
	}

	for (uint32_t i = 0; i < THREADS; i++) {
		CHECK(rr_thread_join(&t[i], NULL) == RR_OK);
	}

	rr_io_stats_get(&b);
	CHECK(b.write_calls - a.write_calls == calls && b.write_bytes - a.write_bytes == 3u * calls);
	CHECK(b.read_calls - a.read_calls == calls && b.read_bytes - a.read_bytes == 5u * calls);
	CHECK(b.sync_calls - a.sync_calls == calls);
	return 0;
}

int main(void)
{
	CHECK(test_file_calls() == 0);
	CHECK(test_threads() == 0);
	return 0;
}
