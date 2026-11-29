#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topic.h"

/* The largest unit that divides the value exactly, so the text parses back to the same number. */
static void format_size(uint64_t v, char *out, size_t cap)
{
	static const char *const units[] = {"TB", "GB", "MB", "KB"};

	for (unsigned i = 0; i < 4; i++) {
		uint64_t step = (uint64_t) 1 << (10u * (4u - i));

		if (v >= step && v % step == 0) {
			snprintf(out, cap, "%llu%s", (unsigned long long) (v / step), units[i]);
			return;
		}
	}

	snprintf(out, cap, "%llu", (unsigned long long) v);
}

static void format_duration(uint64_t ms, char *out, size_t cap)
{
	static const struct {
		uint64_t step;
		const char *unit;
	} units[] = {{86400000u, "d"}, {3600000u, "h"}, {60000u, "m"}, {1000u, "s"}};

	if (ms == 0) {
		snprintf(out, cap, "forever");
		return;
	}

	for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++) {
		if (ms % units[i].step == 0) {
			snprintf(out, cap, "%llu%s", (unsigned long long) (ms / units[i].step), units[i].unit);
			return;
		}
	}

	snprintf(out, cap, "%llums", (unsigned long long) ms);
}

static int by_name(const void *a, const void *b)
{
	return strcmp(((const rrc_topic_info_t *) a)->name, ((const rrc_topic_info_t *) b)->name);
}

static void usage_list(FILE *to)
{
	fputs("Usage: rr_topic list-topics [options] [PATTERN]\n\n"
	      "List the topics that you may see: those where you hold publish, consume or admin.\n"
	      "PATTERN is an exact name or a prefix that ends in '*', for example 'orders.*'.\n"
	      "Without a pattern every topic you may see is listed.\n"
	      "The message count is a snapshot and is not exact.\n\n"
	      "  -h, --help              show this text\n\n",
	      to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS\n",
		      to);
	}
}

static void usage_show(FILE *to)
{
	fputs("Usage: rr_topic list-topic [options] NAME\n\n"
	      "Show the settings of one topic. You need publish, consume or admin on it.\n"
	      "The message count is a snapshot and is not exact.\n\n"
	      "  -h, --help              show this text\n\n",
	      to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS\n",
		      to);
	}
}

/* Parse the options and take the one optional or required argument. Returns a CLI_EXIT_* or -1. */
static int parse(int argc, char **argv, void (*usage)(FILE *), cli_conn_opts_t *conn, int needs_arg,
                 const char **arg)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'}, CLI_COMMON_LONG_OPTIONS, {NULL, 0, NULL, 0}};
	int code;

	cli_conn_opts_init(conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		int taken = cli_conn_opts_take(conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, "rr_topic: bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		if (code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	int left = argc - optind;

	if (left > 1 || (needs_arg && left != 1)) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	*arg = left == 1 ? argv[optind] : NULL;
	return -1;
}

/* The enabled extension names, joined by commas, or "-" for none. */
static void join_exts(const rrc_topic_info_t *t, char *out, size_t cap)
{
	size_t used = 0;

	out[0] = '\0';

	for (size_t i = 0; i < t->extension_count && used < cap; i++) {
		int n = snprintf(out + used, cap - used, "%s%s", i > 0 ? "," : "", t->extensions[i]);

		if (n < 0) {
			break;
		}

		used += (size_t) n;
	}

	if (t->extension_count == 0) {
		snprintf(out, cap, "-");
	}
}

int topic_list(int argc, char **argv)
{
	cli_conn_opts_t conn;
	const char *pattern = NULL;
	rrc_conn_t *c = NULL;
	rrc_topic_info_t *topics = NULL;
	size_t count = 0;
	int rc = parse(argc, argv, usage_list, &conn, 0, &pattern);

	if (rc >= 0) {
		return rc;
	}

	rc = cli_connect("rr_topic", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = rrc_topic_list(c, pattern, &topics, &count);

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
	} else if (count == 0) {
		fputs("no topics\n", stderr);
	} else {
		qsort(topics, count, sizeof(*topics), by_name);
		printf("%-40s %10s %14s %9s %12s %s\n", "NAME", "PARTITIONS", "RETENTION", "ENCRYPTED",
		       "MESSAGES", "EXTENSIONS");

		for (size_t i = 0; i < count; i++) {
			char ret[32];
			char exts[RRC_EXTS_MAX * (RRC_EXT_NAME_MAX + 1u)];

			format_duration(topics[i].retention_ms, ret, sizeof(ret));
			join_exts(&topics[i], exts, sizeof(exts));
			printf("%-40s %10u %14s %9s %12llu %s\n", topics[i].name,
			       (unsigned) topics[i].partitions, ret, topics[i].encrypted ? "yes" : "no",
			       (unsigned long long) topics[i].messages, exts);
		}
	}

	rrc_topic_free(topics);
	rrc_close(c);
	return rc;
}

int topic_show(int argc, char **argv)
{
	cli_conn_opts_t conn;
	const char *name = NULL;
	rrc_conn_t *c = NULL;
	rrc_topic_info_t *topics = NULL;
	size_t count = 0;
	int rc = parse(argc, argv, usage_show, &conn, 1, &name);

	if (rc >= 0) {
		return rc;
	}

	if (strchr(name, '*') != NULL) {
		fprintf(stderr, "rr_topic: a topic name has no '*': use list-topics for a pattern\n");
		return CLI_EXIT_USAGE;
	}

	rc = cli_connect("rr_topic", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = rrc_topic_list(c, name, &topics, &count);

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
	} else if (count != 1) {
		fprintf(stderr, "rr_topic: no topic %s that you may see\n", name);
		rc = CLI_EXIT_FAIL;
	} else {
		const rrc_topic_info_t *t = &topics[0];
		char text[32];
		char exts[RRC_EXTS_MAX * (RRC_EXT_NAME_MAX + 1u)];

		printf("name:              %s\n", t->name);
		printf("id:                %u\n", (unsigned) t->topic_id);
		printf("partitions:        %u\n", (unsigned) t->partitions);
		format_size(t->max_message_bytes, text, sizeof(text));
		printf("max message bytes: %s\n", text);
		format_size(t->segment_bytes, text, sizeof(text));
		printf("segment bytes:     %s\n", text);
		format_duration(t->retention_ms, text, sizeof(text));
		printf("retention:         %s\n", text);
		printf("encrypted:         %s\n", t->encrypted ? "yes" : "no");
		printf("messages:          %llu\n", (unsigned long long) t->messages);
		join_exts(t, exts, sizeof(exts));
		printf("extensions:        %s\n", exts);
	}

	rrc_topic_free(topics);
	rrc_close(c);
	return rc;
}
