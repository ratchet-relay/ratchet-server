/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/fd_limit.h"

#include <sys/resource.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

/* macOS can show an unlimited hard limit, but the kernel stops at kern.maxfilesperproc. */
static rlim_t kernel_cap(rlim_t limit)
{
#ifdef __APPLE__
	int max = 0;
	size_t len = sizeof(max);

	if (sysctlbyname("kern.maxfilesperproc", &max, &len, NULL, 0) == 0 && max > 0 &&
	    (rlim_t) max < limit) {
		return (rlim_t) max;
	}
#endif

	return limit;
}

rr_status_t rr_fd_limit_raise(uint64_t *limit)
{
	struct rlimit r;

	if (getrlimit(RLIMIT_NOFILE, &r) != 0) {
		return RR_ERR_IO;
	}

	rlim_t soft = kernel_cap(r.rlim_cur);
	rlim_t hard = kernel_cap(r.rlim_max);

	if (soft < hard) {
		r.rlim_cur = hard;
		soft = setrlimit(RLIMIT_NOFILE, &r) == 0 ? hard : soft;
	}

	*limit = (uint64_t) soft;
	return RR_OK;
}
