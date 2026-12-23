/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/config/config.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/pidfile.h"

/* Takes the lock of one folder, unless a folder locked before is the same one. */
static rr_status_t lock_dir(const char *dir, rr_storage_lock_t *lock)
{
	char path[RR_PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/" RR_DATADIR_LOCK_NAME, dir);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_file_t f;
	rr_status_t st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &f);

	if (st != RR_OK) {
		return st;
	}

	for (uint32_t i = 0; i < lock->count; i++) {
		bool same = false;

		st = rr_file_same(&f, &lock->files[i], &same);

		if (st != RR_OK || same) {
			rr_file_close(&f);
			return st;
		}
	}

	st = rr_file_lock_try(&f);

	if (st != RR_OK) {
		rr_file_close(&f);
		return st;
	}

	lock->files[lock->count++] = f;
	return RR_OK;
}

rr_status_t rr_storage_lock(const rr_global_config_t *g, rr_storage_lock_t *out,
                            const char **setting, const char **dir)
{
	const char *const settings[RR_STORAGE_LOCK_DIRS] = {"data directory", "txlog_dir", "data_dir"};
	const char *const dirs[RR_STORAGE_LOCK_DIRS] = {g->datadir, g->txlog_dir, g->data_dir};

	out->count = 0;

	for (uint32_t i = 0; i < RR_STORAGE_LOCK_DIRS; i++) {
		rr_status_t st = lock_dir(dirs[i], out);

		if (st != RR_OK) {
			rr_storage_unlock(out);
			*setting = settings[i];
			*dir = dirs[i];
			return st;
		}
	}

	return RR_OK;
}

void rr_storage_unlock(rr_storage_lock_t *lock)
{
	for (uint32_t i = 0; i < lock->count; i++) {
		rr_file_close(&lock->files[i]);
	}

	lock->count = 0;
}

/* A symlink at path would let the write empty another file, and the open of a FIFO can block. */
static rr_status_t regular_or_absent(const char *path)
{
	rr_path_kind_t kind = RR_PATH_OTHER;
	rr_status_t st = rr_path_kind(path, &kind);

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	return kind == RR_PATH_FILE ? RR_OK : RR_ERR_INVALID;
}

rr_status_t rr_pidfile_check(const char *path)
{
	rr_file_t f;

	if (path[0] == '\0') {
		return RR_OK;
	}

	rr_status_t st = regular_or_absent(path);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	st = rr_file_lock_try(&f);
	rr_file_close(&f);
	return st;
}

#define PIDFILE_OPEN_TRIES 3

/*
 * Opens and locks the file at path. A file that was unlinked between the open and the lock is not
 * the pid file any more: RR_ERR_NOT_FOUND, and the caller tries again.
 */
static rr_status_t open_locked(const char *path, rr_file_t *out)
{
	rr_file_t f;
	rr_file_t now;
	bool same = false;
	rr_status_t st = regular_or_absent(path);

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &f);
	}

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_lock_try(&f);

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &now);
	}

	if (st == RR_OK) {
		st = rr_file_same(&f, &now, &same);
		rr_file_close(&now);
	}

	if (st == RR_OK && !same) {
		st = RR_ERR_NOT_FOUND;
	}

	if (st != RR_OK) {
		rr_file_close(&f);
		return st;
	}

	*out = f;
	return RR_OK;
}

rr_status_t rr_pidfile_write(const char *path, rr_file_t *out)
{
	out->fd = -1;

	if (path[0] == '\0') {
		return RR_OK;
	}

	char text[32];
	char dir[RR_PATH_MAX];
	int n = snprintf(text, sizeof(text), "%u\n", (unsigned) rr_process_id());
	const char *slash = strrchr(path, '/');
	rr_file_t f;

	if (slash != NULL && slash != path) {
		if ((size_t) (slash - path) >= sizeof(dir)) {
			return RR_ERR_INVALID;
		}

		memcpy(dir, path, (size_t) (slash - path));
		dir[slash - path] = '\0';

		if (rr_dir_create_all(dir) != RR_OK) {
			return RR_ERR_IO;
		}
	}

	rr_status_t st = RR_ERR_NOT_FOUND;

	for (int i = 0; i < PIDFILE_OPEN_TRIES && st == RR_ERR_NOT_FOUND; i++) {
		st = open_locked(path, &f);
	}

	if (st != RR_OK) {
		return st == RR_ERR_NOT_FOUND ? RR_ERR_IO : st;
	}

	st = rr_file_truncate(&f, 0);

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, text, (size_t) n, 0);
	}

	if (st != RR_OK) {
		rr_file_close(&f);
		return st;
	}

	*out = f;
	return RR_OK;
}

/* The unlink comes before the close: while the lock is held no other rrd writes the file. */
void rr_pidfile_remove(const char *path, rr_file_t *f)
{
	char text[32] = {0};
	size_t got = 0;
	rr_file_t named;

	if (path[0] == '\0' || f->fd < 0) {
		return;
	}

	if (rr_file_open(path, RR_FILE_READ, &named) == RR_OK) {
		rr_status_t st = rr_file_pread(&named, text, sizeof(text) - 1, 0, &got);

		rr_file_close(&named);

		if (st == RR_OK && strtoul(text, NULL, 10) == rr_process_id()) {
			st = rr_file_unlink(path);
			RR_UNUSED(st);
		}
	}

	rr_file_close(f);
}
