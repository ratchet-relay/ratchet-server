/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/platform/dl.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

typedef uint32_t (*version_fn_t)(void);

/* The packing that a binding outside C relies on: major in the high half, minor in the low. */
static int test_packing(void)
{
	CHECK(RRC_VERSION >> 16 == RRC_VERSION_MAJOR);
	CHECK((RRC_VERSION & 0xFFFFu) == RRC_VERSION_MINOR);
	CHECK(rrc_version() == RRC_VERSION);
	return 0;
}

/* A program that loads the library at runtime finds the function by name, as ctypes does. */
static int test_loaded_by_name(void)
{
	rr_dl_t dl;
	rr_dl_fn_t fn = NULL;
	version_fn_t version = NULL;

	CHECK(rr_dl_open(RR_CLIENT_LIB, &dl) == RR_OK);

	if (rr_dl_sym(&dl, "rrc_version", &fn) != RR_OK) {
		rr_dl_close(&dl);
		fprintf(stderr, "FAIL %s:%d rrc_version is not exported\n", __FILE__, __LINE__);
		return 1;
	}

	memcpy(&version, &fn, sizeof(version));

	uint32_t got = version();

	rr_dl_close(&dl);
	CHECK(got == RRC_VERSION);
	return 0;
}

int main(void)
{
	CHECK(test_packing() == 0);
	CHECK(test_loaded_by_name() == 0);
	puts("client_version: ok");
	return 0;
}
