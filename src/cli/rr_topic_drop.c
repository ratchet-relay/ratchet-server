/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "cli_common.h"
#include "rr_topic.h"

enum { OPT_FORCE = CLI_OPT_FIRST_FREE, OPT_ABORT_TXNS };

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_topic drop-topic [options] NAME\n\n"
	    "Drop a topic and all its data. It cannot be undone. Needs admin on the topic name.\n\n"
	    "The tool first asks the server what the drop would remove and prints it. Without --force\n"
	    "it stops there, drops nothing and exits 5.\n\n"
	    "An open or prepared transaction of the topic refuses the drop, also with --force, unless\n"
	    "you give --abort-transactions. Active consumers never do: they end with the error\n"
	    "TOPIC_DELETED. The rules whose topic pattern is exactly NAME go with the topic. A prefix\n"
	    "rule stays.\n\n"
	    "A data group is deleted with its last topic. The default group stays.\n\n"
	    "Options:\n"
	    "  --force      drop the topic\n"
	    "  --abort-transactions\n"
	    "               let the drop abort the open and prepared transactions of the topic (a\n"
	    "               prepared transaction that names other topics too is aborted whole)\n"
	    "  -h, --help   show this text\n"
	    "  -v, --version show the version\n\n",
	    to);

	cli_conn_opts_usage(to);
}

static void print_impact(const char *name, const rrc_topic_drop_info_t *i)
{
	printf("topic %s (id %u) holds:\n", name, (unsigned) i->topic_id);
	printf("  partitions:          %u\n", (unsigned) i->partitions);
	printf("  messages:            %llu\n", (unsigned long long) i->messages);
	printf("  bytes on the leader: %llu\n", (unsigned long long) i->bytes);
	printf("  active consumers:    %u\n", (unsigned) i->consumers);
	printf("  cursors:             %u\n", (unsigned) i->cursors);
	printf("  ACL rules to remove: %u\n", (unsigned) i->acl_rules);
	printf("  open transactions:   %u\n", (unsigned) i->staged_txns);
	printf("  prepared txns:       %u\n", (unsigned) i->prepared_txns);
}

int topic_drop(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"force", no_argument, NULL, OPT_FORCE},
	    {"abort-transactions", no_argument, NULL, OPT_ABORT_TXNS},
	    {"help", no_argument, NULL, 'h'},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	const rrc_topic_drop_info_t *plan = NULL;
	const rrc_topic_drop_info_t *done = NULL;
	rrc_conn_t *c = NULL;
	int force = 0;
	int abort_txns = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_topic");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_topic: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		switch (code) {
			case OPT_FORCE:
				force = 1;
				break;
			case OPT_ABORT_TXNS:
				abort_txns = 1;
				break;
			case 'h':
				usage(stdout);
				return CLI_EXIT_OK;
			default:
				usage(stderr);
				return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 1) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	const char *name = argv[optind];
	int rc = cli_connect("rr_topic", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, c, rrc_topic_drop(c, name, 1, 0, &plan));

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
		goto out;
	}

	print_impact(name, plan);

	uint64_t plan_messages = plan->messages;

	if (plan->group[0] != '\0') {
		fprintf(stderr,
		        "warning: this is the last topic of the group %s: the group is deleted too\n"
		        "warning: its files (%llu bytes on the node that answered) and the saved outcomes "
		        "of its\nwarning: prepared transactions go with it\n",
		        plan->group, (unsigned long long) plan->group_bytes);
	}

	if (plan->staged_txns + plan->prepared_txns != 0) {
		if (!abort_txns) {
			fprintf(stderr,
			        "rr_topic: %u open and %u prepared transactions use the topic: nothing was "
			        "dropped\nrr_topic: run again with --abort-transactions --force to abort them "
			        "and drop the topic\n",
			        (unsigned) plan->staged_txns, (unsigned) plan->prepared_txns);
			rc = CLI_EXIT_FAIL;
			goto out;
		}

		fprintf(stderr, "warning: the drop aborts %u open and %u prepared transactions\n",
		        (unsigned) plan->staged_txns, (unsigned) plan->prepared_txns);
	}

	if (!force) {
		fputs("rr_topic: dry run: nothing was dropped: run again with --force\n", stderr);
		rc = CLI_EXIT_DRY_RUN;
		goto out;
	}

	CLI_RETRY(st, c, rrc_topic_drop(c, name, 0, abort_txns, &done));

	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_CONFIRM_REQUIRED) {
		fputs("rr_topic: a transaction used the topic after the check above: nothing was dropped\n"
		      "rr_topic: run again with --abort-transactions --force to abort it and drop the "
		      "topic\n",
		      stderr);
		rc = CLI_EXIT_FAIL;
		goto out;
	}

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
		goto out;
	}

	printf("dropped topic %s (id %u, log index %llu)\n", name, (unsigned) done->topic_id,
	       (unsigned long long) done->log_index);
	if (done->not_hosted) {
		printf("removed %u ACL rules, %llu messages (counted by the dry run: the node that "
		       "answered does not run the group)\n",
		       (unsigned) done->acl_rules, (unsigned long long) plan_messages);
	} else {
		printf("removed %u ACL rules, %llu messages\n", (unsigned) done->acl_rules,
		       (unsigned long long) done->messages);
	}

	/* No open ones: a cluster leader that does not lead the group does not know them. */
	if (done->prepared_txns != 0) {
		printf("aborted %u prepared transactions (counted just before the drop)\n",
		       (unsigned) done->prepared_txns);
	}

out:
	rrc_close(c);
	return rc;
}
