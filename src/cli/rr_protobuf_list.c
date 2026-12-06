/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_protobuf_tool.h"

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t) b[0] | (uint32_t) b[1] << 8 | (uint32_t) b[2] << 16 | (uint32_t) b[3] << 24;
}

static const char *state_name(uint8_t s)
{
	return s == 0 ? "active" : (s == 1 ? "deprecated" : (s == 2 ? "retired" : "unknown"));
}

int pb_cmd_list(int argc, char **argv)
{
	cli_conn_opts_t conn;
	int rest;
	int rc = pb_parse_plain("list-schemas", argc, argv, &conn, &rest);

	if (rc >= 0) {
		return rc;
	}

	if (argc - rest != 1 || strchr(argv[rest], '*') != NULL) {
		pb_usage(stderr, "list-schemas");
		return CLI_EXIT_USAGE;
	}

	uint8_t *reply = NULL;
	size_t len = 0;

	rc = pb_call(&conn, "list", argv[rest], NULL, 0, &reply, &len);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	uint64_t count = len >= 4 ? le32(reply) : 0;

	if (len < 4 || len != 4u + count * 8u) {
		fputs(PB_PROG ": the reply of the server is not valid\n", stderr);
		rrc_ext_free(reply);
		return CLI_EXIT_FAIL;
	}

	printf("%-8s %s\n", "VERSION", "STATE");

	for (uint64_t i = 0; i < count; i++) {
		const uint8_t *e = reply + 4u + i * 8u;

		printf("%-8u %s\n", (unsigned) le32(e), state_name(e[4]));
	}

	rrc_ext_free(reply);
	return CLI_EXIT_OK;
}
