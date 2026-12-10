/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testcase.h"

#include <stdio.h>
#include <string.h>

#include "testport.h"
#include "teststate.h"

/* A passed case is followed by reset, and then the shared state must be as before the case. */
static int run_one(const rrt_case_t *c, int (*reset)(void))
{
	rrt_state_t before;

	if (c->run == NULL) {
		printf("case %s: skipped, the build has no RR_TEST_HOOKS\n", c->name);
		return RRT_CASE_SKIP;
	}

	rrt_state_take(&before);

	int rc = c->run();

	if (rc == 0 && reset != NULL) {
		rc = reset();
	}

	if (rc == 0) {
		rrt_port_rewind();
	}

	if (rc == 0) {
		rc = rrt_state_check(&before, c->name);
	}

	if (rc != 0) {
		fprintf(stderr, "case %s: FAILED\n", c->name);
	}

	return rc;
}

int rrt_cases_select(const rrt_case_t *cases, size_t count, int argc, char **argv, size_t *selected)
{
	*selected = RRT_CASES_ALL;

	if (argc == 1) {
		return -1;
	}

	if (argc > 2) {
		fprintf(stderr, "usage: %s [--list | CASE]\n", argv[0]);
		return 2;
	}

	if (strcmp(argv[1], "--list") == 0) {
		for (size_t i = 0; i < count; i++) {
			puts(cases[i].name);
		}

		return 0;
	}

	for (size_t i = 0; i < count; i++) {
		if (strcmp(argv[1], cases[i].name) == 0) {
			*selected = i;
			return -1;
		}
	}

	fprintf(stderr, "unknown case: %s (--list prints the cases)\n", argv[1]);
	return 2;
}

int rrt_cases_run(const rrt_case_t *cases, size_t count, size_t selected, int (*reset)(void))
{
	rrt_port_mark();

	if (selected != RRT_CASES_ALL) {
		return run_one(&cases[selected], reset);
	}

	for (size_t i = 0; i < count; i++) {
		if (cases[i].run == NULL) {
			continue;
		}

		int rc = run_one(&cases[i], reset);

		if (rc != 0) {
			return rc;
		}
	}

	return 0;
}
