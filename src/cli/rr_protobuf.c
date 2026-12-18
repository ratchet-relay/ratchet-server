/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_tool.h"

typedef struct {
	const char *name;
	const char *args;
	const char *right;
	const char *text;
} help_t;

static const help_t helps[] = {
    {"register-schema", "[options] --root-message=NAME TOPIC FILE...", "admin on TOPIC",
	 "Register a new version of the schema of TOPIC. The first FILE is the root file. The other\n"
	 "files may be imported by it, by their file name. NAME is the full name of the root\n"
	 "message, for example shop.Order. Prints the number of the new version.\n"},
    {"list-schemas", "[options] TOPIC", "consume on TOPIC",
	 "List the versions of the schema of TOPIC and their states.\n"},
    {"show-schema", "[options] [--schema-version=N] [--out=DIR] TOPIC", "consume on TOPIC",
	 "Print a version of the schema of TOPIC, the newest accepted one when --schema-version\n"
	 "is not given. With --out=DIR each file is written to DIR instead; DIR must exist.\n"},
    {"deprecate-schema", "[options] TOPIC VERSION", "admin on TOPIC",
	 "Mark a version as deprecated. It still validates messages.\n"},
    {"retire-schema", "[options] TOPIC VERSION", "admin on TOPIC",
	 "Retire a version. It no longer validates messages, and it cannot be restored. Its text\n"
	 "stays, so that a consumer can read the schema of old messages.\n"},
    {"purge-schema", "[options] TOPIC VERSION", "admin on TOPIC",
	 "Delete the text of a retired version. The number stays retired. A consumer can no longer\n"
	 "fetch this schema to decode the old messages that carry the number.\n"}};

void pb_usage(FILE *to, const char *cmd)
{
	if (cmd == NULL) {
		fputs("Usage: rr_protobuf COMMAND [options] ...\n\nCommands:\n", to);

		for (size_t i = 0; i < sizeof(helps) / sizeof(helps[0]); i++) {
			fprintf(to, "  %s\n", helps[i].name);
		}

		fputs("\nRun rr_protobuf COMMAND --help for the options of a command, and rr_protobuf "
		      "--version\n"
		      "for the version.\n",
		      to);
		return;
	}

	for (size_t i = 0; i < sizeof(helps) / sizeof(helps[0]); i++) {
		if (strcmp(helps[i].name, cmd) == 0) {
			fprintf(to, "Usage: rr_protobuf %s %s\n\n%sNeeds %s.\n\n", cmd, helps[i].args,
			        helps[i].text, helps[i].right);
		}
	}

	fputs("Options:\n  -h, --help     show this text\n  -v, --version  show the version\n", to);

	if (strcmp(cmd, "register-schema") == 0) {
		fputs("  --root-message=NAME   the full name of the root message (required)\n", to);
	} else if (strcmp(cmd, "show-schema") == 0) {
		fputs("  --schema-version=N   the version to show, 0 or no option for the newest accepted\n"
		      "  --out=DIR            write the files to DIR\n",
		      to);
	}

	fputs("\n", to);

	cli_conn_opts_usage(to);
}

int pb_parse_number(const char *s, int allow_zero, uint32_t *out)
{
	uint64_t v;

	if (cli_parse_u64(s, &v) != 0 || v > UINT32_MAX || (v == 0 && !allow_zero)) {
		return -1;
	}

	*out = (uint32_t) v;
	return 0;
}

int pb_parse_plain(const char *cmd, int argc, char **argv, cli_conn_opts_t *conn, int *rest)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'}, CLI_COMMON_LONG_OPTIONS, {NULL, 0, NULL, 0}};
	int code;

	cli_conn_opts_init(conn);
	optind = 1;

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_protobuf");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, PB_PROG ": bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken == 0 && code == 'h') {
			pb_usage(stdout, cmd);
			return CLI_EXIT_OK;
		}

		if (taken == 0) {
			pb_usage(stderr, cmd);
			return CLI_EXIT_USAGE;
		}
	}

	*rest = optind;
	return -1;
}

static const char *code_text(uint32_t code)
{
	switch (code) {
		case PB_CODE_BAD_REQUEST:
			return "the request is not valid";
		case PB_CODE_NO_VERSION:
			return "no such version";
		case PB_CODE_REFUSED:
			return "refused";
		case PB_CODE_CONFLICT:
			return "another change came first: run the command again";
		case PB_CODE_LIMIT:
			return "over a limit";
		case PB_CODE_INTERNAL:
			return "the server could not do it";
		case PB_CODE_NOT_LEADER:
			return "this node is not the leader";
		default:
			return "failed";
	}
}

int pb_call(const cli_conn_opts_t *conn, const char *op, const char *topic, const void *body,
            size_t len, uint8_t **reply, size_t *reply_len)
{
	rrc_conn_t *c = NULL;
	const rrc_ext_result_t *result = NULL;
	int rc = cli_connect(PB_PROG, conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, c, rrc_ext_call(c, PB_EXT, op, topic, body, len, reply, reply_len, &result));

	if (st == RRC_ERR_SERVER && (rrc_last_server_error(c) == RRC_SRV_EXT_UNKNOWN_OP ||
	                             rrc_last_server_error(c) == RRC_SRV_EXT_MISSING)) {
		fputs(PB_PROG ": the extension " PB_EXT " is not loaded, or not enabled on the topic\n",
		      stderr);
		rc = CLI_EXIT_FAIL;
	} else if (st == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_EXT_FAILED) {
		fputs(PB_PROG ": the extension " PB_EXT " failed on the node: the topic is closed\n",
		      stderr);
		rc = CLI_EXIT_FAIL;
	} else if (st != RRC_OK) {
		rc = cli_report(PB_PROG, c, st);
	} else if (result->code != 0) {
		fprintf(stderr, PB_PROG ": %s%s%s\n", code_text(result->code),
		        result->text[0] != '\0' ? ": " : "", result->text);
		rc = CLI_EXIT_FAIL;
	}

	rrc_close(c);
	return rc;
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		const char *op;
	} changes[] = {
	    {"deprecate-schema", "deprecate"}, {"retire-schema", "retire"}, {"purge-schema", "purge"}};

	if (argc < 2) {
		pb_usage(stderr, NULL);
		return CLI_EXIT_USAGE;
	}

	const char *cmd = argv[1];

	argc--;
	argv++;

	if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
		pb_usage(stdout, NULL);
		return CLI_EXIT_OK;
	}

	if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0) {
		cli_print_version("rr_protobuf");
		return CLI_EXIT_OK;
	}

	if (strcmp(cmd, "register-schema") == 0) {
		return pb_cmd_register(argc, argv);
	}

	if (strcmp(cmd, "list-schemas") == 0) {
		return pb_cmd_list(argc, argv);
	}

	if (strcmp(cmd, "show-schema") == 0) {
		return pb_cmd_show(argc, argv);
	}

	for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
		if (strcmp(cmd, changes[i].name) == 0) {
			return pb_cmd_change(cmd, changes[i].op, argc, argv);
		}
	}

	pb_usage(stderr, NULL);
	return CLI_EXIT_USAGE;
}
