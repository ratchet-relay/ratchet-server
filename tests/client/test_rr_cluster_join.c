/* SPDX-License-Identifier: AGPL-3.0-only */

/* What rr_cluster add-node does with a node that already has a saved member list. */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "testcase.h"
#include "testcluster.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			show_last_run();                                                                       \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rr_cluster_join"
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

/* Connect as the admin. The options stay with the caller. */
static int connect_admin(uint16_t port, rrc_options_t **o, rrc_conn_t **c)
{
	CHECK(rrc_options_new(o) == RRC_OK);
	CHECK(rrc_options_set_node(*o, "127.0.0.1", port) == RRC_OK);
	CHECK(rrc_options_set_tls(*o, ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt") == RRC_OK);
	CHECK(rrc_connect(*o, c) == RRC_OK);
	return 0;
}

/* An add-node that ended after the joiner saved its list, before MEMBER_ADD: a new run adds it. */
static int add_node_again(bool restart)
{
	char args[128];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_found_joiner_t *j = NULL;
	int32_t id = 0;

	CHECK(tc_start() == 0);
	CHECK(tc_start_joiner() == 0);
	CHECK(connect_admin(tc_ports[0], &o, &c) == 0);
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", tc_ports[TC_NODES], &j) == RRC_OK);
	CHECK(j != NULL && j->prepared);
	CHECK(tc_wait_joiner_member() == 0);

	if (restart) {
		tc_stop_node(TC_NODES);
		CHECK(tc_resume_joiner() == 0);
	}

	snprintf(args, sizeof(args), "add-node --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[TC_NODES]);

	if (run_tool("admin", args) != 0) {
		/* Control: the step that the first run missed goes through with the joiner as it is. */
		rrc_status_t st = rrc_node_add(c, "127.0.0.1", tc_ports[TC_NODES], 0, &id);

		fprintf(stderr, "MEMBER_ADD alone: %s\n", rrc_strerror(st));
		CHECK(st == RRC_OK);
	}

	CHECK(last_exit == 0);
	CHECK(output_has("accepted the change"));
	rrc_close(c);
	rrc_options_free(o);
	return 0;
}

static int test_add_node_again(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_again(false);

	tc_stop();
	return rc;
}

static int test_add_node_again_restarted(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_again(true);

	tc_stop();
	return rc;
}

/* Give the joiner the list in nodes, the first three as voters. *refused is its server error. */
static int give_list(const uint16_t *nodes, size_t count, int *refused)
{
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	rrc_node_addrs_t *list = NULL;
	rrc_found_settings_t *settings = NULL;
	uint32_t digest = 0;

	CHECK(rrc_node_addrs_new(&list) == RRC_OK && rrc_found_settings_new(&settings) == RRC_OK);

	for (size_t i = 0; i < count; i++) {
		CHECK(rrc_node_addrs_add(list, "127.0.0.1", nodes[i]) == RRC_OK);
	}

	CHECK(connect_admin(tc_ports[TC_NODES], &o, &c) == 0);

	rrc_status_t st = rrc_found_prepare(c, 3, settings, list, &digest);

	if (st == RRC_OK) {
		st = rrc_found_commit(c, digest);
	}

	CHECK(st == RRC_OK || st == RRC_ERR_SERVER);
	*refused = st == RRC_OK ? RRC_SRV_NONE : rrc_last_server_error(c);
	rrc_close(c);
	rrc_options_free(o);
	rrc_node_addrs_free(list);
	rrc_found_settings_free(settings);
	return 0;
}

/* The joiner takes its saved list again in any order, and not with other voters. */
static int saved_list_again(void)
{
	int refused = 0;

	CHECK(tc_start() == 0);
	CHECK(tc_start_joiner() == 0);

	const uint16_t joiner = tc_ports[TC_NODES];
	const uint16_t stranger = (uint16_t) (joiner + 1u);
	const uint16_t saved[5] = {tc_ports[0], tc_ports[1], tc_ports[2], joiner, stranger};
	const uint16_t moved[5] = {tc_ports[2], tc_ports[0], tc_ports[1], stranger, joiner};
	const uint16_t voters[5] = {tc_ports[0], tc_ports[1], stranger, joiner, tc_ports[2]};

	CHECK(give_list(saved, 5, &refused) == 0);
	CHECK(refused == RRC_SRV_NONE && tc_wait_joiner_member() == 0);
	CHECK(give_list(moved, 5, &refused) == 0 && refused == RRC_SRV_NONE);
	CHECK(give_list(voters, 5, &refused) == 0 && refused == RRC_SRV_NOT_FORMING);
	return 0;
}

static int test_saved_list_again(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = saved_list_again();

	tc_stop();
	return rc;
}

/* A joiner that holds another list than the one a new run would send is refused as before. */
static int add_node_other_list(void)
{
	char args[128];
	int refused = 0;

	CHECK(tc_start() == 0);
	CHECK(tc_start_joiner() == 0);

	const uint16_t joiner = tc_ports[TC_NODES];
	const uint16_t stranger = (uint16_t) (joiner + 1u);
	/* One node more at the end, a stranger in place of a member, the members with other voters. */
	const uint16_t lists[3][5] = {
	    {tc_ports[0], tc_ports[1], tc_ports[2], joiner, stranger},
	    {tc_ports[0], tc_ports[1], stranger, joiner, 0},
	    {tc_ports[0], tc_ports[1], joiner, tc_ports[2], 0},
	};

	snprintf(args, sizeof(args), "add-node --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) joiner);

	for (size_t i = 0; i < 3; i++) {
		CHECK(i == 0 || tc_restart_joiner() == 0);
		CHECK(give_list(lists[i], lists[i][4] != 0 ? 5 : 4, &refused) == 0);
		CHECK(refused == RRC_SRV_NONE && tc_wait_joiner_member() == 0);
		CHECK(run_tool("admin", args) == 1);
		CHECK(output_has("already a member of a cluster") && output_has("was not added"));
	}

	/* A saved voter is a founder: it does not take even its own list again. */
	CHECK(give_list(lists[2], 4, &refused) == 0);
	CHECK(refused == RRC_SRV_NOT_FORMING);
	return 0;
}

static int test_add_node_other_list(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_other_list();

	tc_stop();
	return rc;
}

/* The joiner holds the list, then a setting of the cluster changes: its settings are stale. */
static int add_node_setting_changed(void)
{
	char args[128];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	const rrc_found_joiner_t *j = NULL;
	const rrc_cluster_settings_t *now = NULL;
	int applied = 0;

	CHECK(tc_start() == 0);
	CHECK(tc_start_joiner() == 0);
	CHECK(connect_admin(tc_ports[0], &o, &c) == 0);
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", tc_ports[TC_NODES], &j) == RRC_OK);
	CHECK(j != NULL && j->prepared);
	CHECK(tc_wait_joiner_member() == 0);
	CHECK(rrc_cluster_settings(c, &now) == RRC_OK);

	const uint64_t appends = now->max_inflight_appends == 8u ? 9u : 8u;

	CHECK(rrc_set_setting(c, RRC_SETTING_MAX_INFLIGHT_APPENDS, appends, NULL) == RRC_OK);
	rrc_close(c);
	rrc_options_free(o);

	/* The change moved c to the leader. The tool reads node 0: wait until that node applied it. */
	CHECK(connect_admin(tc_ports[0], &o, &c) == 0);

	for (int t = 0; t < rrt_tries(600) && !applied; t++) {
		CHECK(rrc_cluster_settings(c, &now) == RRC_OK);
		applied = now->max_inflight_appends == appends;

		if (!applied) {
			rr_clock_sleep_ms(50);
		}
	}

	CHECK(applied);
	snprintf(args, sizeof(args), "add-node --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[TC_NODES]);
	CHECK(run_tool("admin", args) == 1);
	CHECK(output_has("already a member of a cluster") && output_has("was not added"));
	rrc_close(c);
	rrc_options_free(o);
	return 0;
}

static int test_add_node_setting_changed(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_setting_changed();

	tc_stop();
	return rc;
}

/* How the old learner ends. */
typedef enum old_end {
	END_CLEAN,
	END_CRASH,    /* before its first checkpoint: the saved state says it never applied an entry */
	END_LOST_COPY /* its cluster copy and held mark are lost, its data group copy is not */
} old_end_t;

/* Start a cluster and a learner in it that applied a topic, then stop the learner. */
static int start_with_old_learner(old_end_t how, char *add, size_t cap)
{
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	uint32_t id = 0;
	bool applied = false;

	tc_set_checkpoint_interval(how == END_CRASH ? 30000u : 0);
	CHECK(tc_start() == 0);
	CHECK(tc_start_joiner() == 0);
	snprintf(add, cap, "add-node --read-only --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[TC_NODES]);
	CHECK(run_tool("admin", add) == 0);
	CHECK(tc_wait_joiner_member() == 0);
	CHECK(connect_admin(tc_ports[0], &o, &c) == 0);
	CHECK(tc_topic_create(c, "old", NULL, NULL) == RRC_OK);
	rrc_close(c);
	rrc_options_free(o);

	for (int t = 0; t < rrt_tries(600) && !applied; t++) {
		applied = tc_topic_find(TC_NODES, "old", &id) == RR_OK;

		if (!applied) {
			rr_clock_sleep_ms(50);
		}
	}

	CHECK(applied);

	if (how == END_CRASH) {
		tc_crash_node(TC_NODES);
	} else {
		tc_stop_node(TC_NODES);
	}

	if (how == END_LOST_COPY) {
		CHECK(tc_lose_joiner_cluster_copy() == 0);
	}

	return 0;
}

/* A learner of a cluster that was wiped and founded again on the same addresses kept its disk. */
static int add_node_of_old_cluster(old_end_t how)
{
	char add[128];
	char voter[128];

	CHECK(start_with_old_learner(how, add, sizeof(add)) == 0);
	CHECK(tc_found_again() == 0);
	CHECK(tc_resume_joiner() == 0);
	CHECK(run_tool("admin", add) == 1);
	CHECK(output_has("already a member of a cluster") && output_has("was not added"));

	/* Nor is it taken as a voter. */
	snprintf(voter, sizeof(voter), "add-node --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[TC_NODES]);
	CHECK(run_tool("admin", voter) == 1);
	CHECK(output_has("already a member of a cluster") && output_has("was not added"));

	/* Control: the same node with its data wiped is added. */
	CHECK(tc_restart_joiner() == 0);
	CHECK(run_tool("admin", add) == 0);
	return 0;
}

static int test_add_node_of_old_cluster(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_of_old_cluster(END_CLEAN);

	tc_stop();
	return rc;
}

static int test_add_node_of_old_cluster_crashed(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_of_old_cluster(END_CRASH);

	tc_stop();
	tc_set_checkpoint_interval(0);
	return rc;
}

static int test_add_node_of_old_cluster_lost_copy(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_of_old_cluster(END_LOST_COPY);

	tc_stop();
	return rc;
}

/* A node that was dropped while it was down does not know it: its list is still the same. */
static int add_node_after_drop(old_end_t how)
{
	char add[128];
	char args[128];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	rrc_node_list_t *rows = NULL;
	bool gone = false;

	CHECK(start_with_old_learner(how, add, sizeof(add)) == 0);
	snprintf(args, sizeof(args), "drop-node --host=127.0.0.1 --port=%u --node=127.0.0.1:%u",
	         (unsigned) tc_ports[0], (unsigned) tc_ports[TC_NODES]);
	CHECK(run_tool("admin", args) == 0);
	CHECK(connect_admin(tc_ports[0], &o, &c) == 0);

	for (int t = 0; t < rrt_tries(600) && !gone; t++) {
		CHECK(rrc_node_list(c, &rows) == RRC_OK);
		gone = rrc_node_list_count(rows) == TC_NODES;
		rrc_node_list_free(rows);

		if (!gone) {
			rr_clock_sleep_ms(50);
		}
	}

	CHECK(gone);
	rrc_close(c);
	rrc_options_free(o);
	CHECK(tc_resume_joiner() == 0);
	CHECK(run_tool("admin", add) == 1);
	CHECK(output_has("already a member of a cluster") && output_has("was not added"));
	return 0;
}

static int test_add_node_after_drop(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_after_drop(END_CLEAN);

	tc_stop();
	return rc;
}

static int test_add_node_after_drop_crashed(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_after_drop(END_CRASH);

	tc_stop();
	tc_set_checkpoint_interval(0);
	return rc;
}

static int test_add_node_after_drop_lost_copy(void)
{
	CHECK(tc_setup(ROOT) == 0);

	int rc = add_node_after_drop(END_LOST_COPY);

	tc_stop();
	return rc;
}

/* One ctest per entry: rr_add_case_tests reads the names, one entry on a line. */
/* clang-format off */
static const rrt_case_t cases[] = {
    RRT_CASE(add_node_again),
    RRT_CASE(add_node_again_restarted),
    RRT_CASE(saved_list_again),
    RRT_CASE(add_node_other_list),
    RRT_CASE(add_node_setting_changed),
    RRT_CASE(add_node_of_old_cluster),
    RRT_CASE(add_node_of_old_cluster_crashed),
    RRT_CASE(add_node_of_old_cluster_lost_copy),
    RRT_CASE(add_node_after_drop),
    RRT_CASE(add_node_after_drop_crashed),
    RRT_CASE(add_node_after_drop_lost_copy),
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
		puts("rr_cluster_join: ok");
	}

	return rc;
}
