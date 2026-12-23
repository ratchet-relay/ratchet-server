/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PATH "test_file.tmp"

static int test_io(void)
{
	rr_file_unlink(PATH);

	rr_file_t f;

	CHECK(rr_file_open(PATH, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) ==
	      RR_OK);
	CHECK(rr_file_pwrite(&f, "hello", 5, 0) == RR_OK);
	CHECK(rr_file_pwrite(&f, "world", 5, 10) == RR_OK);
	CHECK(rr_file_sync(&f) == RR_OK);

	uint64_t size = 0;

	CHECK(rr_file_size(&f, &size) == RR_OK && size == 15);

	char buf[32];
	size_t n = 99;

	CHECK(rr_file_pread(&f, buf, 15, 0, &n) == RR_OK && n == 15);
	CHECK(memcmp(buf, "hello", 5) == 0 && memcmp(buf + 10, "world", 5) == 0);
	CHECK(buf[5] == 0 && buf[9] == 0);
	CHECK(rr_file_pread(&f, buf, 10, 12, &n) == RR_OK && n == 3);
	CHECK(rr_file_pread(&f, buf, 5, 20, &n) == RR_OK && n == 0);
	CHECK(rr_file_pread(&f, buf, 0, 0, &n) == RR_OK && n == 0);

	CHECK(rr_file_truncate(&f, 5) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size == 5);
	rr_file_close(&f);
	CHECK(f.fd == -1);
	rr_file_close(&f);

	CHECK(rr_file_unlink(PATH) == RR_OK);
	CHECK(rr_file_unlink(PATH) == RR_ERR_NOT_FOUND);
	return 0;
}

static int test_prealloc(void)
{
	rr_file_t f;
	uint64_t size;
	char buf[16];
	size_t n;

	rr_file_unlink(PATH);
	CHECK(rr_file_open(PATH, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) ==
	      RR_OK);
	CHECK(rr_file_pwrite(&f, "head", 4, 0) == RR_OK);
	CHECK(rr_file_prealloc(&f, 1u << 20) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size == (1u << 20));

	/* The old bytes stay, and the new bytes read as zero. */
	CHECK(rr_file_pread(&f, buf, 8, 0, &n) == RR_OK && n == 8);
	CHECK(memcmp(buf, "head", 4) == 0 && buf[4] == 0 && buf[7] == 0);
	CHECK(rr_file_pread(&f, buf, 16, (1u << 20) - 16, &n) == RR_OK && n == 16 && buf[15] == 0);

	/* A shorter request changes nothing. */
	CHECK(rr_file_prealloc(&f, 100) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size == (1u << 20));
	CHECK(rr_file_prealloc(&f, UINT64_MAX) == RR_ERR_INVALID);
	rr_file_close(&f);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

static int test_open_errors(void)
{
	rr_file_unlink(PATH);

	rr_file_t f;

	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_ERR_NOT_FOUND);
	CHECK(rr_file_open(PATH, RR_FILE_CREATE, &f) == RR_ERR_INVALID);
	CHECK(rr_file_open(PATH, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_file_open(PATH, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_ERR_IO);
	CHECK(rr_file_open(PATH, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 0) == RR_ERR_IO);
	CHECK(rr_file_pwrite(&f, "x", 1, UINT64_MAX) == RR_ERR_INVALID);
	rr_file_close(&f);
	CHECK(rr_file_unlink(PATH) == RR_OK);
	return 0;
}

/* A write that finds the device full is RR_ERR_NOSPACE, not a failed write. */
static int test_full_device(void)
{
#ifdef __linux__
	rr_file_t f;

	CHECK(rr_file_open("/dev/full", RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 0) == RR_ERR_NOSPACE);
	rr_file_close(&f);
#endif
	return 0;
}

static int test_dir_create_all(void)
{
	CHECK(rr_dir_create_all("test_dirs.tmp/a/b/c") == RR_OK);
	CHECK(rr_dir_create_all("test_dirs.tmp/a/b/c") == RR_OK);
	CHECK(rr_dir_create_all("test_dirs.tmp/a/../a/d/") == RR_OK);
	CHECK(rr_dir_create("test_dirs.tmp/a/b/c") == RR_OK);
	CHECK(rr_dir_create("test_dirs.tmp/x/y") == RR_ERR_NOT_FOUND);
	CHECK(rr_dir_create_all("") == RR_ERR_INVALID);

	/* A file in the way is an error. */
	rr_file_t f;

	CHECK(rr_file_open("test_dirs.tmp/file", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_dir_create_all("test_dirs.tmp/file/sub") != RR_OK);

	CHECK(rr_file_unlink("test_dirs.tmp/file") == RR_OK);
	CHECK(rr_dir_remove("test_dirs.tmp/a/d") == RR_OK);
	CHECK(rr_dir_remove("test_dirs.tmp/a/b/c") == RR_OK);
	CHECK(rr_dir_remove("test_dirs.tmp/a/b") == RR_OK);
	CHECK(rr_dir_remove("test_dirs.tmp/a") == RR_OK);
	CHECK(rr_dir_remove("test_dirs.tmp") == RR_OK);
	return 0;
}

static int test_lock(void)
{
	rr_file_t a;
	rr_file_t b;

	rr_file_unlink("test_lock.tmp");
	CHECK(rr_file_open("test_lock.tmp", RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &a) ==
	      RR_OK);
	CHECK(rr_file_open("test_lock.tmp", RR_FILE_READ | RR_FILE_WRITE, &b) == RR_OK);
	CHECK(rr_file_lock_try(&a) == RR_OK);
	CHECK(rr_file_lock_try(&b) == RR_ERR_EXISTS);
	rr_file_close(&a);
	CHECK(rr_file_lock_try(&b) == RR_OK);
	rr_file_close(&b);
	CHECK(rr_file_unlink("test_lock.tmp") == RR_OK);
	CHECK(rr_process_id() != 0);

	/* The same file through a second open and through a second name, and another file. */
	rr_file_t c;
	rr_file_t d;
	bool same = false;

	rr_file_unlink("test_same.tmp");
	rr_file_unlink("test_same_link.tmp");
	rr_file_unlink("test_other.tmp");
	CHECK(rr_file_open("test_same.tmp", RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &a) ==
	      RR_OK);
	CHECK(rr_file_open("test_same.tmp", RR_FILE_READ, &b) == RR_OK);
	CHECK(rr_file_link("test_same.tmp", "test_same_link.tmp") == RR_OK);
	CHECK(rr_file_open("test_same_link.tmp", RR_FILE_READ, &c) == RR_OK);
	CHECK(rr_file_open("test_other.tmp", RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &d) ==
	      RR_OK);
	CHECK(rr_file_same(&a, &b, &same) == RR_OK && same);
	CHECK(rr_file_same(&a, &c, &same) == RR_OK && same);
	CHECK(rr_file_same(&a, &d, &same) == RR_OK && !same);
	CHECK(rr_file_same(&d, &d, &same) == RR_OK && same);
	rr_file_close(&a);
	rr_file_close(&b);
	rr_file_close(&c);
	CHECK(rr_file_same(&d, &a, &same) == RR_ERR_IO);
	rr_file_close(&d);
	CHECK(rr_file_unlink("test_same.tmp") == RR_OK);
	CHECK(rr_file_unlink("test_same_link.tmp") == RR_OK);
	CHECK(rr_file_unlink("test_other.tmp") == RR_OK);
	return 0;
}

int main(void)
{
	if (test_io() != 0 || test_prealloc() != 0 || test_open_errors() != 0 ||
	    test_dir_create_all() != 0 || test_lock() != 0 || test_full_device() != 0) {
		return 1;
	}

	puts("file: ok");
	return 0;
}
