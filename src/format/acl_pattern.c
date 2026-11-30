#include <string.h>

#include "ratchet/format/acl.h"

bool rr_acl_pattern_valid(const char *pattern)
{
	size_t len = strnlen(pattern, RR_ACL_PATTERN_BYTES);

	if (len == 0 || len > RR_ACL_PATTERN_MAX) {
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

bool rr_acl_pattern_match(const char *pattern, const char *value)
{
	size_t len = strlen(pattern);

	if (len > 0 && pattern[len - 1] == '*') {
		return strncmp(pattern, value, len - 1u) == 0;
	}

	return strcmp(pattern, value) == 0;
}

rr_status_t rr_acl_rule_check(const rr_acl_rule_t *rule)
{
	if (!rr_acl_pattern_valid(rule->principal) || !rr_acl_pattern_valid(rule->topic) ||
	    rule->actions == 0 || (rule->actions & ~RR_ACL_ACTIONS_VALID) != 0) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}
