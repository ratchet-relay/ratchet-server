/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_bench.h"

bool bench_frac_le(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	for (;;) {
		uint64_t qa = a / b;
		uint64_t qc = c / d;

		if (qa != qc) {
			return qa < qc;
		}

		uint64_t ra = a % b;
		uint64_t rc = c % d;

		if (ra == 0) {
			return true;
		}

		if (rc == 0) {
			return false;
		}

		/* ra / b <= rc / d is the same as d / rc <= b / ra. */
		uint64_t old_b = b;

		a = d;
		b = rc;
		c = old_b;
		d = ra;
	}
}

rr_status_t bench_decimal_parse(const char *s, unsigned decimals_max, uint64_t *num,
                                uint64_t *scale)
{
	uint64_t v = 0;
	uint64_t sc = 1;
	unsigned digits = 0;
	unsigned decimals = 0;
	bool point = false;

	for (; *s != '\0'; s++) {
		if (*s == '.' && !point) {
			point = true;
			continue;
		}

		if (*s < '0' || *s > '9' || v > (UINT64_MAX - 9u) / 10u) {
			return RR_ERR_INVALID;
		}

		if (point && ++decimals > decimals_max) {
			return RR_ERR_INVALID;
		}

		v = v * 10u + (uint64_t) (*s - '0');
		sc *= point ? 10u : 1u;
		digits++;
	}

	if (digits == 0 || (point && decimals == 0)) {
		return RR_ERR_INVALID;
	}

	*num = v;
	*scale = sc;
	return RR_OK;
}
