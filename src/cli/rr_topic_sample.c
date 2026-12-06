/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topic.h"

enum { OPT_BUDGET = CLI_OPT_FIRST_FREE, OPT_RAW };

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_topic sample-topic [options] NAME\n\n"
	    "Show one committed message of a topic, to preview it. The server picks the message. The\n"
	    "command changes nothing: it has no cursor and no ack. Needs consume on the topic name\n"
	    "(admin is not enough). A topic with no message prints that and exits with 0.\n\n"
	    "Options:\n"
	    "  --budget SIZE  most bytes of key, headers and value to receive (for example 64KB).\n"
	    "                 A larger message is shown without its value. Default: the server's\n"
	    "  --raw          write only the value to standard output, with no text around it\n"
	    "  -h, --help     show this text\n\n",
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

static void print_hex(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		printf("%02x", p[i]);
	}
}

/* Text as it is when it is printable, else \xNN, so a terminal is safe. */
static void print_text(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i] >= 0x20 && p[i] < 0x7f && p[i] != '\\') {
			putchar(p[i]);
		} else if (p[i] == '\n') {
			fputs("\\n", stdout);
		} else {
			printf("\\x%02x", p[i]);
		}
	}
}

static void print_sample(const char *name, const rrc_sample_t *s)
{
	printf("topic %s, one message:\n", name);
	printf("  sequence:     %llu\n", (unsigned long long) s->sequence);
	printf("  commit time:  %llu us since the epoch\n", (unsigned long long) s->commit_time_us);
	printf("  payload tag:  %u\n", (unsigned) s->payload_tag);
	fputs("  message id:   ", stdout);
	print_hex(s->message_id, sizeof(s->message_id));
	fputs("\n  key:          ", stdout);
	print_text(s->key, s->key_len);
	printf("\n  value size:   %zu bytes\n", s->value_size);

	if (s->value_omitted) {
		puts("  value:        (not sent: the message is above the budget)");
		return;
	}

	fputs("  value:        ", stdout);
	print_text(s->value, s->value_len);
	putchar('\n');
}

int topic_sample(int argc, char **argv)
{
	static const struct option longopts[] = {{"budget", required_argument, NULL, OPT_BUDGET},
	                                         {"raw", no_argument, NULL, OPT_RAW},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_conn_t *c = NULL;
	rrc_sample_t s;
	uint64_t budget = 0;
	int raw = 0;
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
			case OPT_BUDGET:
				if (cli_parse_size(optarg, &budget) != 0 || budget == 0 || budget > UINT32_MAX) {
					fprintf(stderr, "rr_topic: bad value for --budget: %s\n", optarg);
					return CLI_EXIT_USAGE;
				}

				break;
			case OPT_RAW:
				raw = 1;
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

	rrc_status_t st = rrc_sample(c, name, (uint32_t) budget, &s);

	if (st != RRC_OK) {
		rc = cli_report("rr_topic", c, st);
	} else if (!s.found) {
		fprintf(raw ? stderr : stdout, "topic %s holds no message\n", name);
	} else if (!raw) {
		print_sample(name, &s);
	} else if (s.value_omitted) {
		fputs("rr_topic: the message is above the budget: its value was not sent\n", stderr);
		rc = CLI_EXIT_FAIL;
	} else if (s.value_len != 0 && fwrite(s.value, 1, s.value_len, stdout) != s.value_len) {
		rc = CLI_EXIT_FAIL;
	}

	rrc_sample_free(&s);
	rrc_close(c);
	return rc;
}
