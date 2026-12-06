/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>
#include <sys/utsname.h>

#include "ratchet/platform/sysinfo.h"

/* A longer value is cut to the field, as sysinfo.h says. */
static void copy_field(char out[RR_SYSINFO_FIELD_BYTES], const char *value)
{
	size_t n = strnlen(value, RR_SYSINFO_FIELD_BYTES - 1u);

	memcpy(out, value, n);
	out[n] = '\0';
}

rr_status_t rr_sysinfo_get(rr_sysinfo_t *out)
{
	struct utsname u;

	if (uname(&u) < 0) {
		return RR_ERR_IO;
	}

	copy_field(out->os, u.sysname);
	copy_field(out->release, u.release);
	copy_field(out->machine, u.machine);
	return RR_OK;
}
