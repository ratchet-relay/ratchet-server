/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "config_parse_internal.h"

typedef struct unit {
	const char *name;
	uint64_t factor;
} unit_t;

static rr_status_t split_number(const char *s, uint64_t *num, const char **rest)
{
	if (*s < '0' || *s > '9') {
		return RR_ERR_INVALID;
	}

	uint64_t v = 0;

	for (; *s >= '0' && *s <= '9'; s++) {
		uint64_t d = (uint64_t) (*s - '0');

		if (v > (UINT64_MAX - d) / 10u) {
			return RR_ERR_INVALID;
		}

		v = v * 10u + d;
	}

	*num = v;
	*rest = s;
	return RR_OK;
}

static rr_status_t scale(const char *s, const unit_t *units, size_t count, uint64_t *out)
{
	uint64_t v;
	const char *rest;
	rr_status_t st = split_number(s, &v, &rest);

	if (st != RR_OK) {
		return st;
	}

	for (size_t i = 0; i < count; i++) {
		if (strcmp(rest, units[i].name) != 0) {
			continue;
		}

		if (v > UINT64_MAX / units[i].factor) {
			return RR_ERR_INVALID;
		}

		*out = v * units[i].factor;
		return RR_OK;
	}

	return RR_ERR_INVALID;
}

rr_status_t rr_config_parse_u64(const char *s, uint64_t *out)
{
	static const unit_t none[] = {{"", 1}};

	return scale(s, none, 1, out);
}

rr_status_t rr_config_parse_size(const char *s, uint64_t *out)
{
	static const unit_t units[] = {
	    {"", 1}, {"KB", 1ull << 10}, {"MB", 1ull << 20}, {"GB", 1ull << 30}, {"TB", 1ull << 40}};

	return scale(s, units, sizeof(units) / sizeof(units[0]), out);
}

rr_status_t rr_config_parse_duration_ms(const char *s, uint64_t *out)
{
	static const unit_t units[] = {
	    {"ms", 1}, {"s", 1000}, {"m", 60ull * 1000}, {"h", 3600ull * 1000}, {"d", 86400ull * 1000}};

	if (strcmp(s, "0") == 0) {
		*out = 0;
		return RR_OK;
	}

	return scale(s, units, sizeof(units) / sizeof(units[0]), out);
}

rr_status_t rr_config_parse_bool(const char *s, bool *out)
{
	if (strcmp(s, "true") == 0) {
		*out = true;
		return RR_OK;
	}

	if (strcmp(s, "false") == 0) {
		*out = false;
		return RR_OK;
	}

	return RR_ERR_INVALID;
}
