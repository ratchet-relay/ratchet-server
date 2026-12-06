/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SYSINFO_H
#define RR_SYSINFO_H

#include "ratchet/core/status.h"

#define RR_SYSINFO_FIELD_BYTES 65u

/* The system this process runs on, as uname reports it. Values longer than a field are cut. */
typedef struct rr_sysinfo {
	char os[RR_SYSINFO_FIELD_BYTES];      /* "Darwin", "Linux" */
	char release[RR_SYSINFO_FIELD_BYTES]; /* kernel release */
	char machine[RR_SYSINFO_FIELD_BYTES]; /* "arm64", "x86_64" */
} rr_sysinfo_t;

rr_status_t rr_sysinfo_get(rr_sysinfo_t *out);

#endif
