#include <stdio.h>

#include "cli_common.h"

static void usage(FILE *out)
{
	fprintf(out, "usage: rr_bench [options]\n"
	             "\n"
	             "Measures the code of the Ratchet Relay server. For developers.\n"
	             "\n"
	             "  -h, --help     show this help\n"
	             "  -v, --version  show the version\n");
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"version", no_argument, NULL, CLI_OPT_VERSION},
	                                         {NULL, 0, NULL, 0}};

	if (cli_args_check("rr_bench", argc, argv, longopts) != CLI_EXIT_OK) {
		return CLI_EXIT_USAGE;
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
