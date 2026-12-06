/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/label.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static bool ok(const char *s, size_t max)
{
	return rr_label_valid(s, strlen(s), max);
}

int main(void)
{
	char long_label[33];

	memset(long_label, 'a', sizeof(long_label) - 1);
	long_label[sizeof(long_label) - 1] = '\0';

	CHECK(ok("eu-west-1a", 64));
	CHECK(ok("A.b_c-9", 64));
	CHECK(ok(".", 64));
	CHECK(ok(long_label, 32));
	CHECK(!ok(long_label, 31));
	CHECK(!ok("", 64));
	CHECK(!ok("a b", 64));
	CHECK(!ok("a/b", 64));
	CHECK(!ok("a,b", 64));
	CHECK(!ok("caf\xC3\xA9", 64));
	CHECK(!rr_label_valid("ab\0c", 4, 64));
	CHECK(rr_label_valid("ab\0c", 2, 64));
	return 0;
}
