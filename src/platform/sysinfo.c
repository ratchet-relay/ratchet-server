#include <stdio.h>
#include <sys/utsname.h>

#include "ratchet/platform/sysinfo.h"

rr_status_t rr_sysinfo_get(rr_sysinfo_t *out)
{
	struct utsname u;

	if (uname(&u) < 0) {
		return RR_ERR_IO;
	}

	snprintf(out->os, sizeof(out->os), "%s", u.sysname);
	snprintf(out->release, sizeof(out->release), "%s", u.release);
	snprintf(out->machine, sizeof(out->machine), "%s", u.machine);
	return RR_OK;
}
