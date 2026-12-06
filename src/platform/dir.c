/* SPDX-License-Identifier: Apache-2.0 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ratchet/platform/dir.h"
#include "ratchet/platform/io_stats.h"

rr_status_t rr_dir_create(const char *path)
{
	if (mkdir(path, S_IRWXU) == 0) {
		return RR_OK;
	}

	struct stat sb;

	if (errno == EEXIST && stat(path, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		return RR_OK;
	}

	return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
}

rr_status_t rr_dir_create_all(const char *path)
{
	char buf[1024];
	size_t len = strlen(path);

	if (len == 0 || len >= sizeof(buf)) {
		return RR_ERR_INVALID;
	}

	memcpy(buf, path, len + 1);

	for (size_t i = 1; i < len; i++) {
		if (buf[i] != '/') {
			continue;
		}

		buf[i] = '\0';

		rr_status_t st = rr_dir_create(buf);

		buf[i] = '/';

		if (st != RR_OK) {
			return st;
		}
	}

	return rr_dir_create(buf);
}

rr_status_t rr_dir_remove(const char *path)
{
	if (rmdir(path) != 0) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	return RR_OK;
}

rr_status_t rr_dir_sync(const char *path)
{
	int fd;

	do {
		fd = open(path, O_RDONLY | O_CLOEXEC);
	} while (fd < 0 && errno == EINTR);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	rr_status_t st = RR_OK;

	while (fsync(fd) != 0) {
		if (errno != EINTR) {
			st = RR_ERR_IO;
			break;
		}
	}

	if (st == RR_OK) {
		RR_IO_COUNT_SYNC();
	}

	close(fd);
	return st;
}

rr_status_t rr_dir_list(const char *path, rr_dir_visit_fn fn, void *ctx)
{
	DIR *d = opendir(path);

	if (d == NULL) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	rr_status_t st = RR_OK;

	for (;;) {
		errno = 0;

		struct dirent *e = readdir(d);

		if (e == NULL) {
			st = errno == 0 ? RR_OK : RR_ERR_IO;
			break;
		}

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
			continue;
		}

		st = fn(e->d_name, ctx);

		if (st != RR_OK) {
			break;
		}
	}

	closedir(d);
	return st;
}

rr_status_t rr_path_kind(const char *path, rr_path_kind_t *kind)
{
	struct stat sb;

	if (lstat(path, &sb) != 0) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	if (S_ISREG(sb.st_mode)) {
		*kind = RR_PATH_FILE;
	} else if (S_ISDIR(sb.st_mode)) {
		*kind = RR_PATH_DIR;
	} else {
		*kind = RR_PATH_OTHER;
	}

	return RR_OK;
}
