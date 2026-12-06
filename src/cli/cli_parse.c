/* SPDX-License-Identifier: AGPL-3.0-only */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"

/* Read the digits at the start of s. Returns the rest, or NULL for no digits or an overflow. */
static const char *take_number(const char *s, uint64_t *out)
{
	uint64_t v = 0;
	const char *p = s;

	while (isdigit((unsigned char) *p)) {
		uint64_t d = (uint64_t) (*p - '0');

		if (v > (UINT64_MAX - d) / 10u) {
			return NULL;
		}

		v = v * 10u + d;
		p++;
	}

	if (p == s) {
		return NULL;
	}

	*out = v;
	return p;
}

static int scale(uint64_t v, uint64_t factor, uint64_t *out)
{
	if (factor != 0 && v > UINT64_MAX / factor) {
		return -1;
	}

	*out = v * factor;
	return 0;
}

int cli_parse_u64(const char *s, uint64_t *out)
{
	const char *rest = take_number(s, out);

	return rest != NULL && *rest == '\0' ? 0 : -1;
}

int cli_parse_size(const char *s, uint64_t *out)
{
	static const struct {
		const char *unit;
		uint64_t factor;
	} units[] = {{"", 1u},
	             {"KB", 1024u},
	             {"MB", 1024u * 1024u},
	             {"GB", 1024u * 1024u * 1024u},
	             {"TB", 1024u * 1024u * 1024u * 1024u}};
	uint64_t v = 0;
	const char *rest = take_number(s, &v);

	if (rest == NULL) {
		return -1;
	}

	for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++) {
		if (strcmp(rest, units[i].unit) == 0) {
			return scale(v, units[i].factor, out);
		}
	}

	return -1;
}

int cli_parse_duration_ms(const char *s, uint64_t *out)
{
	static const struct {
		const char *unit;
		uint64_t factor;
	} units[] = {{"ms", 1u},
	             {"s", 1000u},
	             {"m", 60u * 1000u},
	             {"h", 60u * 60u * 1000u},
	             {"d", 24u * 60u * 60u * 1000u}};
	uint64_t v = 0;
	const char *rest = take_number(s, &v);

	if (rest == NULL) {
		return -1;
	}

	if (*rest == '\0') {
		*out = 0;
		return v == 0 ? 0 : -1;
	}

	for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++) {
		if (strcmp(rest, units[i].unit) == 0) {
			return scale(v, units[i].factor, out);
		}
	}

	return -1;
}

void cli_format_size(uint64_t v, char *out, size_t cap)
{
	static const char *const units[] = {"TB", "GB", "MB", "KB"};

	for (unsigned i = 0; i < 4; i++) {
		uint64_t step = (uint64_t) 1 << (10u * (4u - i));

		if (v >= step && v % step == 0) {
			snprintf(out, cap, "%llu%s", (unsigned long long) (v / step), units[i]);
			return;
		}
	}

	snprintf(out, cap, "%llu", (unsigned long long) v);
}
