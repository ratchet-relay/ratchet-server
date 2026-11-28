#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topics.h"

enum {
	OPT_PARTITIONS = CLI_OPT_FIRST_FREE,
	OPT_MAX_MESSAGE,
	OPT_SEGMENT,
	OPT_RETENTION,
	OPT_NO_ENC
};

static void usage(FILE *to)
{
	fputs("Usage: rr_topics create-topic [options] NAME\n\n"
	      "Create a topic. Needs admin on the topic name.\n\n"
	      "Topic options (a value that is left out comes from [topic_defaults] of the server):\n"
	      "  --partitions N          number of partitions; it cannot be changed later\n"
	      "  --max-message-bytes S   largest message (key and value), for example 1MB\n"
	      "  --segment-bytes S       size at which a segment file rolls, for example 1GB\n"
	      "  --retention D|forever   how long messages stay, for example 7d, 12h; 0 uses the "
	      "default\n"
	      "  --no-encryption         store the topic in plain text; it cannot be turned on later\n"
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

static int bad_value(const char *option, const char *value)
{
	fprintf(stderr, "rr_topics: bad value for --%s: %s\n", option, value);
	return CLI_EXIT_USAGE;
}

int topics_create(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"partitions", required_argument, NULL, OPT_PARTITIONS},
	    {"max-message-bytes", required_argument, NULL, OPT_MAX_MESSAGE},
	    {"segment-bytes", required_argument, NULL, OPT_SEGMENT},
	    {"retention", required_argument, NULL, OPT_RETENTION},
	    {"no-encryption", no_argument, NULL, OPT_NO_ENC},
	    {"help", no_argument, NULL, 'h'},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	rrc_topic_options_t topic = {0};
	rrc_topic_created_t made = {0};
	rrc_conn_t *c = NULL;
	uint64_t v = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			return bad_value(cli_option_name(longopts, code), optarg);
		}

		if (taken > 0) {
			continue;
		}

		switch (code) {
			case OPT_PARTITIONS:
				if (cli_parse_u64(optarg, &v) != 0 || v == 0 || v > UINT32_MAX) {
					return bad_value("partitions", optarg);
				}

				topic.partitions = (uint32_t) v;
				break;
			case OPT_MAX_MESSAGE:
				if (cli_parse_size(optarg, &topic.max_message_bytes) != 0 ||
				    topic.max_message_bytes == 0) {
					return bad_value("max-message-bytes", optarg);
				}

				break;
			case OPT_SEGMENT:
				if (cli_parse_size(optarg, &topic.segment_bytes) != 0 || topic.segment_bytes == 0) {
					return bad_value("segment-bytes", optarg);
				}

				break;
			case OPT_RETENTION:
				if (strcmp(optarg, "forever") == 0) {
					topic.retention_ms = RRC_RETENTION_FOREVER;
				} else if (cli_parse_duration_ms(optarg, &topic.retention_ms) != 0 ||
				           topic.retention_ms == RRC_RETENTION_FOREVER) {
					return bad_value("retention", optarg);
				}

				break;
			case OPT_NO_ENC:
				topic.encryption = RRC_ENC_OFF;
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

	fputs("note: the partition count of a topic cannot be changed later\n", stderr);

	if (topic.encryption == RRC_ENC_OFF) {
		fputs("warning: encryption stays off for the life of the topic\n", stderr);
	}

	int rc = cli_connect("rr_topics", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = rrc_topic_create(c, argv[optind], &topic, &made);

	if (st != RRC_OK) {
		rc = cli_report("rr_topics", c, st);
	} else {
		printf("created topic %s (id %u, log index %llu)\n", argv[optind], (unsigned) made.topic_id,
		       (unsigned long long) made.log_index);
	}

	rrc_close(c);
	return rc;
}
