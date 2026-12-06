/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/assert.h"

#include <stdio.h>
#include <stdlib.h>

void rr_assert_fail(const char *expr, const char *file, int line)
{
	fprintf(stderr, "rr: assertion failed: %s (%s:%d)\n", expr, file, line);
	abort();
}
