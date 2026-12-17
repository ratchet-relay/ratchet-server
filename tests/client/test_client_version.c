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
typedef const char *(*version_string_fn_t)(void);

/* The packing that a binding outside C relies on: dev flag, then major, minor and patch. */
static int test_packing(void)
{
	CHECK(((RRC_VERSION >> 16) & 0x7FFFu) == RRC_VERSION_MAJOR);
	CHECK(((RRC_VERSION >> 8) & 0xFFu) == RRC_VERSION_MINOR);
	CHECK((RRC_VERSION & 0xFFu) == RRC_VERSION_PATCH);
	CHECK(((RRC_VERSION & RRC_VERSION_DEV_FLAG) != 0) == (RRC_VERSION_DEV == 1));
	CHECK(RRC_VERSION_DEV_FLAG == 1u << 31);
	CHECK(rrc_version() == RRC_VERSION);
	return 0;
}

/* Whether s, from at, is "+" and hex digits to the end, or nothing. */
static int commit_or_end(const char *s)
{
	if (*s == '\0') {
		return 1;
	}

	if (*s != '+' || s[1] == '\0') {
		return 0;
	}

	for (s++; *s != '\0'; s++) {
		if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) {
			return 0;
		}
	}

	return 1;
}

/*
 * The text matches the numbers: "M.m.p" for a release; "M.m-dev" (main) or "M.m.p-dev" (a release
 * branch) with an optional "+<commit>" for a development build. cmake/rr_version_string.cmake is
 * tested per stage by client_version_string.
 */
static int test_string(void)
{
	char line[32];
	char patch[32];
	const char *s = rrc_version_string();

	CHECK(s != NULL);
	snprintf(line, sizeof(line), "%d.%d-dev", RRC_VERSION_MAJOR, RRC_VERSION_MINOR);
	snprintf(patch, sizeof(patch), "%d.%d.%d", RRC_VERSION_MAJOR, RRC_VERSION_MINOR,
	         RRC_VERSION_PATCH);

	if (RRC_VERSION_DEV == 0) {
		CHECK(strcmp(s, patch) == 0);
		return 0;
	}

	size_t line_len = strlen(line);
	size_t patch_len = strlen(patch);

	if (strncmp(s, line, line_len) == 0) {
		CHECK(commit_or_end(s + line_len));
		return 0;
	}

	CHECK(strncmp(s, patch, patch_len) == 0);
	CHECK(strncmp(s + patch_len, "-dev", 4) == 0);
	CHECK(commit_or_end(s + patch_len + 4));
	return 0;
}

/* A program that loads the library at runtime finds the functions by name, as ctypes does. */
static int test_loaded_by_name(void)
{
	rr_dl_t dl;
	rr_dl_fn_t fn = NULL;
	version_fn_t version = NULL;
	version_string_fn_t version_string = NULL;

	CHECK(rr_dl_open(RR_CLIENT_LIB, &dl) == RR_OK);

	if (rr_dl_sym(&dl, "rrc_version", &fn) != RR_OK) {
		rr_dl_close(&dl);
		fprintf(stderr, "FAIL %s:%d rrc_version is not exported\n", __FILE__, __LINE__);
		return 1;
	}

	memcpy(&version, &fn, sizeof(version));

	if (rr_dl_sym(&dl, "rrc_version_string", &fn) != RR_OK) {
		rr_dl_close(&dl);
		fprintf(stderr, "FAIL %s:%d rrc_version_string is not exported\n", __FILE__, __LINE__);
		return 1;
	}

	memcpy(&version_string, &fn, sizeof(version_string));

	uint32_t got = version();
	int same_text = strcmp(version_string(), rrc_version_string()) == 0;

	rr_dl_close(&dl);
	CHECK(got == RRC_VERSION);
	CHECK(same_text);
	return 0;
}

int main(void)
{
	CHECK(test_packing() == 0);
	CHECK(test_string() == 0);
	CHECK(test_loaded_by_name() == 0);
	puts("client_version: ok");
	return 0;
}
