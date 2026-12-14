/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_bench.h"

static void usage(FILE *out)
{
	fprintf(out, "usage: rr_bench COMMAND [options]\n"
	             "\n"
	             "Measures the code of the Ratchet Relay server. For developers.\n"
	             "\n"
	             "Commands:\n"
	             "  make-fixture   build a data folder for the other benchmarks\n"
	             "  commit         append transactions to a log and sync each one\n"
	             "  apply          apply the log of a fixture to new segments\n"
	             "  replicate      found a cluster in this process and replicate messages\n"
	             "  connect        open client connections to a node, or hold them open\n"
	             "  publish        publish to a topic over client connections\n"
	             "  consume        consume a topic and check every message\n"
	             "  compare        compare two run records\n"
	             "  merge          merge the records of runs that went on at the same time\n"
	             "\n"
	             "rr_bench COMMAND --help shows the options of a command.\n"
	             "\n"
	             "  -h, --help     show this help\n"
	             "  -v, --version  show the version\n");
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"version", no_argument, NULL, CLI_OPT_VERSION},
	                                         {NULL, 0, NULL, 0}};

	if (argc >= 2 && strcmp(argv[1], "make-fixture") == 0) {
		return bench_make_fixture(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "commit") == 0) {
		return bench_commit(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "apply") == 0) {
		return bench_apply(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "replicate") == 0) {
		return bench_replicate(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "connect") == 0) {
		return bench_connect(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "publish") == 0) {
		return bench_publish(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "consume") == 0) {
		return bench_consume(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "compare") == 0) {
		return bench_compare(argc - 1, argv + 1);
	}

	if (argc >= 2 && strcmp(argv[1], "merge") == 0) {
		return bench_merge(argc - 1, argv + 1);
	}

	switch (cli_getopt(argc, argv, "", longopts)) {
		case 'h':
			usage(stdout);
			return CLI_EXIT_OK;
		case CLI_OPT_VERSION:
			cli_print_version("rr_bench");
			return CLI_EXIT_OK;
		default:
			usage(stderr);
			return CLI_EXIT_USAGE;
	}
}
