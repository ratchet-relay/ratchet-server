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

	fputs("  -h, --help   show this text\n"
	      "  -v, --version show the version\n\n",
	      to);

	cli_conn_opts_usage(to);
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
	rrc_topic_ext_change_t *change = NULL;
	const rrc_topic_ext_info_t *plan = NULL;
	const rrc_topic_ext_info_t *done = NULL;
	int force = 0;
	rrc_topic_list_t *topics = NULL;
	rrc_conn_t *c = NULL;
	int dry_run = 0;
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
			case OPT_DRY_RUN:
				dry_run = 1;
				break;
			case OPT_FORCE:
				if (!enable) {
					usage(stderr, enable);
					return CLI_EXIT_USAGE;
				}

				force = 1;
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

	if (strchr(name, '*') != NULL) {
		fputs("rr_topic: the topic name must not contain '*'\n", stderr);
		return CLI_EXIT_USAGE;
	}

	int rc = cli_connect("rr_topic", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = rrc_topic_ext_change_new(&change);

	if (st == RRC_OK) {
		st = rrc_topic_ext_change_set_force(change, force);
	}

	for (size_t i = 0; st == RRC_OK && i < names; i++) {
		const char *ext = argv[optind + 1 + (int) i];

		st = enable ? rrc_topic_ext_change_enable(change, ext)
		            : rrc_topic_ext_change_disable(change, ext);
	}

	if (st != RRC_OK) {
		rc = report_ext(c, st);
		goto out;
	}

	/* A follower may answer the list with an old version: read once more from the leader. */
	for (int attempt = 0; attempt < 2; attempt++) {
		rrc_topic_list_free(topics);
		topics = NULL;
		CLI_RETRY(st, c, rrc_topic_list(c, name, &topics));

		if (st != RRC_OK) {
			rc = cli_report("rr_topic", c, st);
			goto out;
		}

		if (rrc_topic_list_count(topics) != 1 ||
		    strcmp(rrc_topic_list_at(topics, 0)->name, name) != 0) {
			fprintf(stderr, "rr_topic: no topic named %s that you may see\n", name);
			rc = CLI_EXIT_FAIL;
			goto out;
		}

		st = rrc_topic_ext_change_set_expected_version(change,
		                                               rrc_topic_list_at(topics, 0)->ext_version);

		if (st == RRC_OK) {
			CLI_RETRY(st, c, rrc_topic_ext(c, name, change, 1, &plan));
		}

		if (st != RRC_ERR_SERVER || rrc_last_server_error(c) != RRC_SRV_TOPIC_VERSION) {
			break;
		}
	}

	if (st != RRC_OK) {
		rc = report_ext(c, st);
		goto out;
	}

	printf("topic %s (id %u, extension version %u): %u added, %u removed, %u enabled after\n", name,
	       (unsigned) plan->topic_id, (unsigned) plan->ext_version, (unsigned) plan->added,
	       (unsigned) plan->removed, (unsigned) plan->enabled);

	if (plan->added == 0 && plan->removed == 0) {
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

	CLI_RETRY(st, c, rrc_topic_ext(c, name, change, 0, &done));

	if (st != RRC_OK) {
		rc = report_ext(c, st);
		goto out;
	}

	printf("changed topic %s (id %u, extension version %u, log index %llu)\n", name,
	       (unsigned) done->topic_id, (unsigned) done->ext_version,
	       (unsigned long long) done->log_index);

out:
	rrc_topic_ext_change_free(change);
	rrc_topic_list_free(topics);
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
