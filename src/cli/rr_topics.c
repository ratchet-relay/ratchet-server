#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topics.h"

typedef struct subcommand {
	const char *name;
	int (*run)(int argc, char **argv);
	const char *summary;
} subcommand_t;

static const subcommand_t commands[] = {
    {"create-topic", topics_create, "create a topic"},
};

static void usage(FILE *to)
{
	fputs("Usage: rr_topics COMMAND [options] [arguments]\n\nCommands:\n", to);

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		fprintf(to, "  %-14s %s\n", commands[i].name, commands[i].summary);
	}

	fputs("\nRun 'rr_topics COMMAND --help' for the options of a command.\n", to);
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

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		if (strcmp(argv[1], commands[i].name) == 0) {
			return commands[i].run(argc - 1, argv + 1);
		}
	}

	fprintf(stderr, "rr_topics: unknown command: %s\n", argv[1]);
	usage(stderr);
	return CLI_EXIT_USAGE;
}
