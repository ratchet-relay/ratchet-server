/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/setting_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_round_trip(void)
{
	uint8_t buf[RR_SETTING_PAYLOAD_BYTES];
	rr_setting_change_t in = {.key = 2, .value = 0x1122334455667788ull};
	rr_setting_change_t out;

	CHECK(rr_setting_encode(&in, buf) == RR_OK);
	CHECK(rr_setting_decode(buf, sizeof(buf), &out) == RR_OK);
	CHECK(out.key == 2 && out.value == 0x1122334455667788ull);
	CHECK(buf[0] == 1 && buf[2] == 2 && buf[3] == 0 && buf[4] == 0x88 && buf[11] == 0x11);
	return 0;
}

static int test_refused(void)
{
	uint8_t buf[RR_SETTING_PAYLOAD_BYTES];
	rr_setting_change_t in = {.key = 1, .value = 5};
	rr_setting_change_t out;

	CHECK(rr_setting_encode(&in, buf) == RR_OK);
	CHECK(rr_setting_decode(buf, sizeof(buf) - 1, &out) == RR_ERR_CORRUPT);
	CHECK(rr_setting_decode(buf, sizeof(buf) + 1, &out) == RR_ERR_CORRUPT);

	buf[0] = 2;
	CHECK(rr_setting_decode(buf, sizeof(buf), &out) == RR_ERR_CORRUPT);
	buf[0] = 1;
	buf[1] = 1;
	CHECK(rr_setting_decode(buf, sizeof(buf), &out) == RR_ERR_CORRUPT);
	buf[1] = 0;
	buf[2] = 0;
	CHECK(rr_setting_decode(buf, sizeof(buf), &out) == RR_ERR_CORRUPT);

	in.key = 0;
	CHECK(rr_setting_encode(&in, buf) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	if (test_round_trip() != 0 || test_refused() != 0) {
		return 1;
	}

	puts("setting_payload ok");
	return 0;
}
