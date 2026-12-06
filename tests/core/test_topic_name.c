/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/topic_name.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	char max_ok[RR_TOPIC_NAME_MAX];
	char too_long[RR_TOPIC_NAME_MAX + 1];

	memset(max_ok, 'a', sizeof(max_ok) - 1);
	max_ok[sizeof(max_ok) - 1] = '\0';
	memset(too_long, 'a', sizeof(too_long) - 1);
	too_long[sizeof(too_long) - 1] = '\0';

	CHECK(rr_topic_name_valid("orders"));
	CHECK(rr_topic_name_valid("a.b-c_1"));
	CHECK(rr_topic_name_valid("_single"));
	CHECK(rr_topic_name_valid(max_ok));
	CHECK(!rr_topic_name_valid(""));
	CHECK(!rr_topic_name_valid(too_long));
	CHECK(!rr_topic_name_valid("."));
	CHECK(!rr_topic_name_valid(".."));
	CHECK(!rr_topic_name_valid(".hidden"));
	CHECK(!rr_topic_name_valid("__cursors"));
	CHECK(!rr_topic_name_valid("a/b"));
	CHECK(!rr_topic_name_valid("../x"));
	CHECK(!rr_topic_name_valid("a b"));
	CHECK(!rr_topic_name_valid("caf\xC3\xA9"));
	return 0;
}
