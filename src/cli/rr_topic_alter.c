/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topic.h"

enum { OPT_RETENTION = CLI_OPT_FIRST_FREE, OPT_MAX_MESSAGE, OPT_SEGMENT, OPT_DRY_RUN, OPT_FORCE };

static void usage(FILE *to)
{
	fputs("Usage: rr_topic alter-topic [options] NAME\n\n"
	      "Change the settings of a topic. Needs admin on the topic name. Give at least one "
	      "setting.\n"
	      "The partition count and the encryption never change.\n\n"
	      "Settings:\n"
	      "  --retention=D|forever   how long messages stay, for example 7d, 12h\n"
	      "  --max-message-bytes=S   largest message (key and value), for example 1MB\n"
	      "  --segment-bytes=S       segment file roll size, at least 16MB, e.g. 1GB\n\n"
	      "A change that raises a value applies at once. A change that reduces a value (a shorter\n"
	      "retention, a lower largest message, a smaller segment) prints what it does. Without\n"
	      "--force it stops there, changes nothing and exits 5. Stored messages are never\n"
	      "rewritten.\n\n"
	      "Options:\n"
	      "  --dry-run    print the old and new values and the effect, and change nothing\n"
	      "  --force      make a change that reduces a value\n"
	      "  -h, --help   show this text\n"
	      "  -v, --version show the version\n\n",
	      to);

	cli_conn_opts_usage(to);
}

static int bad_value(const char *option, const char *value)
{
	fprintf(stderr, "rr_topic: bad value for --%s: %s\n", option, value);
	return CLI_EXIT_USAGE;
}

static void fmt_duration(uint64_t ms, char *out, size_t cap)
{
	if (ms == 0) {
		snprintf(out, cap, "forever");
	} else if (ms % 86400000u == 0) {
		snprintf(out, cap, "%llud", (unsigned long long) (ms / 86400000u));
	} else if (ms % 3600000u == 0) {
		snprintf(out, cap, "%lluh", (unsigned long long) (ms / 3600000u));
	} else if (ms % 60000u == 0) {
		snprintf(out, cap, "%llum", (unsigned long long) (ms / 60000u));
	} else if (ms % 1000u == 0) {
		snprintf(out, cap, "%llus", (unsigned long long) (ms / 1000u));
	} else {
		snprintf(out, cap, "%llums", (unsigned long long) ms);
	}
}

static void fmt_size(uint64_t bytes, char *out, size_t cap)
{
	static const char *const units[] = {"B", "KB", "MB", "GB", "TB"};
	size_t u = 0;

	while (u < 4 && bytes != 0 && bytes % 1024u == 0) {
		bytes /= 1024u;
		u++;
	}

	snprintf(out, cap, "%llu %s", (unsigned long long) bytes, units[u]);
}

static void print_line(const char *label, const char *old_text, const char *new_text, int changed,
                       int reduced)
{
	if (!changed) {
		printf("  %-18s %s (unchanged)\n", label, old_text);
	} else {
		printf("  %-18s %s -> %s%s\n", label, old_text, new_text, reduced ? "  (reduction)" : "");
	}
}

/* The settings as given, with their RRC_ALTER_* bits; the change object is built from them. */
typedef struct alter_args {
	uint32_t mask;
	uint64_t retention_ms;
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
} alter_args_t;

static rrc_status_t build_change(const alter_args_t *a, uint32_t version, rrc_topic_change_t **out)
{
	rrc_topic_change_t *ch = NULL;
	rrc_status_t st = rrc_topic_change_new(&ch);

	if (st == RRC_OK) {
		st = rrc_topic_change_set_expected_version(ch, version);
	}

	if (st == RRC_OK && (a->mask & RRC_ALTER_RETENTION) != 0) {
		st = rrc_topic_change_set_retention_ms(ch, a->retention_ms);
	}

	if (st == RRC_OK && (a->mask & RRC_ALTER_MAX_MESSAGE) != 0) {
		st = rrc_topic_change_set_max_message_bytes(ch, a->max_message_bytes);
	}

	if (st == RRC_OK && (a->mask & RRC_ALTER_SEGMENT) != 0) {
		st = rrc_topic_change_set_segment_bytes(ch, a->segment_bytes);
	}

	if (st != RRC_OK) {
		rrc_topic_change_free(ch);
		ch = NULL;
	}

	*out = ch;
	return st;
}

static void print_plan(const char *name, uint32_t mask, const rrc_topic_alter_info_t *i)
{
	char a[48];
	char b[48];

	printf("topic %s (id %u, settings version %u):\n", name, (unsigned) i->topic_id,
	       (unsigned) i->settings_version);

	if ((mask & RRC_ALTER_RETENTION) != 0) {
		fmt_duration(i->old_retention_ms, a, sizeof(a));
		fmt_duration(i->new_retention_ms, b, sizeof(b));
		print_line("retention:", a, b, (i->changed & RRC_ALTER_RETENTION) != 0,
		           (i->reductions & RRC_ALTER_RETENTION) != 0);
	}

	if ((mask & RRC_ALTER_MAX_MESSAGE) != 0) {
		fmt_size(i->old_max_message_bytes, a, sizeof(a));
		fmt_size(i->new_max_message_bytes, b, sizeof(b));
		print_line("max message bytes:", a, b, (i->changed & RRC_ALTER_MAX_MESSAGE) != 0,
		           (i->reductions & RRC_ALTER_MAX_MESSAGE) != 0);
	}

	if ((mask & RRC_ALTER_SEGMENT) != 0) {
		fmt_size(i->old_segment_bytes, a, sizeof(a));
		fmt_size(i->new_segment_bytes, b, sizeof(b));
		print_line("segment bytes:", a, b, (i->changed & RRC_ALTER_SEGMENT) != 0,
		           (i->reductions & RRC_ALTER_SEGMENT) != 0);
	}

	if ((i->reductions & RRC_ALTER_RETENTION) != 0) {
		printf("  the next retention pass removes %u files, %llu bytes, %llu messages\n",
		       (unsigned) i->detach_files, (unsigned long long) i->detach_bytes,
		       (unsigned long long) i->detach_messages);
	}
}

static void print_warning(uint32_t reductions)
{
	fputs("warning: this change reduces a setting.\n", stderr);

	if ((reductions & RRC_ALTER_RETENTION) != 0) {
		fputs("warning: messages older than the new retention are deleted for good, and a\n"
		      "warning: subscription behind the new cut fails with CURSOR_BEHIND_RETENTION\n"
		      "warning: until its consumer opens it with the start EARLIEST or LATEST\n",
		      stderr);
	}

	if ((reductions & RRC_ALTER_MAX_MESSAGE) != 0) {
		fputs("warning: a publish above the new largest message is refused\n", stderr);
	}

	fputs("warning: the topic may see higher latency while the work is done (the retention pass\n"
	      "warning: detaches and deletes segment files, and files roll at the new size)\n",
	      stderr);
}

static int report_alter(const rrc_conn_t *c, rrc_status_t st)
{
	if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_TOPIC_VERSION) {
		fputs("rr_topic: the settings of the topic changed since they were read: nothing was "
		      "changed\nrr_topic: run the command again\n",
		      stderr);
		return CLI_EXIT_FAIL;
	}

	return cli_report("rr_topic", c, st);
}

int topic_alter(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"retention", required_argument, NULL, OPT_RETENTION},
	    {"max-message-bytes", required_argument, NULL, OPT_MAX_MESSAGE},
	    {"segment-bytes", required_argument, NULL, OPT_SEGMENT},
	    {"dry-run", no_argument, NULL, OPT_DRY_RUN},
	    {"force", no_argument, NULL, OPT_FORCE},
	    {"help", no_argument, NULL, 'h'},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	alter_args_t change = {0};
	rrc_topic_change_t *obj = NULL;
	const rrc_topic_alter_info_t *plan = NULL;
	const rrc_topic_alter_info_t *done = NULL;
	rrc_topic_list_t *topics = NULL;
	rrc_conn_t *c = NULL;
	uint64_t v = 0;
	int dry_run = 0;
	int force = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_topic");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			return bad_value(cli_option_name(longopts, code), optarg);
		}

		if (taken > 0) {
			continue;
		}

		switch (code) {
			case OPT_RETENTION:
				if (strcmp(optarg, "forever") == 0) {
					change.retention_ms = 0;
				} else if (cli_parse_duration_ms(optarg, &change.retention_ms) != 0 ||
				           change.retention_ms == 0 ||
				           change.retention_ms == RRC_RETENTION_FOREVER) {
					return bad_value("retention", optarg);
				}

				change.mask |= RRC_ALTER_RETENTION;
				break;
			case OPT_MAX_MESSAGE:
				if (cli_parse_size(optarg, &v) != 0 || v == 0 || v > UINT32_MAX) {
					return bad_value("max-message-bytes", optarg);
				}

				change.max_message_bytes = (uint32_t) v;
				change.mask |= RRC_ALTER_MAX_MESSAGE;
				break;
			case OPT_SEGMENT:
				if (cli_parse_size(optarg, &change.segment_bytes) != 0 ||
				    change.segment_bytes == 0) {
					return bad_value("segment-bytes", optarg);
				}

				change.mask |= RRC_ALTER_SEGMENT;
				break;
			case OPT_DRY_RUN:
				dry_run = 1;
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

	if (argc - optind != 1 || change.mask == 0) {
		usage(stderr);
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

	rrc_status_t st = RRC_OK;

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

		rrc_topic_change_free(obj);
		st = build_change(&change, rrc_topic_list_at(topics, 0)->settings_version, &obj);

		if (st == RRC_OK) {
			CLI_RETRY(st, c, rrc_topic_alter(c, name, obj, 1, 0, &plan));
		}

		if (st != RRC_ERR_SERVER || rrc_last_server_error(c) != RRC_SRV_TOPIC_VERSION) {
			break;
		}
	}

	if (st != RRC_OK) {
		rc = report_alter(c, st);
		goto out;
	}

	print_plan(name, change.mask, plan);

	int reduces = plan->reductions != 0;

	if (plan->changed == 0) {
		puts("nothing to change");
		goto out;
	}

	if (dry_run) {
		puts("dry run: nothing was changed");
		goto out;
	}

	if (reduces) {
		print_warning(plan->reductions);

		if (!force) {
			fputs("rr_topic: dry run: nothing was changed: run again with --force\n", stderr);
			rc = CLI_EXIT_DRY_RUN;
			goto out;
		}
	}

	CLI_RETRY(st, c, rrc_topic_alter(c, name, obj, 0, reduces, &done));

	if (st != RRC_OK) {
		rc = report_alter(c, st);
		goto out;
	}

	printf("changed topic %s (id %u, settings version %u, log index %llu)\n", name,
	       (unsigned) done->topic_id, (unsigned) done->settings_version,
	       (unsigned long long) done->log_index);

out:
	rrc_topic_change_free(obj);
	rrc_topic_list_free(topics);
	rrc_close(c);
	return rc;
}
