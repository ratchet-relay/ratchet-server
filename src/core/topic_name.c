/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/topic_name.h"

static bool name_char_ok(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
	       c == '_' || c == '-';
}

bool rr_topic_name_valid(const char *name)
{
	size_t len = strnlen(name, RR_TOPIC_NAME_MAX);

	if (len == 0 || len >= RR_TOPIC_NAME_MAX || name[0] == '.' ||
	    (name[0] == '_' && name[1] == '_')) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (!name_char_ok(name[i])) {
			return false;
		}
	}

	return true;
}
