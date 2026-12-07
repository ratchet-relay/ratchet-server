/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cli_common.h"
#include "rr_topic.h"

enum { OPT_FORCE = CLI_OPT_FIRST_FREE };

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_topic drop-topic [options] NAME\n\n"
	    "Drop a topic and all its data. It cannot be undone. Needs admin on the topic name.\n\n"
	    "The tool first asks the server what the drop would remove and prints it. Then you type\n"
	    "the topic name to confirm. With no terminal on standard input it refuses, unless you\n"
	    "give --force.\n\n"
	    "An open or prepared transaction of the topic cancels the drop. Active consumers never "
	    "do:\n"
	    "they end with the error TOPIC_DELETED. The rules whose topic pattern is exactly NAME go\n"
	    "with the topic. A prefix rule stays.\n\n"
	    "A data group is deleted with its last topic. The default group stays.\n\n"
	    "Options:\n"
	    "  --force      skip the question and the transaction check; the server aborts the\n"
	    "               transactions of the topic (a prepared transaction that names other\n"
	    "               topics too is aborted whole)\n"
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

/* Returns 1 when the user typed the topic name. */
static int confirmed(const char *name)
{
	char line[512];

	fprintf(stderr,
	        "This drops the topic and all its data for good. Type the topic name to confirm: ");
	fflush(stderr);

	if (fgets(line, sizeof(line), stdin) == NULL) {
		return 0;
	}

	line[strcspn(line, "\r\n")] = '\0';
	return strcmp(line, name) == 0;
}

int topic_drop(int argc, char **argv)
{
	static const struct option longopts[] = {{"force", no_argument, NULL, OPT_FORCE},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_topic_drop_info_t plan = {0};
	rrc_topic_drop_info_t done = {0};
	rrc_conn_t *c = NULL;
	int force = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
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

	rrc_status_t st = rrc_topic_drop(c, name, 1, &plan);

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
		goto out;
	}

	print_impact(name, &plan);

	if (plan.group[0] != '\0') {
		fprintf(stderr,
		        "warning: this is the last topic of the group %s: the group is deleted too\n"
		        "warning: its files (%llu bytes on the node that answered) and the saved outcomes "
		        "of its\nwarning: prepared transactions go with it\n",
		        plan.group, (unsigned long long) plan.group_bytes);
	}

	if (plan.staged_txns + plan.prepared_txns != 0) {
		if (!force) {
			fprintf(stderr,
			        "rr_topic: %u open and %u prepared transactions use the topic: nothing was "
			        "dropped\nrr_topic: use --force to abort them and drop the topic\n",
			        (unsigned) plan.staged_txns, (unsigned) plan.prepared_txns);
			rc = CLI_EXIT_FAIL;
			goto out;
		}

		fprintf(stderr, "warning: aborting %u open and %u prepared transactions\n",
		        (unsigned) plan.staged_txns, (unsigned) plan.prepared_txns);
	}

	if (!force) {
		if (!isatty(STDIN_FILENO)) {
			fputs("rr_topic: standard input is not a terminal: nothing was dropped\n"
			      "rr_topic: use --force to drop without the question\n",
			      stderr);
			rc = CLI_EXIT_FAIL;
			goto out;
		}

		if (!confirmed(name)) {
			fputs("rr_topic: the name did not match: nothing was dropped\n", stderr);
			rc = CLI_EXIT_FAIL;
			goto out;
		}
	}

	st = rrc_topic_drop(c, name, 0, &done);

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
		goto out;
	}

	printf("dropped topic %s (id %u, log index %llu)\n", name, (unsigned) done.topic_id,
	       (unsigned long long) done.log_index);
	if (done.not_hosted) {
		printf("removed %u ACL rules, %llu messages (counted by the dry run: the node that "
		       "answered does not run the group)\n",
		       (unsigned) done.acl_rules, (unsigned long long) plan.messages);
	} else {
		printf("removed %u ACL rules, %llu messages\n", (unsigned) done.acl_rules,
		       (unsigned long long) done.messages);
	}

out:
	rrc_close(c);
	return rc;
}
