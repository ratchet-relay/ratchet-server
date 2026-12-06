/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "config_parse_internal.h"

static bool file_name_valid(const char *s)
{
	if (s[0] == '.' || strstr(s, "..") != NULL) {
		return false;
	}

	for (size_t i = 0; s[i] != '\0'; i++) {
		bool ok = (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
		          (s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == '_' || s[i] == '-';

		if (!ok) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_config_add_extension(const char *value, rr_extension_config_t *out, uint32_t *count)
{
	size_t len = strlen(value);

	if (*count == RR_EXTENSIONS_MAX || len == 0 || len >= sizeof(out[0].path) ||
	    (value[0] != '/' && !file_name_valid(value))) {
		return RR_ERR_INVALID;
	}

	for (uint32_t i = 0; i < *count; i++) {
		if (strcmp(out[i].path, value) == 0) {
			return RR_ERR_INVALID;
		}
	}

	memcpy(out[*count].path, value, len + 1);
	(*count)++;
	return RR_OK;
}
