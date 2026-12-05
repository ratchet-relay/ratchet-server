#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "rr_bench.h"

enum { OPT_BATCH = CLI_OPT_FIRST_FREE, OPT_ENCRYPTION, OPT_FSYNC, OPT_FIXTURE };

static void commit_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench commit --dir=PATH [options]\n"
	             "\n"
	             "Appends transactions to a new log and syncs after each one. Measures the\n"
	             "append and the sync, not the encoding of the transactions.\n"
	             "\n"
	             "  -d, --dir=PATH           work folder. It must be missing or empty\n"
	             "  -n, --count=N            messages (default 100000)\n"
	             "  -z, --message-size=SIZE  value of each message, at most 8MB (default 1KB)\n"
	             "      --batch=N            messages per transaction, fewer when they pass\n"
	             "                           16MB, at most 10000 (default 100)\n"
	             "  -S, --seed=N             seed of the messages (default 1)\n"
	             "      --encryption=on|off  encrypt the log (default on)\n"
	             "      --fsync=on|off       sync after each transaction (default on). off is\n"
	             "                           not durable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n");
}

static void apply_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench apply --fixture=PATH --dir=PATH [options]\n"
	             "\n"
	             "Applies the log of a fixture to new segments, one per partition, then syncs\n"
	             "them. Measures the apply step and the sync, not the reads of the log. The\n"
	             "fixture does not change.\n"
	             "\n"
	             "  -f, --fixture=PATH       fixture made by rr_bench make-fixture\n"
	             "  -d, --dir=PATH           work folder. It must be missing or empty\n"
	             "  -n, --count=N            messages, rounded up to whole transactions\n"
	             "                           (default all)\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n");
}

static int on_off(const char *arg, bool *out)
{
	*out = strcmp(arg, "on") == 0;
	return *out || strcmp(arg, "off") == 0 ? 0 : -1;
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

static int take_commit(bench_commit_t *c, int code, const char *arg)
{
	switch (code) {
		case 'd':
			c->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'n':
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case 'S':
			return cli_parse_u64(arg, &c->seed);
		case 'z':
			return take_u32(cli_parse_size, arg, &c->message_bytes) != 0 || c->message_bytes == 0 ||
			               c->message_bytes > (8u << 20)
			           ? -1
			           : 0;
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &c->batch) != 0 || c->batch == 0 ||
			               c->batch > 10000u
			           ? -1
			           : 0;
		case OPT_ENCRYPTION:
			return on_off(arg, &c->encryption);
		case OPT_FSYNC:
			return on_off(arg, &c->fsync);
		default:
			return -1;
	}
}

static int take_apply(bench_apply_t *a, int code, const char *arg)
{
	switch (code) {
		case 'f':
			a->fixture = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'd':
			a->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'n':
			return cli_parse_u64(arg, &a->count) != 0 || a->count == 0 ? -1 : 0;
		default:
			return -1;
	}
}

typedef int (*take_fn)(void *opts, int code, const char *arg);

/*
 * Parse the options of a subcommand. Returns -1 when parsing is done and the run goes on, or the
 * exit code for help, version and usage errors.
 */
static int parse(int argc, char **argv, const char *shorts, const struct option *longopts,
                 void (*usage)(FILE *), take_fn take, void *opts)
{
	int code;

	if (cli_args_check("rr_bench", argc, argv, longopts) != CLI_EXIT_OK) {
		return CLI_EXIT_USAGE;
	}

	while ((code = cli_getopt(argc, argv, shorts, longopts)) != -1) {
		if (code == 'h') {
			usage(stdout);
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_bench");
			return CLI_EXIT_OK;
		}

		/* The connection options of the other tools do not apply here. */
		if (code == '?' || (code >= CLI_OPT_HOST && code < CLI_OPT_FIRST_FREE)) {
			usage(stderr);
			return CLI_EXIT_USAGE;
		}

		if (take(opts, code, optarg) != 0) {
			fprintf(stderr, "rr_bench: bad value (--%s = %s)\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}
	}

	if (optind != argc) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	return -1;
}

static int take_commit_any(void *opts, int code, const char *arg)
{
	return take_commit(opts, code, arg);
}

static int take_apply_any(void *opts, int code, const char *arg)
{
	return take_apply(opts, code, arg);
}

int bench_commit(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"dir", required_argument, NULL, 'd'},
	    {"count", required_argument, NULL, 'n'},
	    {"seed", required_argument, NULL, 'S'},
	    {"message-size", required_argument, NULL, 'z'},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"encryption", required_argument, NULL, OPT_ENCRYPTION},
	    {"fsync", required_argument, NULL, OPT_FSYNC},
	    {NULL, 0, NULL, 0}};
	bench_commit_t c;
	bench_report_t r;

	bench_commit_defaults(&c);

	int code = parse(argc, argv, "d:n:S:z:", longopts, commit_usage, take_commit_any, &c);

	if (code >= 0) {
		return code;
	}

	if (c.dir == NULL) {
		commit_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_commit_run(&c, &r);

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", c.dir);
		return CLI_EXIT_FAIL;
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: commit failed, status %d (--dir = %s)\n", (int) st, c.dir);
		return CLI_EXIT_FAIL;
	}

	bench_report_print(stdout, c.fsync ? "commit" : "commit (fsync off, not durable)", &r);
	return CLI_EXIT_OK;
}

int bench_apply(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},          {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"fixture", required_argument, NULL, 'f'}, {"dir", required_argument, NULL, 'd'},
	    {"count", required_argument, NULL, 'n'},   {NULL, 0, NULL, 0}};
	bench_apply_t a = {0};
	bench_report_t r;
	int code = parse(argc, argv, "f:d:n:", longopts, apply_usage, take_apply_any, &a);

	if (code >= 0) {
		return code;
	}

	if (a.dir == NULL || a.fixture == NULL) {
		apply_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_apply_run(&a, &r);

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", a.dir);
		return CLI_EXIT_FAIL;
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: apply failed, status %d (--fixture = %s, --dir = %s)\n",
		        (int) st, a.fixture, a.dir);
		return CLI_EXIT_FAIL;
	}

	bench_report_print(stdout, "apply", &r);
	return CLI_EXIT_OK;
}
