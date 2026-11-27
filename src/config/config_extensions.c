#include <string.h>

#include "config_parse_internal.h"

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

static int hex_value(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}

	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}

	return -1;
}

/* 64 lower case hex digits, one blank or tab, then an absolute path. */
static rr_status_t parse_item(char *item, rr_extension_config_t *ext)
{
	item = trim_blanks(item);

	size_t path_at = 2 * RR_EXT_DIGEST_BYTES;

	if (strlen(item) <= path_at + 1 || (item[path_at] != ' ' && item[path_at] != '\t')) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < RR_EXT_DIGEST_BYTES; i++) {
		int hi = hex_value(item[2 * i]);
		int lo = hex_value(item[2 * i + 1]);

		if (hi < 0 || lo < 0) {
			return RR_ERR_INVALID;
		}

		ext->sha256[i] = (uint8_t) (hi * 16 + lo);
	}

	char *path = trim_blanks(item + path_at);
	size_t len = strlen(path);

	if (path[0] != '/' || len >= sizeof(ext->path)) {
		return RR_ERR_INVALID;
	}

	memcpy(ext->path, path, len + 1);
	return RR_OK;
}

rr_status_t rr_config_parse_extensions(const char *value, rr_extension_config_t *out,
                                       uint32_t *count)
{
	char buf[1100];
	uint32_t n = 0;

	if (strlen(value) >= sizeof(buf)) {
		return RR_ERR_INVALID;
	}

	memcpy(buf, value, strlen(value) + 1);

	if (trim_blanks(buf)[0] == '\0') {
		*count = 0;
		return RR_OK;
	}

	char *item = buf;

	for (;;) {
		char *comma = strchr(item, ',');

		if (comma != NULL) {
			*comma = '\0';
		}

		rr_extension_config_t ext;

		memset(&ext, 0, sizeof(ext));

		if (n == RR_EXTENSIONS_MAX || parse_item(item, &ext) != RR_OK) {
			return RR_ERR_INVALID;
		}

		for (uint32_t i = 0; i < n; i++) {
			if (strcmp(out[i].path, ext.path) == 0) {
				return RR_ERR_INVALID;
			}
		}

		out[n++] = ext;

		if (comma == NULL) {
			break;
		}

		item = comma + 1;
	}

	*count = n;
	return RR_OK;
}
