/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_acl.h"

typedef struct subcommand {
	const char *name;
	int (*run)(int argc, char **argv);
	const char *summary;
} subcommand_t;

static const subcommand_t commands[] = {
    {"create-principal", acl_create, "give a principal access to topics"},
    {"alter-principal", acl_alter, "add and take away rules of a principal"},
    {"drop-principal", acl_drop, "remove every rule of a principal"},
};

static void usage(FILE *to)
{
	fputs("Usage: rr_acl COMMAND [options] [arguments]\n\nCommands:\n", to);

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		fprintf(to, "  %-17s %s\n", commands[i].name, commands[i].summary);
	}

	fputs("\nRun 'rr_acl COMMAND --help' for the options of a command, and 'rr_acl --version'\n"
	      "for the version.\n",
	      to);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
		usage(stdout);
		return CLI_EXIT_OK;
	}

	if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
		cli_print_version("rr_acl");
		return CLI_EXIT_OK;
	}

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		if (strcmp(argv[1], commands[i].name) == 0) {
			return commands[i].run(argc - 1, argv + 1);
		}
	}

	fprintf(stderr, "rr_acl: unknown command: %s\n", argv[1]);
	usage(stderr);
	return CLI_EXIT_USAGE;
}
