/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_protobuf_tool.h"

#define BUNDLE_FILES_MAX 32u
#define BUNDLE_TEXT_MAX (256u * 1024u)
#define NAME_MAX_BYTES 255u
#define BODY_MAX                                                                                   \
	(4u + NAME_MAX_BYTES + BUNDLE_FILES_MAX * (6u + NAME_MAX_BYTES) + BUNDLE_TEXT_MAX + 1u)

static uint8_t g_body[BODY_MAX];

static void put16(uint8_t *o, size_t v)
{
	o[0] = (uint8_t) v;
	o[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t *o, size_t v)
{
	put16(o, v);
	put16(o + 2, v >> 16);
}

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

/* Append one file at *used. Returns 0, or -1 after a message to stderr. */
static int add_file(const char *path, size_t *used, size_t *text_total)
{
	const char *name = base_name(path);
	size_t name_len = strlen(name);

	if (name_len == 0 || name_len > NAME_MAX_BYTES) {
		fprintf(stderr, PB_PROG ": the file name is empty or too long: %s\n", path);
		return -1;
	}

	FILE *f = fopen(path, "rb");

	if (f == NULL) {
		fprintf(stderr, PB_PROG ": cannot open %s\n", path);
		return -1;
	}

	size_t room = BUNDLE_TEXT_MAX - *text_total;
	uint8_t *o = g_body + *used;
	size_t got = fread(o + 6 + name_len, 1, room + 1u, f); /* read behind the name */
	int bad = ferror(f);

	fclose(f);

	if (bad) {
		fprintf(stderr, PB_PROG ": cannot read %s\n", path);
		return -1;
	}

	if (got > room) {
		fprintf(stderr, PB_PROG ": the files are over %u KB together\n", BUNDLE_TEXT_MAX / 1024u);
		return -1;
	}

	put16(o, name_len);
	put32(o + 2, got);
	memcpy(o + 6, name, name_len);
	*text_total += got;
	*used += 6u + name_len + got;
	return 0;
}

static int duplicate_name(char **files, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		for (size_t j = i + 1; j < count; j++) {
			if (strcmp(base_name(files[i]), base_name(files[j])) == 0) {
				fprintf(stderr, PB_PROG ": two files have the name %s\n", base_name(files[i]));
				return 1;
			}
		}
	}

	return 0;
}

int pb_cmd_register(int argc, char **argv)
{
	static const struct option longopts[] = {{"root-message", required_argument, NULL, PB_OPT_ROOT},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	const char *root = NULL;
	int code;

	cli_conn_opts_init(&conn);
	optind = 1;

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_protobuf");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			fprintf(stderr, PB_PROG ": bad value for --%s: %s\n", cli_option_name(longopts, code),
			        optarg);
			return CLI_EXIT_USAGE;
		}

		if (taken > 0) {
			continue;
		}

		if (code == 'h') {
			pb_usage(stdout, "register-schema");
			return CLI_EXIT_OK;
		}

		if (code != PB_OPT_ROOT) {
			pb_usage(stderr, "register-schema");
			return CLI_EXIT_USAGE;
		}

		root = optarg;
	}

	size_t count = argc > optind ? (size_t) (argc - optind) - 1u : 0;

	if (root == NULL || count == 0 || count > BUNDLE_FILES_MAX ||
	    strchr(argv[optind], '*') != NULL) {
		pb_usage(stderr, "register-schema");
		return CLI_EXIT_USAGE;
	}

	size_t root_len = strlen(root);

	if (root_len == 0 || root_len > NAME_MAX_BYTES) {
		fputs(PB_PROG ": the root message name is empty or too long\n", stderr);
		return CLI_EXIT_USAGE;
	}

	char **files = argv + optind + 1;

	if (duplicate_name(files, count) != 0) {
		return CLI_EXIT_USAGE;
	}

	size_t used = 0;
	size_t text_total = 0;

	put16(g_body, root_len);
	memcpy(g_body + 2, root, root_len);
	put16(g_body + 2 + root_len, count);
	used = 4u + root_len;

	for (size_t i = 0; i < count; i++) {
		if (add_file(files[i], &used, &text_total) != 0) {
			return CLI_EXIT_FAIL;
		}
	}

	uint8_t *reply = NULL;
	size_t reply_len = 0;
	int rc = pb_call(&conn, "register", argv[optind], g_body, used, &reply, &reply_len);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	if (reply_len != 4) {
		fputs(PB_PROG ": the reply of the server is not valid\n", stderr);
		rrc_ext_free(reply);
		return CLI_EXIT_FAIL;
	}

	printf("%u\n", (unsigned) ((uint32_t) reply[0] | (uint32_t) reply[1] << 8 |
	                           (uint32_t) reply[2] << 16 | (uint32_t) reply[3] << 24));
	rrc_ext_free(reply);
	return CLI_EXIT_OK;
}
