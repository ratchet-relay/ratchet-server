/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"

/* Exit codes follow the state, so a probe can use them: 0 ok, 1 degraded, 2 unhealthy. */
#define HEALTH_EXIT_UNHEALTHY 2
#define HEALTH_EXIT_USAGE 64

static void usage(FILE *to)
{
	fputs("Usage: rr_health [options]\n\n"
	      "Ask the node that you connect to for its health. You need monitor or admin on \"*\".\n"
	      "Prints ok, degraded or unhealthy with the reasons. The exit code is 0 for ok, 1 for\n"
	      "degraded, 2 for unhealthy or when the node gives no answer, 64 for a usage error.\n"
	      "With the reason \"group not open\" the node serves its other groups: a data group that\n"
	      "lists it is not open on it. rr_cluster list-groups shows which group.\n\n"
	      "  -h, --help              show this text\n\n",
	      to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS --profile=NAME\n",
		      to);
	}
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

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_health: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return HEALTH_EXIT_USAGE;
		}

		if (taken == 0 && code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (taken == 0) {
			usage(stderr);
			return HEALTH_EXIT_USAGE;
		}
	}

	if (optind != argc) {
		usage(stderr);
		return HEALTH_EXIT_USAGE;
	}

	if (cli_connect("rr_health", &conn, &c) != CLI_EXIT_OK) {
		return HEALTH_EXIT_UNHEALTHY;
	}

	rrc_status_t st = rrc_health(c, &state, &reasons);

	if (st != RRC_OK) {
		cli_report("rr_health", c, st);
		rrc_close(c);
		return HEALTH_EXIT_UNHEALTHY;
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

	return state == RRC_HEALTH_DEGRADED ? 1 : HEALTH_EXIT_UNHEALTHY;
}
