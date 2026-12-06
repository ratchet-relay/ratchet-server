/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_load(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec;

	spec.path = EXT_PROTOBUF;
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);
	CHECK(rr_ext_count(m) == 1);
	CHECK(strstr(rr_ext_path(m, 0), "rr_protobuf") != NULL);
	rr_ext_unload(m);
	return 0;
}

int main(void)
{
	return test_load();
}
