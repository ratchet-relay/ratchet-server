/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_acl.h"

enum { OPT_GRANT = CLI_OPT_FIRST_FREE };

static void usage(FILE *to)
{
	fputs("Usage: rr_acl create-principal [options] --grant TOPIC:ACTIONS PRINCIPAL\n\n"
	      "Give a principal access to topics. PRINCIPAL is a SPIFFE ID or a prefix that ends in "
	      "'*'.\n"
	      "Needs admin on '*', or admin on a topic pattern that covers each TOPIC.\n"
	      "Safe to run again: rules that exist are left as they are.\n\n"
	      "Options:\n"
	      "  --grant TOPIC:ACTIONS   a topic name or a prefix that ends in '*', and publish,\n"
	      "                          consume, admin or all, comma separated; repeat for more\n"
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

int acl_create(int argc, char **argv)
{
	static const struct option longopts[] = {{"grant", required_argument, NULL, OPT_GRANT},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	static acl_grant_t grants[ACL_GRANTS_MAX];
	cli_conn_opts_t conn;
	size_t n = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_acl: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		switch (code) {
			case OPT_GRANT:
				if (n == ACL_GRANTS_MAX || acl_parse_grant(optarg, RRC_ACL_ADD, &grants[n]) != 0) {
					fprintf(stderr, "rr_acl: bad value for --grant: %s\n", optarg);
					return CLI_EXIT_USAGE;
				}

				n++;
				break;
			case 'h':
				usage(stdout);
				return CLI_EXIT_OK;
			default:
				usage(stderr);
				return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 1 || n == 0 || !acl_pattern_ok(argv[optind], RRC_ACL_PRINCIPAL_MAX)) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	const char *principal = argv[optind];
	acl_grant_plan_t plan = {principal, grants, n};
	rrc_acl_changed_t done = {0, 0};
	rrc_acl_rule_t *before = NULL;
	size_t before_n = 0;
	rrc_conn_t *c = NULL;
	int rc = cli_connect("rr_acl", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rc = acl_apply("rr_acl", c, principal, acl_plan_grants, &plan, &done, &before, &before_n);

	if (rc == CLI_EXIT_OK && done.log_index == 0) {
		printf("no change: %s already has these rules (ACL version %llu)\n", principal,
		       (unsigned long long) done.version);
	} else if (rc == CLI_EXIT_OK) {
		printf("granted %zu rule(s) to %s (ACL version %llu, log index %llu)\n", n, principal,
		       (unsigned long long) done.version, (unsigned long long) done.log_index);
	}

	rrc_acl_free(before);
	rrc_close(c);
	return rc;
}
