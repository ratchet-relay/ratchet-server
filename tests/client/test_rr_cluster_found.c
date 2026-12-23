/* SPDX-License-Identifier: AGPL-3.0-only */

/* What rr_cluster does when a step of a founding or of a join fails half way. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "fakeserver.h"
#include "ratchet/core/log.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/dir.h"
#include "testcase.h"
#include "testcluster.h"
#include "testpki.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			show_last_run();                                                                       \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_cluster_found"
#define OUT ROOT "/out.txt"

static char last_cmd[1024];
static int last_exit = -1;

static size_t read_output(char *buf, size_t cap)
{
	FILE *f = fopen(OUT, "rb");
	size_t n = 0;

	if (f != NULL) {
		n = fread(buf, 1, cap - 1u, f);
		fclose(f);
	}

	buf[n] = '\0';
	return n;
}

static void show_last_run(void)
{
	char buf[4096];

	if (last_cmd[0] != '\0') {
		(void) read_output(buf, sizeof(buf));
		fprintf(stderr, "last run: %s\nexit %d, output:\n%s\n", last_cmd, last_exit, buf);
	}
}

static int output_has(const char *text)
{
	char buf[4096];

	(void) read_output(buf, sizeof(buf));
	return strstr(buf, text) != NULL;
}

/* Run rr_cluster as who. Returns the exit code, or 128 and the signal number as a shell does. */
static int run_tool(const char *who, const char *args)
{
	snprintf(last_cmd, sizeof(last_cmd),
	         "%s %s --cert=" ROOT "/%s.crt --key=" ROOT "/%s.key --ca=" ROOT "/ca.crt >" OUT
	         " 2>&1",
	         RR_CLUSTER_PATH, args, who, who);

	/* NOLINTNEXTLINE(bugprone-command-processor): a fixed command line, as in the other runs. */
	int st = system(last_cmd);

	last_exit = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	return last_exit;
}

/* The first node cannot save the list: a folder is in the way of the file it writes. */
static int first_commit_refused(void)
{
	char args[256];
	char failed[64];

	CHECK(tc_start_forming(3) == 0);
	snprintf(args, sizeof(args),
	         "start-cluster --node=127.0.0.1:%u --node=127.0.0.1:%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[1], (unsigned) tc_ports[2]);

	/* Control: a founding that fails one step earlier, at FOUND_PREPARE, exits 1. */
	CHECK(run_tool("user", args) == 1 && output_has("failed FOUND_PREPARE"));

	CHECK(rr_dir_create_all(ROOT "/n1/txlog/0/meta.mta.tmp") == RR_OK);
	(void) run_tool("admin", args);
	snprintf(failed, sizeof(failed), "127.0.0.1:%u failed FOUND_COMMIT", (unsigned) tc_ports[0]);
	CHECK(output_has(failed));
	CHECK(last_exit == 1);

	/* INTERNAL can follow a save that went through: the tool cannot say that nothing is saved. */
	CHECK(output_has("may have saved") && !output_has("nothing is saved"));
	return 0;
}

static int test_first_commit_refused(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = first_commit_refused();

	tc_stop();
	return rc;
}

static int make_fake_pki(void)
{
	rrt_ca_t ca;

	CHECK(rr_dir_create_all(ROOT) == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr cluster found test ca") == 0);

	int rc = rrt_ca_write(&ca, ROOT "/ca.crt");

	rc |= rrt_issue(&ca, TC_ADMIN, ROOT "/admin.crt", ROOT "/admin.key");
	rc |= rrt_issue(&ca, TC_NODE_PREFIX "fake", ROOT "/server.crt", ROOT "/server.key");
	rrt_ca_free(&ca);
	return rc;
}

/*
 * The first node takes FOUND_COMMIT and goes away with no answer, as a node that saved the list
 * and restarts. The tool cannot know that nothing is saved, so it must not say so.
 */
static int test_first_commit_unanswered(void)
{
	enum { N = 3 };
	static uint8_t ok[3][RR_NET_FOUND_ID_BYTES];

	for (uint32_t id = 1; id < 3; id++) {
		rr_net_found_id_encode(id, ok[id]);
	}

	const fs_step_t first[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_PREPARE},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[1], .len = sizeof(ok[1])},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_COMMIT},
	    {.op = FS_UNLISTEN},
	    {.op = FS_CLOSE},
	};
	/* What the tool sends to the other nodes after the lost answer is its own choice. */
	const fs_step_t other[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_PREPARE},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[1], .len = sizeof(ok[1])},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_ABORT},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[2], .len = sizeof(ok[2])},
	};
	fs_t fs[N];
	char args[256];
	int prepared = 0;
	int aborted = 0;

	CHECK(make_fake_pki() == 0);

	for (int i = 0; i < N; i++) {
		CHECK(fs_listen(&fs[i]) == 0);
	}

	for (int i = 0; i < N; i++) {
		CHECK(fs_start(&fs[i], ROOT "/server.crt", ROOT "/server.key", ROOT "/ca.crt",
		               i == 0 ? first : other,
		               i == 0 ? sizeof(first) / sizeof(first[0])
		                      : sizeof(other) / sizeof(other[0])) == 0);
	}

	snprintf(args, sizeof(args),
	         "start-cluster --timeout=3 --healthy-wait=1 --node=127.0.0.1:%u --node=127.0.0.1:%u "
	         "--node=127.0.0.1:%u",
	         (unsigned) fs[0].port, (unsigned) fs[1].port, (unsigned) fs[2].port);
	(void) run_tool("admin", args);

	int first_rc = fs_join(&fs[0]);

	for (int i = 1; i < N; i++) {
		(void) fs_join(&fs[i]);
		prepared += atomic_load(&fs[i].done) >= 3u;
		aborted += atomic_load(&fs[i].done) >= 5u;
	}

	CHECK(first_rc == 0 && prepared == N - 1);
	CHECK(aborted == N - 1);
	CHECK(output_has("failed FOUND_COMMIT"));
	CHECK(!output_has("nothing is saved"));
	CHECK(output_has("may have saved"));
	CHECK(last_exit == 3);
	return 0;
}

/* A commit refused before the save proves that the node saved nothing: the tool still says so. */
static int test_first_commit_mismatch(void)
{
	enum { N = 3 };
	static uint8_t ok[4][RR_NET_FOUND_ID_BYTES];
	static uint8_t mismatch[RR_NET_ERROR_BYTES];
	const rr_net_error_t refused = {2, RR_NET_ERR_FOUND_MISMATCH};

	for (uint32_t id = 1; id < 4; id++) {
		rr_net_found_id_encode(id, ok[id]);
	}

	rr_net_error_encode(&refused, mismatch);

	const fs_step_t first[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_PREPARE},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[1], .len = sizeof(ok[1])},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_COMMIT},
	    {.op = FS_SEND, .type = RR_NET_FRAME_ERROR, .data = mismatch, .len = sizeof(mismatch)},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_ABORT},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[3], .len = sizeof(ok[3])},
	};
	const fs_step_t other[] = {
	    {.op = FS_ACCEPT},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_PREPARE},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[1], .len = sizeof(ok[1])},
	    {.op = FS_EXPECT, .type = RR_NET_FRAME_FOUND_ABORT},
	    {.op = FS_SEND, .type = RR_NET_FRAME_FOUND_OK, .data = ok[2], .len = sizeof(ok[2])},
	};
	fs_t fs[N];
	char args[256];
	int ran = 0;

	CHECK(make_fake_pki() == 0);

	for (int i = 0; i < N; i++) {
		CHECK(fs_listen(&fs[i]) == 0);
	}

	for (int i = 0; i < N; i++) {
		CHECK(fs_start(&fs[i], ROOT "/server.crt", ROOT "/server.key", ROOT "/ca.crt",
		               i == 0 ? first : other,
		               i == 0 ? sizeof(first) / sizeof(first[0])
		                      : sizeof(other) / sizeof(other[0])) == 0);
	}

	snprintf(args, sizeof(args),
	         "start-cluster --timeout=3 --healthy-wait=1 --node=127.0.0.1:%u --node=127.0.0.1:%u "
	         "--node=127.0.0.1:%u",
	         (unsigned) fs[0].port, (unsigned) fs[1].port, (unsigned) fs[2].port);
	(void) run_tool("admin", args);

	for (int i = 0; i < N; i++) {
		ran += fs_join(&fs[i]) == 0;
	}

	/* Every script ran to its end: each node got the abort. */
	CHECK(ran == N);
	CHECK(output_has("failed FOUND_COMMIT"));
	CHECK(output_has("nothing is saved") && !output_has("may have saved"));
	CHECK(last_exit == 1);
	return 0;
}

/* One ctest per entry: rr_add_case_tests reads the names, one entry on a line. */
/* clang-format off */
static const rrt_case_t cases[] = {
    RRT_CASE(first_commit_refused),
    RRT_CASE(first_commit_unanswered),
    RRT_CASE(first_commit_mismatch),
};
/* clang-format on */

int main(int argc, char **argv)
{
	size_t count = sizeof(cases) / sizeof(cases[0]);
	size_t selected;
	int rc = rrt_cases_select(cases, count, argc, argv, &selected);

	if (rc >= 0) {
		return rc;
	}

	rr_log_set_level(RR_LOG_ERROR);
	rc = rrt_cases_run(cases, count, selected, NULL);

	if (rc == 0) {
		puts("rr_cluster_found: ok");
	}

	return rc;
}
