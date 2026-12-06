/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_acl.h"

enum { OPT_GRANT = CLI_OPT_FIRST_FREE, OPT_REVOKE, OPT_FORCE };

/* The rules after the change, as the server will apply it: a room for every rule and every row. */
#define WORK_MAX (4096u + RRC_ACL_BATCH_MAX)

typedef struct alter_ctx {
	acl_grant_plan_t grants;
	int force;
} alter_ctx_t;

static void usage(FILE *to)
{
	fputs("Usage: rr_acl alter-principal [options] PRINCIPAL\n\n"
	      "Add and take away rules of a principal in one change: all of it happens or none of it.\n"
	      "Needs admin on '*', or admin on a topic pattern that covers each TOPIC.\n"
	      "Shows the rules of the principal before and after.\n\n"
	      "Options (at least one --grant or --revoke):\n"
	      "  --grant TOPIC:ACTIONS   add actions on a topic name or a prefix that ends in '*';\n"
	      "                          actions are publish, consume, admin, monitor or all (all has no\n"
	      "                          monitor), comma separated\n"
	      "  --revoke TOPIC:ACTIONS  take actions away; the rule must exist\n"
	      "  --force                 allow the change to remove the last rule that gives full admin\n"
	      "  -h, --help              show this text\n\n"
	      "The options apply in the order given. It refuses a change that removes the last rule\n"
	      "that gives full admin (admin on '*') unless --force is given. Then only the\n"
	      "[security] admin_principal of the servers can administer.\n\n",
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

/* Run the rows on a copy of the rules, to see whether the last full-admin rule would go. */
static int count_full_admin_after(const rrc_acl_rule_t *rules, size_t count,
                                  const rrc_acl_row_t *rows, size_t rows_n, size_t *out)
{
	static rrc_acl_rule_t work[WORK_MAX];
	size_t n = count;
	size_t admins = 0;

	if (count > 4096u) {
		return -1;
	}

	memcpy(work, rules, count * sizeof(*rules));

	for (size_t i = 0; i < rows_n; i++) {
		size_t at = n;

		for (size_t j = 0; j < n; j++) {
			if (strcmp(work[j].principal, rows[i].rule.principal) == 0 &&
			    strcmp(work[j].topic, rows[i].rule.topic) == 0) {
				at = j;
				break;
			}
		}

		if (rows[i].op == RRC_ACL_ADD && at == n) {
			work[n++] = rows[i].rule;
		} else if (rows[i].op == RRC_ACL_ADD) {
			work[at].actions = (uint8_t) (work[at].actions | rows[i].rule.actions);
		} else if (at < n) {
			work[at].actions = (uint8_t) (work[at].actions & ~rows[i].rule.actions);

			if (work[at].actions == 0) {
				memmove(&work[at], &work[at + 1u], (n - at - 1u) * sizeof(*work));
				n--;
			}
		}
	}

	for (size_t j = 0; j < n; j++) {
		admins += (size_t) acl_full_admin(&work[j]);
	}

	*out = admins;
	return 0;
}

static int plan_alter(void *ctx, const rrc_acl_rule_t *rules, size_t count, rrc_acl_row_t *rows,
                      size_t *rows_n)
{
	alter_ctx_t *a = ctx;
	size_t before = 0;
	size_t after = 0;

	acl_plan_grants(&a->grants, rules, count, rows, rows_n);

	for (size_t i = 0; i < count; i++) {
		before += (size_t) acl_full_admin(&rules[i]);
	}

	if (before == 0 || count_full_admin_after(rules, count, rows, *rows_n, &after) != 0 ||
	    after > 0) {
		return 0;
	}

	if (!a->force) {
		fprintf(stderr,
		        "rr_acl: this change removes the last rule that gives full admin: nobody could "
		        "change the rules after it\nrr_acl: use --force to allow it; then only the bootstrap "
		        "admin_principal can administer\n");
		return CLI_EXIT_FAIL;
	}

	fputs("warning: this removes the last rule that gives full admin\n", stderr);
	return 0;
}

int acl_alter(int argc, char **argv)
{
	static const struct option longopts[] = {{"grant", required_argument, NULL, OPT_GRANT},
	                                         {"revoke", required_argument, NULL, OPT_REVOKE},
	                                         {"force", no_argument, NULL, OPT_FORCE},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	static acl_grant_t grants[ACL_GRANTS_MAX];
	cli_conn_opts_t conn;
	int force = 0;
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
			case OPT_REVOKE:
				if (n == ACL_GRANTS_MAX ||
				    acl_parse_grant(optarg, code == OPT_GRANT ? RRC_ACL_ADD : RRC_ACL_REMOVE,
				                    &grants[n]) != 0) {
					fprintf(stderr, "rr_acl: bad value for --%s: %s\n",
					        code == OPT_GRANT ? "grant" : "revoke", optarg);
					return CLI_EXIT_USAGE;
				}

				n++;
				break;
			case OPT_FORCE:
				force = 1;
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
	alter_ctx_t plan = {{principal, grants, n}, force};
	rrc_acl_changed_t done = {0, 0};
	rrc_acl_rule_t *before = NULL;
	rrc_acl_rule_t *after = NULL;
	size_t before_n = 0;
	size_t after_n = 0;
	uint64_t version = 0;
	rrc_conn_t *c = NULL;
	int rc = cli_connect("rr_acl", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rc = acl_apply("rr_acl", c, NULL, plan_alter, &plan, &done, &before, &before_n);

	if (rc == CLI_EXIT_OK) {
		rrc_status_t st = done.log_index == 0 ? RRC_OK
		                                      : rrc_acl_list(c, principal, &after, &after_n, &version);

		if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_DENIED) {
			printf("rules of %s before:\n", principal);
			acl_print_principal(stdout, before, before_n, principal);
			printf("changed (ACL version %llu, log index %llu)\n", (unsigned long long) done.version,
			       (unsigned long long) done.log_index);
			fputs("note: this certificate cannot read the rules after the change: it has no admin "
			      "right left\n",
			      stderr);
		} else if (st != RRC_OK) {
			rc = cli_report("rr_acl", c, st);
		} else {
			printf("rules of %s before:\n", principal);
			acl_print_principal(stdout, before, before_n, principal);

			if (done.log_index == 0) {
				printf("no change (ACL version %llu)\n", (unsigned long long) done.version);
			} else {
				printf("rules of %s after (ACL version %llu, log index %llu):\n", principal,
				       (unsigned long long) done.version, (unsigned long long) done.log_index);
				acl_print_principal(stdout, after, after_n, principal);
			}
		}
	}

	rrc_acl_free(before);
	rrc_acl_free(after);
	rrc_close(c);
	return rc;
}
