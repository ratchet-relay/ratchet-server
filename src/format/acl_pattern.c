/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/format/acl.h"

static bool pattern_valid(const char *pattern, size_t max)
{
	size_t len = strnlen(pattern, max + 1u);

	if (len == 0 || len > max) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char) pattern[i];

		if (c < 0x21u || c > 0x7eu || (c == '*' && i + 1u != len)) {
			return false;
		}
	}

	return true;
}

bool rr_acl_principal_valid(const char *pattern)
{
	return pattern_valid(pattern, RR_ACL_PRINCIPAL_MAX);
}

bool rr_acl_topic_valid(const char *pattern)
{
	return pattern_valid(pattern, RR_ACL_TOPIC_MAX);
}

bool rr_acl_pattern_match(const char *pattern, const char *value)
{
	size_t len = strlen(pattern);

	if (len > 0 && pattern[len - 1] == '*') {
		return strncmp(pattern, value, len - 1u) == 0;
	}

	return strcmp(pattern, value) == 0;
}

bool rr_acl_pattern_covers(const char *p, const char *q)
{
	size_t len = strlen(p);

	if (len > 0 && p[len - 1] == '*') {
		return strncmp(p, q, len - 1u) == 0;
	}

	return strcmp(p, q) == 0;
}

rr_status_t rr_acl_rule_check(const rr_acl_rule_t *rule)
{
	if (!rr_acl_principal_valid(rule->principal) || !rr_acl_topic_valid(rule->topic) ||
	    rule->actions == 0 || (rule->actions & ~RR_ACL_ACTIONS_VALID) != 0) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}
