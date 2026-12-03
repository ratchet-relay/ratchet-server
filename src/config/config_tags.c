#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"

bool rr_config_label_valid(const char *label, size_t max)
{
	size_t len = strlen(label);

	if (len == 0 || len > max) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		char ch = label[i];
		bool digit = ch >= '0' && ch <= '9';
		bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');

		if (!(digit || alpha || ch == '.' || ch == '_' || ch == '-')) {
			return false;
		}
	}

	return true;
}

static char *trim_blanks(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}

	char *e = s + strlen(s);

	while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
		e--;
	}

	*e = '\0';
	return s;
}

rr_status_t rr_config_parse_tags(const char *value, char (*out)[RR_TAG_MAX + 1u], uint32_t *count,
                                 char *why, size_t why_cap)
{
	char buf[RR_TAGS_MAX * (RR_TAG_MAX + 2u) + 64u];
	uint32_t n = 0;

	why[0] = '\0';
	*count = 0;

	if (strlen(value) >= sizeof(buf)) {
		snprintf(why, why_cap, "value length = %zu, at most %zu bytes", strlen(value),
		         sizeof(buf) - 1u);
		return RR_ERR_INVALID;
	}

	memcpy(buf, value, strlen(value) + 1);

	if (trim_blanks(buf)[0] == '\0') {
		return RR_OK;
	}

	char *item = buf;

	for (;;) {
		char *comma = strchr(item, ',');

		if (comma != NULL) {
			*comma = '\0';
		}

		char *tag = trim_blanks(item);

		if (n == RR_TAGS_MAX) {
			snprintf(why, why_cap, "more than %u tags", RR_TAGS_MAX);
			return RR_ERR_INVALID;
		}

		if (!rr_config_label_valid(tag, RR_TAG_MAX)) {
			snprintf(why, why_cap, "tag '%.*s' must be 1 to %u letters, digits, '.', '_' or '-'",
			         (int) RR_TAG_MAX, tag, RR_TAG_MAX);
			return RR_ERR_INVALID;
		}

		for (uint32_t i = 0; i < n; i++) {
			if (strcmp(out[i], tag) == 0) {
				snprintf(why, why_cap, "tag '%s' is listed twice", tag);
				return RR_ERR_INVALID;
			}
		}

		memcpy(out[n], tag, strlen(tag) + 1u);
		n++;

		if (comma == NULL) {
			break;
		}

		item = comma + 1;
	}

	*count = n;
	return RR_OK;
}
