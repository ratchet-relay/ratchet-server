/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTCASE_H
#define RRT_TESTCASE_H

#include <stddef.h>

/* The exit code that ctest reads as a skip (SKIP_RETURN_CODE in rr_add_case_tests). */
#define RRT_CASE_SKIP 77

/* One test case of a binary. run is NULL when the build leaves the case out. */
typedef struct rrt_case {
	const char *name;
	int (*run)(void);
} rrt_case_t;

/*
 * A case table entry. CMake (rr_add_case_tests) reads the names from these macros, so each entry
 * stays on one line: RRT_CASE(name) runs test_name, RRT_HOOK_CASE(name) only with RR_TEST_HOOKS.
 */
#define RRT_CASE(name) {#name, test_##name}
#ifdef RR_TEST_HOOKS
#define RRT_HOOK_CASE(name) RRT_CASE(name)
#else
#define RRT_HOOK_CASE(name) {#name, NULL}
#endif

/* RRT_CASES_ALL as the selection of rrt_cases_run: every case, in order. */
#define RRT_CASES_ALL ((size_t) -1)

/*
 * Reads the arguments before any setup. No argument selects every case; one name selects that
 * case. Returns -1 to go on with *selected set, or the exit code: 0 after --list printed the
 * names, 2 for a usage error or an unknown name.
 */
int rrt_cases_select(const rrt_case_t *cases, size_t count, int argc, char **argv,
                     size_t *selected);

/*
 * Runs the selected case, or every case in order until the first failure. After a case passes,
 * reset (when not NULL) ends what the case left running, and the case fails when reset returns
 * nonzero or the state shared by the process (memory per tag, tag limits, extension hooks) differs
 * from before it. RRT_CASE_SKIP for a selected case that the build left out. Returns the exit code.
 */
int rrt_cases_run(const rrt_case_t *cases, size_t count, size_t selected, int (*reset)(void));

#endif
