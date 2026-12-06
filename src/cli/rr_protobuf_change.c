/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_protobuf_tool.h"

int pb_cmd_change(const char *cmd, const char *op, int argc, char **argv)
{
	cli_conn_opts_t conn;
	int rest;
	int rc = pb_parse_plain(cmd, argc, argv, &conn, &rest);

	if (rc >= 0) {
		return rc;
	}

	uint32_t number;

	if (argc - rest != 2 || strchr(argv[rest], '*') != NULL ||
	    pb_parse_number(argv[rest + 1], 0, &number) != 0) {
		pb_usage(stderr, cmd);
		return CLI_EXIT_USAGE;
	}

	uint8_t body[4] = {(uint8_t) number, (uint8_t) (number >> 8), (uint8_t) (number >> 16),
	                   (uint8_t) (number >> 24)};

	rc = pb_call(&conn, op, argv[rest], body, sizeof(body), NULL, NULL);

	if (rc == CLI_EXIT_OK && strcmp(op, "purge") == 0) {
		fprintf(stderr,
		        PB_PROG ": version %u is purged: its schema can no longer be fetched to decode "
		                "the old messages that carry this number\n",
		        (unsigned) number);
	}

	return rc;
}
