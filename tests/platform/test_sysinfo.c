/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/platform/sysinfo.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	rr_sysinfo_t s;

	memset(&s, 'x', sizeof(s));
	CHECK(rr_sysinfo_get(&s) == RR_OK);
	CHECK(s.os[0] != '\0' && memchr(s.os, '\0', sizeof(s.os)) != NULL);
	CHECK(s.release[0] != '\0' && memchr(s.release, '\0', sizeof(s.release)) != NULL);
	CHECK(s.machine[0] != '\0' && memchr(s.machine, '\0', sizeof(s.machine)) != NULL);
	return 0;
}
