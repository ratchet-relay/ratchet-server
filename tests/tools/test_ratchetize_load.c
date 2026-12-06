/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/abi/ext.h"

int main(int argc, char **argv)
{
	rr_ext_spec_t spec;
	rr_ext_manager_t *m = NULL;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <module>\n", argv[0]);
		return 2;
	}

	spec.path = argv[1];

	if (rr_ext_load(&spec, 1, NULL, &m) != RR_OK || m == NULL) {
		fprintf(stderr, "load failed: %s\n", argv[1]);
		return 1;
	}

	rr_ext_unload(m);
	puts("ratchetize load: ok");
	return 0;
}
