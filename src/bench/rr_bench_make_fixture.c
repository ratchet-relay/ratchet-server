#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "rr_bench.h"

enum {
	OPT_DATA_SIZE = CLI_OPT_FIRST_FREE,
	OPT_PARTITIONS,
	OPT_SEGMENT_SIZE,
	OPT_BATCH,
	OPT_ENCRYPTION
};

static void usage(FILE *out)
{
	fprintf(out, "usage: rr_bench make-fixture --dir=PATH [options]\n"
	             "\n"
	             "Builds a data folder with one topic for the other benchmarks. The same seed\n"
	             "gives the same messages.\n"
	             "\n"
	             "  -d, --dir=PATH           folder to make. It must be missing or empty\n"
	             "      --data-size=SIZE     message values in all (default 1GB)\n"
	             "  -z, --message-size=SIZE  value of each message, at most 8MB (default 1KB)\n"
	             "      --partitions=N       partitions of the topic, at most 64 (default 2)\n"
	             "      --segment-size=SIZE  segment size, at least 16MB (default 1GB)\n"
	             "      --batch=N            messages per transaction, fewer when they pass\n"
	             "                           16MB, at most 10000 (default 100)\n"
	             "  -S, --seed=N             seed of the messages (default 1)\n"
	             "      --encryption=on|off  encrypt the files (default on)\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n");
}

static int take_u32(int (*parse)(const char *, uint64_t *), const char *arg, uint32_t *out)
{
	uint64_t v = 0;

	if (parse(arg, &v) != 0 || v > UINT32_MAX) {
		return -1;
	}

	*out = (uint32_t) v;
	return 0;
}

/* Returns 0, or -1 for a bad value. */
static int take(bench_fixture_t *f, int code, const char *arg)
{
	switch (code) {
		case 'd':
			f->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'S':
			return cli_parse_u64(arg, &f->seed);
		case 'z':
			return take_u32(cli_parse_size, arg, &f->message_bytes);
		case OPT_DATA_SIZE:
			return cli_parse_size(arg, &f->data_bytes);
		case OPT_PARTITIONS:
			return take_u32(cli_parse_u64, arg, &f->partitions);
		case OPT_SEGMENT_SIZE:
			return cli_parse_size(arg, &f->segment_bytes);
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &f->batch);
		case OPT_ENCRYPTION:
			f->encryption = strcmp(arg, "on") == 0;
			return f->encryption || strcmp(arg, "off") == 0 ? 0 : -1;
		default:
			return -1;
	}
}

int bench_make_fixture(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"dir", required_argument, NULL, 'd'},
	    {"seed", required_argument, NULL, 'S'},
	    {"message-size", required_argument, NULL, 'z'},
	    {"data-size", required_argument, NULL, OPT_DATA_SIZE},
	    {"partitions", required_argument, NULL, OPT_PARTITIONS},
	    {"segment-size", required_argument, NULL, OPT_SEGMENT_SIZE},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"encryption", required_argument, NULL, OPT_ENCRYPTION},
	    {NULL, 0, NULL, 0}};
	bench_fixture_t f;
	int code;

	bench_fixture_defaults(&f);

	if (cli_args_check("rr_bench", argc, argv, longopts) != CLI_EXIT_OK) {
		return CLI_EXIT_USAGE;
	}

	while ((code = cli_getopt(argc, argv, "d:S:z:", longopts)) != -1) {
		if (code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_bench");
			return CLI_EXIT_OK;
		}

		if (code == '?') {
			return CLI_EXIT_USAGE;
		}

		/* The connection options of the other tools do not apply here. */
		if (code >= CLI_OPT_HOST && code < CLI_OPT_FIRST_FREE) {
			usage(stderr);
			return CLI_EXIT_USAGE;
		}

		if (take(&f, code, optarg) != 0) {
			fprintf(stderr, "rr_bench: bad value (--%s = %s)\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}
	}

	if (f.dir == NULL || optind != argc) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (bench_fixture_check(&f) != RR_OK) {
		return CLI_EXIT_USAGE;
	}

	rr_log_set_level(RR_LOG_ERROR);

	if (bench_fixture_build(&f) != RR_OK) {
		return CLI_EXIT_FAIL;
	}

	printf("%s: %" PRIu64 " messages\n", f.dir, bench_fixture_messages(&f));
	return CLI_EXIT_OK;
}
