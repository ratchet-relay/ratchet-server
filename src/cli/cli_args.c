/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cli_args.h"
#include "client_version_string.h"

static int common_code(int c)
{
	switch (c) {
		case 'v':
			return CLI_OPT_VERSION;
		case 'H':
			return CLI_OPT_HOST;
		case 'p':
			return CLI_OPT_PORT;
		case 't':
			return CLI_OPT_TIMEOUT;
		case 'c':
			return CLI_OPT_CERT;
		case 'k':
			return CLI_OPT_KEY;
		case 'A':
			return CLI_OPT_CA;
		case 's':
			return CLI_OPT_SERVER_ID;
		default:
			return c;
	}
}

/* A next-word value starting with '-' is likely an option whose value was left out. */
static bool dash_value(int argc, char *const *argv)
{
	return optarg != NULL && optind > 1 && optind <= argc && optarg == argv[optind - 1] &&
	       optarg[0] == '-' && optarg[1] != '\0';
}

int cli_getopt(int argc, char *const *argv, const char *extra_short, const struct option *opts)
{
	char shorts[64];
	int index = -1;

	snprintf(shorts, sizeof(shorts), "%s%s", CLI_COMMON_SHORT, extra_short);

	int c = getopt_long(argc, argv, shorts, opts, &index);

	if (c != -1 && c != '?' && dash_value(argc, argv)) {
		const char *slash = strrchr(argv[0], '/');
		const char *prog = slash != NULL ? slash + 1 : argv[0];

		if (index >= 0) {
			fprintf(stderr, "%s: --%s takes a value: write --%s=VALUE\n", prog, opts[index].name,
			        opts[index].name);
		} else {
			fprintf(stderr, "%s: -%c takes a value: write -%cVALUE\n", prog, c, c);
		}

		return '?';
	}

	return common_code(c);
}

void cli_print_version(const char *prog)
{
	printf("%s %s\n", prog, RRC_BUILD_VERSION_STRING);
}
