/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "testcluster.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_acl"
#define OUT ROOT "/out.txt"
#define SVC "spiffe://rr.test/svc/*"
#define SVC_A "spiffe://rr.test/svc/a"
#define OPS "spiffe://rr.test/ops"

#define PUB 1u
#define CON 2u
#define ADM 4u

/* Run rr_acl with the arguments, keep the output in OUT, and return the exit code or -1. */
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
	         "--timeout 20 >" OUT " 2>&1",
	         RR_ACL_PATH, args, (unsigned) port, cert, key, ca);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* No connection: only the arguments are checked. */
static int run_plain(const char *args)
{
	char cmd[512];
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s >" OUT " 2>&1", RR_ACL_PATH, args);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int output_has(const char *text)
{
	char buf[4096];
	FILE *f = fopen(OUT, "r");
	size_t n;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	return strstr(buf, text) != NULL;
}

static int wait_leader(void)
{
	for (int i = 0; i < 600; i++) {
		if (tc_cluster_leader() >= 0) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int allowed(int leader, const char *principal, const char *topic, uint8_t action)
{
	return tc_authorize(leader, principal, topic, action);
}

static int test_usage(void)
{
	CHECK(run_plain("") == 2);
	CHECK(run_plain("--help") == 0);
	CHECK(run_plain("nonsense") == 2);
	CHECK(run_plain("create-principal --help") == 0);
	CHECK(output_has("consume, admin, monitor or all (all has no monitor)"));
	CHECK(run_plain("alter-principal --help") == 0);
	CHECK(output_has("publish, consume, admin, monitor or all (all has"));
	CHECK(run_plain("drop-principal --help") == 0);

	CHECK(run_plain("create-principal " SVC) == 2);
	CHECK(run_plain("create-principal --grant orders:publish") == 2);
	CHECK(run_plain("create-principal --grant orders:publish a b") == 2);
	CHECK(run_plain("create-principal --grant orders " SVC) == 2);
	CHECK(run_plain("create-principal --grant orders: " SVC) == 2);
	CHECK(run_plain("create-principal --grant :publish " SVC) == 2);
	CHECK(run_plain("create-principal --grant orders:write " SVC) == 2);
	CHECK(run_plain("create-principal --grant a*b:publish " SVC) == 2);
	CHECK(run_plain("create-principal --grant orders:publish 'a*b'") == 2);
	CHECK(run_plain("create-principal --bogus " SVC) == 2);

	CHECK(run_plain("alter-principal " SVC) == 2);
	CHECK(run_plain("alter-principal --revoke orders " SVC) == 2);
	CHECK(run_plain("alter-principal --force " SVC) == 2);
	CHECK(run_plain("drop-principal") == 2);
	CHECK(run_plain("drop-principal a b") == 2);

	/* Good arguments with no certificate files. */
	CHECK(run_plain("create-principal --grant orders:publish " SVC) == 2);
	return 0;
}

static int test_create(void)
{
	int leader;

	CHECK(wait_leader() == 0);
	leader = tc_cluster_leader();

	CHECK(run("admin", tc_ports[leader],
	          "create-principal --grant 'orders*:publish,consume' --grant billing:admin '" SVC
	          "'") == 0);
	CHECK(output_has("granted 2 rule(s)"));
	CHECK(tc_acl_version(leader) == 1);
	CHECK(allowed(leader, SVC_A, "orders1", PUB) && allowed(leader, SVC_A, "orders1", CON));
	CHECK(allowed(leader, SVC_A, "billing", ADM));
	CHECK(!allowed(leader, SVC_A, "billing", PUB) && !allowed(leader, SVC_A, "orders1", ADM));

	/* Run again: no new entry and no new version. */
	CHECK(run("admin", tc_ports[leader],
	          "create-principal --grant 'orders*:publish,consume' --grant billing:admin '" SVC
	          "'") == 0);
	CHECK(output_has("no change"));
	CHECK(tc_acl_version(leader) == 1);

	/* Through a follower: the tool follows the redirect. */
	CHECK(run("admin", tc_ports[(leader + 1) % TC_NODES],
	          "create-principal --server-id '" TC_NODE_PREFIX "*' --grant audit:all '" OPS
	          "'") == 0);
	CHECK(tc_acl_version(leader) == 2);
	CHECK(allowed(leader, OPS, "audit", PUB | CON | ADM));

	/* A principal without full admin is refused. */
	CHECK(run("user", tc_ports[leader], "create-principal --grant x:publish 'spiffe://other'") ==
	      1);
	CHECK(tc_acl_version(leader) == 2);
	return 0;
}

static int test_alter(void)
{
	int leader = tc_cluster_leader();

	CHECK(leader >= 0);

	/* Grant and revoke in one change, shown before and after. */
	CHECK(run("admin", tc_ports[leader],
	          "alter-principal --grant payments:consume --revoke orders*:publish '" SVC "'") == 0);
	CHECK(output_has("before:") && output_has("after") && output_has("payments"));
	CHECK(tc_acl_version(leader) == 3);
	CHECK(allowed(leader, SVC_A, "payments", CON));
	CHECK(!allowed(leader, SVC_A, "orders1", PUB) && allowed(leader, SVC_A, "orders1", CON));

	/* A revoke of a rule that does not exist fails the whole change, grants included. */
	CHECK(run("admin", tc_ports[leader],
	          "alter-principal --grant shipping:publish --revoke missing:publish '" SVC "'") == 1);
	CHECK(tc_acl_version(leader) == 3);
	CHECK(!allowed(leader, SVC_A, "shipping", PUB));

	/* A change that changes nothing says so. */
	CHECK(run("admin", tc_ports[leader], "alter-principal --grant payments:consume '" SVC "'") ==
	      0);
	CHECK(output_has("no change"));
	CHECK(tc_acl_version(leader) == 3);
	return 0;
}

static int test_drop(void)
{
	int leader = tc_cluster_leader();

	CHECK(leader >= 0);

	/* A principal that has no rules. */
	CHECK(run("admin", tc_ports[leader], "drop-principal spiffe://nobody") == 1);
	CHECK(tc_acl_version(leader) == 3);

	CHECK(run("admin", tc_ports[leader], "drop-principal '" SVC "'") == 0);
	CHECK(output_has("removed the rules"));
	CHECK(tc_acl_version(leader) == 4);
	CHECK(!allowed(leader, SVC_A, "payments", CON) && !allowed(leader, SVC_A, "billing", ADM));
	CHECK(allowed(leader, OPS, "audit", PUB));

	/* The user becomes the only full admin, so the bootstrap admin is off. */
	CHECK(run("admin", tc_ports[leader], "create-principal --grant '*:admin' '" TC_USER "'") == 0);
	CHECK(tc_acl_version(leader) == 5);
	CHECK(run("admin", tc_ports[leader], "drop-principal '" OPS "'") == 1);
	CHECK(tc_acl_version(leader) == 5);

	/* Neither drop nor alter removes the last full-admin rule without --force. */
	CHECK(run("user", tc_ports[leader], "drop-principal '" TC_USER "'") == 1);
	CHECK(output_has("--force"));
	CHECK(run("user", tc_ports[leader], "alter-principal --revoke '*:admin' '" TC_USER "'") == 1);
	CHECK(output_has("--force"));
	CHECK(run("user", tc_ports[leader],
	          "alter-principal --grant x:publish --revoke '*:admin' '" TC_USER "'") == 1);
	CHECK(tc_acl_version(leader) == 5);
	CHECK(allowed(leader, TC_USER, "*", ADM) && !allowed(leader, TC_USER, "x", PUB));

	/* With another full admin, a revoke of one of them goes through. */
	CHECK(run("user", tc_ports[leader], "create-principal --grant '*:admin' '" OPS "'") == 0);
	CHECK(run("user", tc_ports[leader], "alter-principal --revoke '*:admin' '" OPS "'") == 0);
	CHECK(tc_acl_version(leader) == 7);
	CHECK(!allowed(leader, OPS, "*", ADM));
	CHECK(run("user", tc_ports[leader], "alter-principal --revoke '*:admin' '" TC_USER "'") == 1);
	CHECK(tc_acl_version(leader) == 7);

	/* Taking admin away and giving it back in one change keeps a full admin. */
	CHECK(run("user", tc_ports[leader],
	          "alter-principal --revoke '*:admin' --grant '*:admin,publish' '" TC_USER "'") == 0);
	CHECK(tc_acl_version(leader) == 8);

	/* With --force the last rule goes, and the bootstrap admin works again. */
	CHECK(run("user", tc_ports[leader],
	          "alter-principal --force --revoke '*:admin,publish' '" TC_USER "'") == 0);
	CHECK(tc_acl_version(leader) == 9);
	CHECK(!allowed(leader, TC_USER, "*", ADM) && allowed(leader, TC_ADMIN, "*", ADM));

	CHECK(run("admin", tc_ports[leader], "create-principal --grant '*:admin' '" TC_USER "'") == 0);
	CHECK(run("user", tc_ports[leader], "drop-principal --force '" TC_USER "'") == 0);
	CHECK(output_has("last rule that gives full admin"));
	CHECK(tc_acl_version(leader) == 11);
	CHECK(allowed(leader, TC_ADMIN, "*", ADM));

	/* With another full admin, drop needs no --force. */
	CHECK(run("admin", tc_ports[leader], "create-principal --grant '*:admin' '" TC_USER "'") == 0);
	CHECK(run("user", tc_ports[leader], "create-principal --grant '*:admin' '" OPS "'") == 0);
	CHECK(tc_acl_version(leader) == 13);
	CHECK(run("user", tc_ports[leader], "drop-principal '" TC_USER "'") == 0);
	CHECK(tc_acl_version(leader) == 14);

	/* The user has no rule now, so it cannot change rules. */
	CHECK(run("user", tc_ports[leader], "drop-principal '" OPS "'") == 1);
	CHECK(tc_acl_version(leader) == 14);
	return 0;
}

/* A topic admin uses the same commands inside its scope; the server refuses the rest. */
static int test_scoped(void)
{
	CHECK(wait_leader() == 0);

	int leader = tc_cluster_leader();
	uint16_t port = tc_ports[leader];

	CHECK(run("admin", port, "create-principal --grant 'orders.*:admin' '" TC_USER "'") == 0);
	CHECK(tc_acl_version(leader) == 1);
	CHECK(run("user", port, "create-principal --grant orders.eu:publish '" SVC_A "'") == 0);
	CHECK(tc_acl_version(leader) == 2 && allowed(leader, SVC_A, "orders.eu", PUB));
	CHECK(run("user", port,
	          "alter-principal --grant orders.us:consume --revoke orders.eu:publish '" SVC_A
	          "'") == 0);
	CHECK(tc_acl_version(leader) == 3 && allowed(leader, SVC_A, "orders.us", CON));
	CHECK(!allowed(leader, SVC_A, "orders.eu", PUB));
	CHECK(run("user", port, "create-principal --grant '*:publish' '" OPS "'") == 1);
	CHECK(tc_acl_version(leader) == 3);
	CHECK(run("user", port, "drop-principal '" SVC_A "'") == 0);
	CHECK(tc_acl_version(leader) == 4 && !allowed(leader, SVC_A, "orders.us", CON));

	/* A principal with a rule outside the scope is not dropped. */
	CHECK(run("admin", port,
	          "create-principal --grant payments:publish --grant orders.eu:publish '" OPS
	          "'") == 0);
	CHECK(tc_acl_version(leader) == 5);
	CHECK(run("user", port, "drop-principal '" OPS "'") == 1);
	CHECK(tc_acl_version(leader) == 5 && allowed(leader, OPS, "payments", PUB));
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

	if (rc == 0) {
		rc = test_alter();
	}

	if (rc == 0) {
		rc = test_drop();
	}

	tc_stop();

	if (rc == 0) {
		rc = tc_setup(ROOT);
	}

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_scoped();
	}

	tc_stop();
	printf(rc == 0 ? "rr_acl: all tests passed\n" : "rr_acl: FAILED\n");
	return rc;
}
