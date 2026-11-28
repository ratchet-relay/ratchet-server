#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "core/log.h"
#include "platform/clock.h"
#include "platform/dir.h"
#include "testcluster.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_topics"

/* Run rr_topics with the arguments and return its exit code, or -1 when it did not exit. */
static int run(const char *who, uint16_t port, const char *args)
{
	char cert[160];
	char key[160];
	char ca[160];
	char cmd[1024];
	int st;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	snprintf(cmd, sizeof(cmd),
	         "%s %s --host 127.0.0.1 --port %u --cert %s --key %s --ca %s "
	         "--timeout 20 >/dev/null 2>&1",
	         RR_TOPICS_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* No connection: only the arguments are checked. */
static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >/dev/null 2>&1", RR_TOPICS_PATH, args);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static rr_status_t count_visit(const char *name, void *ctx)
{
	if (name[0] == 'p') {
		(*(int *) ctx)++;
	}

	return RR_OK;
}

static int segment_files(int node, const char *topic)
{
	char dir[160];
	int n = 0;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/%s", node + 1, topic);

	if (rr_dir_list(dir, count_visit, &n) != RR_OK) {
		return -1;
	}

	return n;
}

static int wait_leader(void)
{
	for (int i = 0; i < 600; i++) {
		if (tc_leader() >= 0) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int test_usage(void)
{
	CHECK(run_plain("") == 2);
	CHECK(run_plain("--help") == 0);
	CHECK(run_plain("nonsense") == 2);
	CHECK(run_plain("create-topic --help") == 0);
	CHECK(run_plain("create-topic") == 2);
	CHECK(run_plain("create-topic a b") == 2);
	CHECK(run_plain("create-topic --partitions 0 a") == 2);
	CHECK(run_plain("create-topic --partitions x a") == 2);
	CHECK(run_plain("create-topic --retention 5x a") == 2);
	CHECK(run_plain("create-topic --max-message-bytes 1mb a") == 2);
	CHECK(run_plain("create-topic --bogus a") == 2);
	CHECK(run_plain("create-topic --port 0 a") == 2);

	/* A name that is fine, with no certificate files. */
	CHECK(run_plain("create-topic a") == 2);
	return 0;
}

static int test_create(void)
{
	int leader;
	uint32_t id = 0;

	CHECK(wait_leader() == 0);
	leader = tc_leader();

	CHECK(run("admin", tc_ports[leader],
	          "create-topic --partitions 2 --retention 7d --segment-bytes 64MB "
	          "--max-message-bytes 2MB --no-encryption orders") == 0);

	for (int i = 0; i < 100 && rr_server_topic_find(tc_srv[leader], "orders", &id) != RR_OK; i++) {
		rr_clock_sleep_ms(50);
	}

	CHECK(rr_server_topic_find(tc_srv[leader], "orders", &id) == RR_OK && id == 1);
	CHECK(segment_files(leader, "orders") == 2);

	/* Through a follower: the tool follows the redirect. Forever and 0 are retention values. */
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "create-topic --retention forever --server-id '" TC_NODE_PREFIX "*' a1") == 0);
	CHECK(rr_server_topic_find(tc_srv[leader], "a1", &id) == RR_OK);
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "create-topic --retention 0 --no-encryption payments") == 0);
	CHECK(rr_server_topic_find(tc_srv[leader], "payments", &id) == RR_OK);

	/* A taken name and a principal with no admin right are refused by the server. */
	CHECK(run("admin", tc_ports[leader], "create-topic orders") == 1);
	CHECK(run("user", tc_ports[leader], "create-topic audit") == 1);
	CHECK(rr_server_topic_find(tc_srv[leader], "audit", &id) == RR_ERR_NOT_FOUND);

	/* A wrong server id is refused before any request. */
	CHECK(run("admin", tc_ports[leader], "create-topic --server-id " TC_NODE_PREFIX "9 other") ==
	      1);
	return 0;
}

int main(void)
{
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		rc = test_usage();
	}

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_create();
	}

	tc_stop();
	printf(rc == 0 ? "rr_topics: all tests passed\n" : "rr_topics: FAILED\n");
	return rc;
}
