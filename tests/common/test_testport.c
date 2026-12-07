/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "testport.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int in_range(uint16_t port)
{
	return port >= RRT_PORT_FIRST && port <= RRT_PORT_LAST;
}

/* Run by the parent while the child holds theirs. */
static int check_held(uint16_t theirs, uint16_t mine_a, uint16_t mine_b)
{
	CHECK(in_range(theirs) && theirs != mine_a && theirs != mine_b);
	CHECK(rrt_port_try(theirs) == 0);
	return 0;
}

/* A port that another live process holds is never handed out, and is free again once it exits. */
static int test_other_process(uint16_t mine_a, uint16_t mine_b)
{
	int fds[2];
	uint16_t theirs = 0;

	CHECK(pipe(fds) == 0);

	pid_t pid = fork();

	CHECK(pid >= 0);

	if (pid == 0) {
		uint16_t p = rrt_port_reserve();

		if (write(fds[1], &p, sizeof(p)) != (ssize_t) sizeof(p)) {
			_exit(2);
		}

		for (;;) {
			pause();
		}
	}

	/* The child is ended on every path: a live child would hold the output of ctest open. */
	int rc = read(fds[0], &theirs, sizeof(theirs)) == (ssize_t) sizeof(theirs) ? 0 : 1;

	if (rc == 0) {
		rc = check_held(theirs, mine_a, mine_b);
	}

	CHECK(kill(pid, SIGKILL) == 0 && waitpid(pid, NULL, 0) == pid);
	CHECK(rc == 0);
	CHECK(rrt_port_try(theirs) == 1);
	CHECK(close(fds[0]) == 0 && close(fds[1]) == 0);
	return 0;
}

/* Ports taken after the mark are handed out again after a rewind; a, held before it, never. */
static int test_rewind(uint16_t a)
{
	rrt_port_mark();

	uint16_t c = rrt_port_reserve();
	uint16_t d = rrt_port_reserve();

	CHECK(c != 0 && d != 0 && c != d && c != a && d != a);
	rrt_port_rewind();

	uint16_t again = rrt_port_reserve();

	CHECK(again == c || again == d);
	CHECK(rrt_port_try(again == c ? d : c) == 1);

	uint16_t fresh = rrt_port_reserve();

	CHECK(fresh != 0 && fresh != a && fresh != c && fresh != d);
	return 0;
}

int main(void)
{
	uint16_t a = rrt_port_reserve();
	uint16_t b = rrt_port_reserve();

	CHECK(in_range(a) && in_range(b) && a != b);
	CHECK(rrt_port_try(a) == 1);

	if (test_other_process(a, b) != 0 || test_rewind(a) != 0) {
		return 1;
	}

	puts("testport ok");
	return 0;
}
