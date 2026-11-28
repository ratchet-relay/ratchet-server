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

#define ROOT "testdata/rr_topic"

/* Run rr_topic with the arguments and return its exit code, or -1 when it did not exit. */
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
	         RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

#define OUT_FILE ROOT "/out.txt"

/* Like run, with the output of the tool in out. */
static int run_out(const char *who, uint16_t port, const char *args, char *out, size_t cap)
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
	         "--timeout 20 >" OUT_FILE " 2>/dev/null",
	         RR_TOPIC_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	out[0] = '\0';

	FILE *f = fopen(OUT_FILE, "r");

	if (f != NULL) {
		size_t n = fread(out, 1, cap - 1, f);

		out[n] = '\0';
		fclose(f);
	}

	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* No connection: only the arguments are checked. */
static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >/dev/null 2>&1", RR_TOPIC_PATH, args);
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

static int test_list(void)
{
	char out[4096];
	int leader = tc_leader();
	uint16_t port = tc_ports[leader];

	/* The bootstrap admin sees every topic, sorted by name. */
	CHECK(run_out("admin", port, "list-topics", out, sizeof(out)) == 0);
	CHECK(strstr(out, "NAME") != NULL && strstr(out, "MESSAGES") != NULL);
	CHECK(strstr(out, "a1") != NULL && strstr(out, "orders") != NULL &&
	      strstr(out, "payments") != NULL);
	CHECK(strstr(out, "a1") < strstr(out, "orders") &&
	      strstr(out, "orders") < strstr(out, "payments"));
	CHECK(strstr(out, "forever") != NULL && strstr(out, "7d") != NULL);

	/* A pattern, and any node answers. */
	CHECK(run_out("admin", port, "list-topics 'o*'", out, sizeof(out)) == 0);
	CHECK(strstr(out, "orders") != NULL && strstr(out, "a1") == NULL &&
	      strstr(out, "payments") == NULL);

	/* A follower applies the entries a little later than the leader. */
	for (int i = 0; i < 100; i++) {
		CHECK(run_out("admin", tc_ports[(leader + 1) % TC_NODES],
		              "list-topics --server-id '" TC_NODE_PREFIX "*' '*'", out, sizeof(out)) == 0);

		if (strstr(out, "payments") != NULL) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	CHECK(strstr(out, "payments") != NULL);

	/* A principal with no rule sees no topic. */
	CHECK(run_out("user", port, "list-topics", out, sizeof(out)) == 0);
	CHECK(strstr(out, "orders") == NULL && strstr(out, "NAME") == NULL);

	/* One topic with all its settings. */
	CHECK(run_out("admin", port, "list-topic orders", out, sizeof(out)) == 0);
	CHECK(strstr(out, "name:              orders") != NULL);
	CHECK(strstr(out, "partitions:        2") != NULL);
	CHECK(strstr(out, "max message bytes: 2MB") != NULL);
	CHECK(strstr(out, "segment bytes:     64MB") != NULL);
	CHECK(strstr(out, "retention:         7d") != NULL);
	CHECK(strstr(out, "encrypted:         no") != NULL);
	CHECK(strstr(out, "messages:          0") != NULL);
	CHECK(run("admin", port, "list-topic nosuch") == 1);
	CHECK(run("user", port, "list-topic orders") == 1);
	CHECK(run("admin", port, "list-topic 'o*'") == 2);
	return 0;
}

static int test_list_usage(void)
{
	CHECK(run_plain("list-topics --help") == 0);
	CHECK(run_plain("list-topic --help") == 0);
	CHECK(run_plain("list-topics a b") == 2);
	CHECK(run_plain("list-topic") == 2);
	CHECK(run_plain("list-topic a b") == 2);
	CHECK(run_plain("list-topics --bogus") == 2);
	CHECK(run_plain("list-topics --port 0") == 2);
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
		rc = test_list_usage();
	}

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_create();
	}

	if (rc == 0) {
		rc = test_list();
	}

	tc_stop();
	printf(rc == 0 ? "rr_topic: all tests passed\n" : "rr_topic: FAILED\n");
	return rc;
}
