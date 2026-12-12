/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "rr_topic.h"

typedef struct subcommand {
	const char *name;
	int (*run)(int argc, char **argv);
	const char *summary;
} subcommand_t;

static const subcommand_t commands[] = {
    {"create-topic", topic_create, "create a topic"},
    {"alter-topic", topic_alter, "change the settings of a topic"},
    {"enable-extension", topic_enable_ext, "enable extensions on a topic"},
    {"disable-extension", topic_disable_ext, "disable extensions on a topic"},
    {"drop-topic", topic_drop, "drop a topic and all its data"},
    {"list-topics", topic_list, "list the topics you may see"},
    {"list-topic", topic_show, "show the settings of one topic"},
    {"sample-topic", topic_sample, "show one message of a topic"},
};

static void usage(FILE *to)
{
	fputs("Usage: rr_topic COMMAND [options] [arguments]\n\nCommands:\n", to);

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		fprintf(to, "  %-18s %s\n", commands[i].name, commands[i].summary);
	}

	fputs("\nRun 'rr_topic COMMAND --help' for the options of a command, and 'rr_topic --version'\n"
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
		cli_print_version("rr_topic");
		return CLI_EXIT_OK;
	}

	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		if (strcmp(argv[1], commands[i].name) == 0) {
			return commands[i].run(argc - 1, argv + 1);
		}
	}

	fprintf(stderr, "rr_topic: unknown command: %s\n", argv[1]);
	usage(stderr);
	return CLI_EXIT_USAGE;
}
