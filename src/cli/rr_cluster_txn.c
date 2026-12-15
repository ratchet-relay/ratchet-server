/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "rr_cluster.h"

#define TXN_ID_TEXT_MAX 40

/* An id as the log of the server prints it: GROUP:INDEX. Returns 0 on success. */
static int parse_id(const char *text, uint32_t *group, uint64_t *index)
{
	char head[16];
	const char *colon = strchr(text, ':');
	uint64_t g = 0;

	if (colon == NULL || (size_t) (colon - text) >= sizeof(head)) {
		return -1;
	}

	memcpy(head, text, (size_t) (colon - text));
	head[colon - text] = '\0';

	if (cli_parse_u64(head, &g) != 0 || g == 0 || g > UINT32_MAX ||
	    cli_parse_u64(colon + 1, index) != 0 || *index == 0) {
		return -1;
	}

	*group = (uint32_t) g;
	return 0;
}

static int report(const rrc_conn_t *c, rrc_status_t st, const char *id)
{
	int srv = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (st == RRC_OK) {
		printf("rolled back transaction %s\n", id);
		return CLI_EXIT_OK;
	}

	if (srv == RRC_SRV_TXN_COMMITTED) {
		fprintf(stderr, "rr_cluster: transaction %s is already committed: nothing was changed\n",
		        id);
	} else if (srv == RRC_SRV_TXN_UNKNOWN) {
		fprintf(stderr, "rr_cluster: the cluster knows no prepared transaction %s\n", id);
	} else {
		int code = cli_report("rr_cluster", c, st);

		/* A refusal is definite: only a request with no answer may have been done. */
		if (st != RRC_ERR_SERVER) {
			fputs("rr_cluster: the outcome is unknown: run the same command again\n", stderr);
		}

		return code;
	}

	return CLI_EXIT_FAIL;
}

int cluster_resolve_txn(int argc, char **argv)
{
	enum { OPT_ID = CLI_OPT_FIRST_FREE, OPT_ABORT, OPT_FORCE };
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"id", required_argument, NULL, OPT_ID},
	                                         {"abort", no_argument, NULL, OPT_ABORT},
	                                         {"force", no_argument, NULL, OPT_FORCE},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	const char *text = NULL;
	char id[TXN_ID_TEXT_MAX];
	uint32_t group = 0;
	uint64_t index = 0;
	int do_abort = 0;
	int force = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_cluster: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		if (code == 'h') {
			cluster_usage(stdout, "resolve-txn");
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_cluster");
			return CLI_EXIT_OK;
		}

		if (code == OPT_ID) {
			text = optarg;
		} else if (code == OPT_ABORT) {
			do_abort = 1;
		} else if (code == OPT_FORCE) {
			force = 1;
		} else {
			cluster_usage(stderr, "resolve-txn");
			return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 0 || text == NULL || !do_abort) {
		fputs("rr_cluster: resolve-txn needs --id=GROUP:INDEX and --abort\n", stderr);
		return CLI_EXIT_USAGE;
	}

	if (parse_id(text, &group, &index) != 0) {
		fprintf(stderr, "rr_cluster: --id must be GROUP:INDEX, as in 1:4711: %s\n", text);
		return CLI_EXIT_USAGE;
	}

	snprintf(id, sizeof(id), "%" PRIu32 ":%" PRIu64, group, index);

	if (!force) {
		printf("resolve-txn rolls back prepared transaction %s for good. If the database of the\n"
		       "client has committed, its messages are lost.\n",
		       id);
		fputs("rr_cluster: dry run: nothing was rolled back: run again with --force\n", stderr);
		return CLI_EXIT_DRY_RUN;
	}

	code = cli_connect("rr_cluster", &conn, &c);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, c, rrc_txn_abort(c, group, index));
	code = report(c, st, id);
	rrc_close(c);
	return code;
}
