/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_acl.h"

enum { OPT_FORCE = CLI_OPT_FIRST_FREE };

typedef struct drop_ctx {
	const char *principal;
	int force;
} drop_ctx_t;

static void usage(FILE *to)
{
	fputs("Usage: rr_acl drop-principal [options] PRINCIPAL\n\n"
	      "Remove every rule of a principal in one change. PRINCIPAL is the exact pattern of the\n"
	      "rules, as 'rr_acl' shows it. Needs admin on '*', or admin on topic patterns that\n"
	      "cover every rule of the principal.\n\n"
	      "It refuses to remove the last rule that gives full admin (admin on '*'). Then only the\n"
	      "[security] admin_principal of the servers can administer.\n\n"
	      "Options:\n"
	      "  --force      remove the last full-admin rule too\n"
	      "  -h, --help   show this text\n\n",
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

static int plan_drop(void *ctx, const rrc_acl_rule_t *rules, size_t count, rrc_acl_row_t *rows,
                     size_t *rows_n)
{
	const drop_ctx_t *d = ctx;
	size_t own = 0;
	int own_admin = 0;
	int other_admin = 0;

	for (size_t i = 0; i < count; i++) {
		if (strcmp(rules[i].principal, d->principal) == 0) {
			own++;
			own_admin |= acl_full_admin(&rules[i]);
		} else if (acl_full_admin(&rules[i])) {
			other_admin = 1;
		}
	}

	if (own == 0) {
		fprintf(stderr, "rr_acl: no rules for the principal pattern %s\n", d->principal);
		return CLI_EXIT_FAIL;
	}

	if (own_admin && !other_admin && !d->force) {
		fprintf(stderr,
		        "rr_acl: %s has the last rule that gives full admin: nobody could change the rules "
		        "after this\nrr_acl: use --force to remove it; then only the bootstrap "
		        "admin_principal can administer\n",
		        d->principal);
		return CLI_EXIT_FAIL;
	}

	if (own_admin && !other_admin) {
		fputs("warning: this removes the last rule that gives full admin\n", stderr);
	}

	memset(&rows[0], 0, sizeof(rows[0]));
	rows[0].op = RRC_ACL_REMOVE_PRINCIPAL;
	snprintf(rows[0].rule.principal, sizeof(rows[0].rule.principal), "%s", d->principal);
	*rows_n = 1;
	return 0;
}

int acl_drop(int argc, char **argv)
{
	static const struct option longopts[] = {{"force", no_argument, NULL, OPT_FORCE},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	drop_ctx_t d = {NULL, 0};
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
			case OPT_FORCE:
				d.force = 1;
				break;
			case 'h':
				usage(stdout);
				return CLI_EXIT_OK;
			default:
				usage(stderr);
				return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 1 || !acl_pattern_ok(argv[optind], RRC_ACL_PRINCIPAL_MAX)) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	d.principal = argv[optind];

	rrc_acl_changed_t done = {0, 0};
	rrc_acl_rule_t *before = NULL;
	size_t before_n = 0;
	rrc_conn_t *c = NULL;
	int rc = cli_connect("rr_acl", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rc = acl_apply("rr_acl", c, NULL, plan_drop, &d, &done, &before, &before_n);

	if (rc == CLI_EXIT_OK) {
		printf("removed the rules of %s (ACL version %llu, log index %llu):\n", d.principal,
		       (unsigned long long) done.version, (unsigned long long) done.log_index);

		acl_print_principal(stdout, before, before_n, d.principal);

		fputs("note: open connections of the principal stay open, and its certificate stays valid "
		      "until it expires\n",
		      stderr);
	}

	rrc_acl_free(before);
	rrc_close(c);
	return rc;
}
