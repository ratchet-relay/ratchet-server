/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/config/config.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/pidfile.h"

rr_status_t rr_datadir_lock(const char *datadir, rr_file_t *out)
{
	char path[RR_PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/" RR_DATADIR_LOCK_NAME, datadir);

	if (n < 0 || (size_t) n >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_file_t f;
	rr_status_t st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_lock_try(&f);

	if (st != RR_OK) {
		rr_file_close(&f);
		return st;
	}

	*out = f;
	return RR_OK;
}

void rr_datadir_unlock(rr_file_t *f)
{
	rr_file_close(f);
}

rr_status_t rr_pidfile_write(const char *path)
{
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

	/* The data directory lock proves no other rrd runs, so a file that exists is stale. */
	rr_status_t st = rr_file_unlink(path);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		return st;
	}

	st = rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_pwrite(&f, text, (size_t) n, 0);
	rr_file_close(&f);
	return st;
}

void rr_pidfile_remove(const char *path)
{
	char text[32] = {0};
	size_t got = 0;
	rr_file_t f;

	if (path[0] == '\0' || rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return;
	}

	rr_status_t st = rr_file_pread(&f, text, sizeof(text) - 1, 0, &got);

	rr_file_close(&f);

	if (st == RR_OK && strtoul(text, NULL, 10) == rr_process_id()) {
		st = rr_file_unlink(path);
		RR_UNUSED(st);
	}
}
