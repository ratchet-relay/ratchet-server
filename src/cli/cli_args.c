/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"

int cli_args_check(const char *prog, int argc, char *const *argv, const struct option *opts)
{
	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "--") == 0) {
			break;
		}

		if (strncmp(arg, "--", 2) != 0) {
			continue;
		}

		const char *name = arg + 2;
		size_t len = strcspn(name, "=");

		if (name[len] == '=' || len == 0) {
			continue;
		}

		for (const struct option *o = opts; o->name != NULL; o++) {
			if (o->has_arg == required_argument && strncmp(o->name, name, len) == 0) {
				fprintf(stderr, "%s: --%s takes a value: write --%s=VALUE\n", prog, o->name,
				        o->name);
				return CLI_EXIT_USAGE;
			}
		}
	}

	return CLI_EXIT_OK;
}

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

int cli_getopt(int argc, char *const *argv, const char *extra_short, const struct option *opts)
{
	char shorts[64];

	snprintf(shorts, sizeof(shorts), "%s%s", CLI_COMMON_SHORT, extra_short);
	return common_code(getopt_long(argc, argv, shorts, opts, NULL));
}

void cli_print_version(const char *prog)
{
	printf("%s %s\n", prog, RR_CLI_VERSION);
}
