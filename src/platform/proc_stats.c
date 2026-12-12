/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "ratchet/platform/proc_stats.h"

#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

#ifdef __linux__
/* The "Threads:" line of /proc/self/status. */
static rr_status_t thread_count(uint64_t *out)
{
	char text[4096];
	size_t len = 0;
	bool failed = false;
	int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		return RR_ERR_IO;
	}

	while (len < sizeof(text) - 1u) {
		ssize_t n = read(fd, text + len, sizeof(text) - 1u - len);

		if (n < 0 && errno == EINTR) {
			continue;
		}

		if (n <= 0) {
			failed = n < 0;
			break;
		}

		len += (size_t) n;
	}

	if (close(fd) != 0 || failed) {
		return RR_ERR_IO;
	}

	text[len] = '\0';

	const char *line = strstr(text, "\nThreads:");

	if (line == NULL) {
		return RR_ERR_IO;
	}

	char *end = NULL;
	unsigned long long v = strtoull(line + strlen("\nThreads:"), &end, 10);

	if (end == line + strlen("\nThreads:")) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) v;
	return RR_OK;
}
#elif defined(__APPLE__)
static rr_status_t thread_count(uint64_t *out)
{
	struct proc_taskinfo ti;
	int n = proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &ti, (int) sizeof(ti));

	if (n != (int) sizeof(ti) || ti.pti_threadnum < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) ti.pti_threadnum;
	return RR_OK;
}
#else
static rr_status_t thread_count(uint64_t *out)
{
	*out = 0;
	return RR_ERR_UNIMPL;
}
#endif

rr_status_t rr_proc_stats_get(rr_proc_stats_t *out)
{
	struct rusage ru;

	if (getrusage(RUSAGE_SELF, &ru) != 0 || ru.ru_nvcsw < 0 || ru.ru_nivcsw < 0) {
		return RR_ERR_IO;
	}

	out->ctx_voluntary = (uint64_t) ru.ru_nvcsw;
	out->ctx_involuntary = (uint64_t) ru.ru_nivcsw;
	return thread_count(&out->threads);
}
