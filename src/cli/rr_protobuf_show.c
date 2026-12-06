/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "rr_protobuf_tool.h"

typedef struct {
	const uint8_t *p;
	size_t left;
} reader_t;

static int take(reader_t *r, size_t n, const uint8_t **out)
{
	if (n > r->left) {
		return -1;
	}

	*out = r->p;
	r->p += n;
	r->left -= n;
	return 0;
}

static int get16(reader_t *r, uint32_t *v)
{
	const uint8_t *b;

	if (take(r, 2, &b) != 0) {
		return -1;
	}

	*v = (uint32_t) b[0] | (uint32_t) b[1] << 8;
	return 0;
}

static int get32(reader_t *r, uint32_t *v)
{
	const uint8_t *b;

	if (take(r, 4, &b) != 0) {
		return -1;
	}

	*v = (uint32_t) b[0] | (uint32_t) b[1] << 8 | (uint32_t) b[2] << 16 | (uint32_t) b[3] << 24;
	return 0;
}

/* A name from the server becomes a file name: a plain name only. */
static int plain_name(const uint8_t *name, size_t len)
{
	if (len == 0 || name[0] == '.') {
		return 0;
	}

	for (size_t i = 0; i < len; i++) {
		if (name[i] == '/' || name[i] == '\\' || name[i] == '\0') {
			return 0;
		}
	}

	return 1;
}

static int write_file(const char *dir, const uint8_t *name, size_t name_len, const uint8_t *text,
                      size_t text_len)
{
	char path[4096];

	if (!plain_name(name, name_len) || snprintf(path, sizeof(path), "%s/%.*s", dir, (int) name_len,
	                                            (const char *) name) >= (int) sizeof(path)) {
		fputs(PB_PROG ": the server sent a file name that cannot be written\n", stderr);
		return -1;
	}

	FILE *f = fopen(path, "wbx");

	if (f == NULL) {
		fprintf(stderr, PB_PROG ": cannot create %s (does it exist already?)\n", path);
		return -1;
	}

	size_t put = fwrite(text, 1, text_len, f);

	if (fclose(f) != 0 || put != text_len) {
		fprintf(stderr, PB_PROG ": cannot write %s\n", path);
		return -1;
	}

	return 0;
}

static int print_reply(const uint8_t *reply, size_t len, const char *dir)
{
	static const char *const states[] = {"active", "deprecated", "retired"};
	reader_t r = {reply, len};
	const uint8_t *head;
	const uint8_t *root;
	uint32_t number;
	uint32_t root_len;
	uint32_t files;

	if (get32(&r, &number) != 0 || take(&r, 4, &head) != 0 || get16(&r, &root_len) != 0 ||
	    take(&r, root_len, &root) != 0 || get16(&r, &files) != 0 || head[0] > 2) {
		return -1;
	}

	printf("version: %u\nstate: %s\nroot: %.*s\n", (unsigned) number, states[head[0]],
	       (int) root_len, (const char *) root);

	for (uint32_t i = 0; i < files; i++) {
		const uint8_t *name;
		const uint8_t *text;
		uint32_t name_len;
		uint32_t text_len;

		if (get16(&r, &name_len) != 0 || get32(&r, &text_len) != 0 ||
		    take(&r, name_len, &name) != 0 || take(&r, text_len, &text) != 0) {
			return -1;
		}

		if (dir != NULL) {
			if (write_file(dir, name, name_len, text, text_len) != 0) {
				return -2;
			}

			printf("file: %.*s\n", (int) name_len, (const char *) name);
			continue;
		}

		printf("// file: %.*s\n", (int) name_len, (const char *) name);
		fwrite(text, 1, text_len, stdout);

		if (text_len > 0 && text[text_len - 1] != '\n') {
			putchar('\n');
		}
	}

	return r.left == 0 ? 0 : -1;
}

int pb_cmd_show(int argc, char **argv)
{
	static const struct option longopts[] = {{"version", required_argument, NULL, PB_OPT_VERSION},
	                                         {"out", required_argument, NULL, PB_OPT_OUT},
	                                         {"help", no_argument, NULL, 'h'},
	                                         CLI_COMMON_LONG_OPTIONS,
	                                         {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	uint32_t number = 0;
	const char *dir = NULL;
	int code;

	cli_conn_opts_init(&conn);
	optind = 1;

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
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
			pb_usage(stdout, "show-schema");
			return CLI_EXIT_OK;
		}

		if (code == PB_OPT_VERSION) {
			if (pb_parse_number(optarg, 1, &number) != 0) {
				fprintf(stderr, PB_PROG ": bad value for --version: %s\n", optarg);
				return CLI_EXIT_USAGE;
			}
		} else if (code == PB_OPT_OUT) {
			dir = optarg;
		} else {
			pb_usage(stderr, "show-schema");
			return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 1 || strchr(argv[optind], '*') != NULL) {
		pb_usage(stderr, "show-schema");
		return CLI_EXIT_USAGE;
	}

	uint8_t body[4] = {(uint8_t) number, (uint8_t) (number >> 8), (uint8_t) (number >> 16),
	                   (uint8_t) (number >> 24)};
	uint8_t *reply = NULL;
	size_t len = 0;
	int rc = pb_call(&conn, "show", argv[optind], body, sizeof(body), &reply, &len);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	int pr = print_reply(reply, len, dir);

	rrc_ext_free(reply);

	if (pr == -1) {
		fputs(PB_PROG ": the reply of the server is not valid\n", stderr);
	}

	return pr == 0 ? CLI_EXIT_OK : CLI_EXIT_FAIL;
}
