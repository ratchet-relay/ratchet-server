/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_health [options]\n\n"
	    "Ask the node that you connect to for its health. You need monitor or admin on \"*\".\n"
	    "Prints ok, degraded or unhealthy with the reasons. The exit code is 0 for ok, 6 for\n"
	    "degraded, 7 for unhealthy, 3 when the node gives no answer, 1 when it refuses (or a\n"
	    "TLS file cannot be read), 2 for a usage error. It asks once: a probe is not tried again.\n"
	    "With the reason \"group not open\" the node serves its other groups: a data group that\n"
	    "lists it is not open on it. rr_cluster list-groups shows which group.\n\n"
	    "  -h, --help              show this text\n"
	    "  -v, --version           show the version\n\n",
	    to);

	cli_conn_opts_usage_no_retry(to);
}

static void print_reasons(uint32_t reasons)
{
	const char *sep = ": ";

	if ((reasons & RRC_HEALTH_EXT_MISSING) != 0) {
		printf("%sextension missing", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_APPLY_STOPPED) != 0) {
		printf("%sapply stopped", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_GROUP_NOT_OPEN) != 0) {
		printf("%sgroup not open", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_CLUSTER_HELD_OUT) != 0) {
		printf("%scluster group copy lost", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_LOG_FULL) != 0) {
		printf("%slog disk full", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_INDEX_STALLED) != 0) {
		printf("%sindex writes stalled", sep);
		sep = ", ";
	}

	if ((reasons & RRC_HEALTH_SEGMENT_STALLED) != 0) {
		printf("%ssegment writes stalled", sep);
	}
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'}, CLI_COMMON_LONG_OPTIONS, {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	int state = RRC_HEALTH_UNHEALTHY;
	uint32_t reasons = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_health");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_health: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken == 0 && code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (taken == 0) {
			usage(stderr);
			return CLI_EXIT_USAGE;
		}
	}

	if (optind != argc) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	/* A probe: one try, and its caller decides what to do next. */
	conn.no_retry = true;

	int rc = cli_connect("rr_health", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = rrc_health(c, &state, &reasons);

	if (st != RRC_OK) {
		rc = cli_report("rr_health", c, st);
		rc = rc == CLI_EXIT_NOT_TAKEN ? CLI_EXIT_FAIL : rc;
		rrc_close(c);
		return rc;
	}

	rrc_close(c);

	if (state == RRC_HEALTH_OK) {
		puts("ok");
		return 0;
	}

	fputs(state == RRC_HEALTH_DEGRADED ? "degraded" : "unhealthy", stdout);
	print_reasons(reasons);
	putchar('\n');

	if ((reasons & RRC_HEALTH_GROUP_NOT_OPEN) != 0) {
		fputs("rr_health: rr_cluster list-groups shows the group that is not open\n", stderr);
	}

	if ((reasons & RRC_HEALTH_CLUSTER_HELD_OUT) != 0) {
		fputs("rr_health: drop the node with rr_cluster drop-node, wipe it, then add it again\n",
		      stderr);
	}

	if ((reasons & RRC_HEALTH_LOG_FULL) != 0) {
		fputs("rr_health: free space in txlog_dir; the node resumes the group without a restart\n",
		      stderr);
	}

	if ((reasons & RRC_HEALTH_INDEX_STALLED) != 0) {
		fputs("rr_health: the node's log names the file whose index waits; check data_dir\n",
		      stderr);
	}

	if ((reasons & RRC_HEALTH_SEGMENT_STALLED) != 0) {
		fputs("rr_health: free space in data_dir (or memory, as the node's log says); the node "
		      "resumes the group without a restart\n",
		      stderr);
	}

	return cli_health_exit(state);
}
