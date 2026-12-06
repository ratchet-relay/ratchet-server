/* SPDX-License-Identifier: Apache-2.0 */

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "ratchet/platform/dir.h"
#include "ratchet/platform/logfile.h"

static char g_path[RR_LOGFILE_PATH_MAX];
static int g_open;

static int open_log(const char *path)
{
	return open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
}

/* dup2 swaps the file under descriptor 2 in one step, so a thread that logs never sees it closed.
 */
static rr_status_t install(int fd)
{
	int rc = dup2(fd, STDERR_FILENO);

	close(fd);
	return rc < 0 ? RR_ERR_IO : RR_OK;
}

rr_status_t rr_logfile_open(const char *path)
{
	if (strlen(path) >= sizeof(g_path)) {
		return RR_ERR_INVALID;
	}

	const char *slash = strrchr(path, '/');

	if (slash != NULL && slash != path) {
		char dir[RR_LOGFILE_PATH_MAX];

		memcpy(dir, path, (size_t) (slash - path));
		dir[slash - path] = '\0';

		if (rr_dir_create_all(dir) != RR_OK) {
			return RR_ERR_IO;
		}
	}

	int fd = open_log(path);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	rr_status_t st = install(fd);

	if (st == RR_OK) {
		memcpy(g_path, path, strlen(path) + 1);
		g_open = 1;
	}

	return st;
}

rr_status_t rr_logfile_reopen(void)
{
	if (!g_open) {
		return RR_ERR_NOT_FOUND;
	}

	int fd = open_log(g_path);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	return install(fd);
}

const char *rr_logfile_path(void)
{
	return g_open ? g_path : NULL;
}
