/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topic.h"

enum { OPT_DRY_RUN = CLI_OPT_FIRST_FREE, OPT_FORCE };

static void usage(FILE *to, int enable)
{
	const char *cmd = enable ? "enable-extension" : "disable-extension";

	fprintf(to, "Usage: rr_topic %s [options] NAME EXTENSION...\n\n", cmd);

	if (enable) {
		fputs("Enable extensions on a topic. Needs admin on the topic name. Every node must have\n"
		      "loaded the extension. Names that are already enabled stay as they are.\n\n",
		      to);
	} else {
		fputs("Disable extensions on a topic. Needs admin on the topic name. The data that the\n"
		      "extension keeps for the topic is deleted.\n\n",
		      to);
	}

	fputs("Options:\n"
	      "  --dry-run    check the change and change nothing\n",
	      to);

	if (enable) {
		fputs("  --force      enable it even when a node lacks the extension or is not known\n",
		      to);
	}

	fputs("  -h, --help   show this text\n\n", to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS --profile=NAME\n",
		      to);
	}
}

static int report_ext(const rrc_conn_t *c, rrc_status_t st)
{
	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_TOPIC_VERSION) {
		fputs("rr_topic: the extensions of the topic changed since they were read: nothing was "
		      "changed\nrr_topic: run the command again\n",
		      stderr);
		return CLI_EXIT_FAIL;
	}

	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_EXT_MISSING) {
		fputs("rr_topic: a node has not loaded the extension: nothing was changed\n"
		      "rr_topic: load it on every node ([extensions] in rr.conf, then rr_ctl reload), or "
		      "use --force\n",
		      stderr);
		return CLI_EXIT_FAIL;
	}

	return cli_report("rr_topic", c, st);
}

static int topic_ext(int argc, char **argv, int enable)
{
	static const struct option longopts[] = {{"dry-run", no_argument, NULL, OPT_DRY_RUN},
	                                         {"force", no_argument, NULL, OPT_FORCE},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_topic_ext_change_t change = {0};
	rrc_topic_ext_info_t plan = {0};
	rrc_topic_ext_info_t done = {0};
	rrc_topic_info_t *topics = NULL;
	size_t count = 0;
	rrc_conn_t *c = NULL;
	int dry_run = 0;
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
			case OPT_DRY_RUN:
				dry_run = 1;
				break;
			case OPT_FORCE:
				if (!enable) {
					usage(stderr, enable);
					return CLI_EXIT_USAGE;
				}

				change.force = 1;
				break;
			case 'h':
				usage(stdout, enable);
				return CLI_EXIT_OK;
			default:
				usage(stderr, enable);
				return CLI_EXIT_USAGE;
		}
	}

	size_t names = argc > optind ? (size_t) (argc - optind) - 1u : 0;

	if (names == 0 || names > RRC_EXTS_MAX) {
		usage(stderr, enable);
		return CLI_EXIT_USAGE;
	}

	const char *name = argv[optind];
	const char *list[RRC_EXTS_MAX];

	if (strchr(name, '*') != NULL) {
		fputs("rr_topic: the topic name must not contain '*'\n", stderr);
		return CLI_EXIT_USAGE;
	}

	for (size_t i = 0; i < names; i++) {
		list[i] = argv[optind + 1 + (int) i];
	}

	if (enable) {
		change.enable = list;
		change.enable_count = names;
	} else {
		change.disable = list;
		change.disable_count = names;
	}

	int rc = cli_connect("rr_topic", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = RRC_OK;

	/* A follower may answer the list with an old version: read once more from the leader. */
	for (int attempt = 0; attempt < 2; attempt++) {
		rrc_topic_free(topics);
		topics = NULL;
		st = rrc_topic_list(c, name, &topics, &count);

		if (st != RRC_OK) {
			rc = cli_report("rr_topic", c, st);
			goto out;
		}

		if (count != 1 || strcmp(topics[0].name, name) != 0) {
			fprintf(stderr, "rr_topic: no topic named %s that you may see\n", name);
			rc = CLI_EXIT_FAIL;
			goto out;
		}

		change.expected_version = topics[0].ext_version;
		st = rrc_topic_ext(c, name, &change, 1, &plan);

		if (st != RRC_ERR_SERVER || rrc_last_server_error(c) != RRC_SRV_TOPIC_VERSION) {
			break;
		}
	}

	if (st != RRC_OK) {
		rc = report_ext(c, st);
		goto out;
	}

	printf("topic %s (id %u, extension version %u): %u added, %u removed, %u enabled after\n", name,
	       (unsigned) plan.topic_id, (unsigned) plan.ext_version, (unsigned) plan.added,
	       (unsigned) plan.removed, (unsigned) plan.enabled);

	if (plan.added == 0 && plan.removed == 0) {
		puts("nothing to change");
		goto out;
	}

	if (dry_run) {
		puts("dry run: nothing was changed");
		goto out;
	}

	if (!enable) {
		fputs("warning: the data that the extensions keep for this topic is deleted\n", stderr);
	}

	st = rrc_topic_ext(c, name, &change, 0, &done);

	if (st != RRC_OK) {
		rc = report_ext(c, st);
		goto out;
	}

	printf("changed topic %s (id %u, extension version %u, log index %llu)\n", name,
	       (unsigned) done.topic_id, (unsigned) done.ext_version,
	       (unsigned long long) done.log_index);

out:
	rrc_topic_free(topics);
	rrc_close(c);
	return rc;
}

int topic_enable_ext(int argc, char **argv)
{
	return topic_ext(argc, argv, 1);
}

int topic_disable_ext(int argc, char **argv)
{
	return topic_ext(argc, argv, 0);
}
