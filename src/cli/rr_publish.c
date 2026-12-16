/* SPDX-License-Identifier: AGPL-3.0-only */

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "cli_common.h"

enum { OPT_ID = CLI_OPT_FIRST_FREE, OPT_MESSAGE_KEY, OPT_VALUE, OPT_VALUE_FILE, OPT_HEADER };

/* The hard maximum of a message on the wire is 8 MB: the server refuses a larger one. */
#define VALUE_MAX (8u * 1024u * 1024u)

static uint8_t value_buf[VALUE_MAX + 1u];

static void usage(FILE *to)
{
	fputs(
	    "Usage: rr_publish --id=UUID [options] TOPIC\n\n"
	    "Publish one message to a topic and wait until it is committed. Needs publish on the\n"
	    "topic. The value is read from --value, from --value-file, or from standard input. It is\n"
	    "sent as it is: a trailing newline is part of the value.\n\n"
	    "Options:\n"
	    "  --id=UUID             message id, required: 32 hex digits, dashes allowed. Publishing\n"
	    "                        the same id again is safe: the first message stays\n"
	    "  --message-key=TEXT    key of the message (default: empty)\n"
	    "  --value=TEXT          value of the message\n"
	    "  --value-file=FILE     read the value from this file\n"
	    "  --header=NAME:VALUE   a message header; repeat it for more, at most 8. NAME is 1 to 32\n"
	    "                        bytes of [A-Za-z0-9._-], must not start with rr. and must not\n"
	    "                        repeat another NAME, both in any case: write names in lower\n"
	    "                        case. VALUE is the rest after the first ':', up to 512 bytes,\n"
	    "                        may be empty; spaces after the ':' are part of the value\n"
	    "  -h, --help            show this text\n"
	    "  -v, --version         show the version\n\n",
	    to);

	cli_conn_opts_usage(to);
}

static int bad_value(const char *option, const char *value)
{
	fprintf(stderr, "rr_publish: bad value for --%s: %s\n", option, value);
	return CLI_EXIT_USAGE;
}

static int hex_digit(char ch)
{
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}

	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}

	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}

	return -1;
}

/* 32 hex digits, with dashes allowed between any two. Returns 0 on success, -1 on a bad id. */
static int parse_id(const char *s, uint8_t *out)
{
	size_t n = 0;
	uint8_t any = 0;

	for (; *s != '\0'; s++) {
		if (*s == '-') {
			continue;
		}

		int d = hex_digit(*s);

		if (d < 0 || n >= 2u * RRC_ID_BYTES) {
			return -1;
		}

		if (n % 2u == 0) {
			out[n / 2u] = (uint8_t) (d << 4);
		} else {
			out[n / 2u] = (uint8_t) (out[n / 2u] | d);
		}

		n++;
	}

	for (size_t i = 0; i < RRC_ID_BYTES; i++) {
		any |= out[i];
	}

	return n == 2u * RRC_ID_BYTES && any != 0 ? 0 : -1;
}

static int name_byte(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
	       c == '_' || c == '-';
}

/* The server's rules for header number n, so the error names the rule; rrc_publish checks too. */
static int check_header(size_t n, const rrc_header_t *h)
{
	if (h->name_len == 0) {
		fprintf(stderr, "rr_publish: header %zu: the name is empty\n", n);
		return -1;
	}

	if (h->name_len > RRC_HEADER_NAME_MAX) {
		fprintf(stderr, "rr_publish: header %zu: the name is %zu bytes, above the limit of %u\n", n,
		        h->name_len, RRC_HEADER_NAME_MAX);
		return -1;
	}

	for (size_t i = 0; i < h->name_len; i++) {
		if (!name_byte((unsigned char) h->name[i])) {
			fprintf(stderr,
			        "rr_publish: header %zu: the name %.*s has a byte outside "
			        "[A-Za-z0-9._-]\n",
			        n, (int) h->name_len, h->name);
			return -1;
		}
	}

	if (h->name_len >= 3u && tolower((unsigned char) h->name[0]) == 'r' &&
	    tolower((unsigned char) h->name[1]) == 'r' && h->name[2] == '.') {
		fprintf(stderr,
		        "rr_publish: header %zu: the name %.*s starts with " RRC_HEADER_BROKER_PREFIX
		        " (any case): such names are the broker's\n",
		        n, (int) h->name_len, h->name);
		return -1;
	}

	if (h->value_len > RRC_HEADER_VALUE_MAX) {
		fprintf(stderr, "rr_publish: header %zu: the value is %zu bytes, above the limit of %u\n",
		        n, h->value_len, RRC_HEADER_VALUE_MAX);
		return -1;
	}

	return 0;
}

/* Names that passed check_header compare without case by OR 0x20 on each byte. */
static int same_name(const rrc_header_t *a, const rrc_header_t *b)
{
	if (a->name_len != b->name_len) {
		return 0;
	}

	for (size_t i = 0; i < a->name_len; i++) {
		if (((unsigned char) a->name[i] | 0x20u) != ((unsigned char) b->name[i] | 0x20u)) {
			return 0;
		}
	}

	return 1;
}

/* Header n repeats an earlier name: the server compares names without case. */
static int check_repeat(const rrc_header_t *headers, size_t n)
{
	for (size_t j = 0; j < n; j++) {
		if (same_name(&headers[j], &headers[n])) {
			fprintf(stderr, "rr_publish: header %zu: the name %.*s repeats header %zu\n", n + 1u,
			        (int) headers[n].name_len, headers[n].name, j + 1u);
			return -1;
		}
	}

	return 0;
}

/* Reads up to limit bytes and one more, so the caller sees an overflow. */
static int read_value(FILE *f, size_t limit, size_t *len)
{
	size_t got = fread(value_buf, 1, limit + 1u, f);

	if (ferror(f)) {
		return -1;
	}

	*len = got;
	return 0;
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"id", required_argument, NULL, OPT_ID},
	    {"message-key", required_argument, NULL, OPT_MESSAGE_KEY},
	    {"value", required_argument, NULL, OPT_VALUE},
	    {"value-file", required_argument, NULL, OPT_VALUE_FILE},
	    {"header", required_argument, NULL, OPT_HEADER},
	    {"help", no_argument, NULL, 'h'},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	uint8_t id[RRC_ID_BYTES] = {0};
	const char *id_text = NULL;
	const char *message_key = "";
	const char *value_text = NULL;
	const char *value_file = NULL;
	rrc_header_t headers[RRC_HEADERS_MAX];
	size_t header_args = 0;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = cli_getopt(argc, argv, "", longopts)) != -1) {
		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_publish");
			return CLI_EXIT_OK;
		}

		int taken = cli_conn_opts_take(&conn, code, optarg);

		if (taken < 0) {
			return bad_value(cli_option_name(longopts, code), optarg);
		}

		if (taken > 0) {
			continue;
		}

		switch (code) {
			case OPT_ID:
				id_text = optarg;
				break;
			case OPT_MESSAGE_KEY:
				message_key = optarg;
				break;
			case OPT_VALUE:
				value_text = optarg;
				break;
			case OPT_VALUE_FILE:
				value_file = optarg;
				break;
			case OPT_HEADER: {
				const char *colon = strchr(optarg, ':');

				if (colon == NULL) {
					fprintf(stderr, "rr_publish: bad value for --header: %s (wanted NAME:VALUE)\n",
					        optarg);
					return CLI_EXIT_USAGE;
				}

				if (header_args < RRC_HEADERS_MAX) {
					rrc_header_t *h = &headers[header_args];

					h->name = optarg;
					h->name_len = (size_t) (colon - optarg);
					h->value = (const uint8_t *) colon + 1;
					h->value_len = strlen(colon + 1);
				}

				header_args++;
				break;
			}
			case 'h':
				usage(stdout);
				return CLI_EXIT_OK;
			default:
				usage(stderr);
				return CLI_EXIT_USAGE;
		}
	}

	if (argc - optind != 1 || (value_text != NULL && value_file != NULL)) {
		usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (id_text == NULL) {
		fputs("rr_publish: --id is required: the publisher supplies the message id\n", stderr);
		return CLI_EXIT_USAGE;
	}

	if (parse_id(id_text, id) != 0) {
		return bad_value("id", id_text);
	}

	if (header_args > RRC_HEADERS_MAX) {
		fprintf(stderr, "rr_publish: %zu headers, above the limit of %u\n", header_args,
		        RRC_HEADERS_MAX);
		return CLI_EXIT_FAIL;
	}

	for (size_t i = 0; i < header_args; i++) {
		if (check_header(i + 1u, &headers[i]) != 0 || check_repeat(headers, i) != 0) {
			return CLI_EXIT_FAIL;
		}
	}

	size_t value_len = 0;

	if (value_text != NULL) {
		value_len = strlen(value_text);

		if (value_len > VALUE_MAX) {
			fputs("rr_publish: the value is above the largest message (8 MB)\n", stderr);
			return CLI_EXIT_USAGE;
		}

		memcpy(value_buf, value_text, value_len);
	} else {
		FILE *in = value_file == NULL ? stdin : fopen(value_file, "rb");
		int read_rc = in == NULL ? -1 : read_value(in, VALUE_MAX, &value_len);

		if (in != NULL && value_file != NULL) {
			fclose(in);
		}

		if (read_rc != 0) {
			fprintf(stderr, "rr_publish: cannot read the value from %s\n",
			        value_file == NULL ? "standard input" : value_file);
			return CLI_EXIT_USAGE;
		}

		if (value_len > VALUE_MAX) {
			fputs("rr_publish: the value is above the largest message (8 MB)\n", stderr);
			return CLI_EXIT_USAGE;
		}
	}

	rrc_conn_t *c = NULL;
	int rc = cli_connect("rr_publish", &conn, &c);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	size_t key_len = strlen(message_key);

	if (key_len + value_len > rrc_server_info(c)->max_message_bytes) {
		fprintf(stderr, "rr_publish: key and value are %zu bytes, above the server maximum of %u\n",
		        key_len + value_len, (unsigned) rrc_server_info(c)->max_message_bytes);
		rrc_close(c);
		return CLI_EXIT_FAIL;
	}

	int result = RRC_PUBLISH_OK;
	rrc_status_t st = RRC_OK;

	CLI_RETRY(st, c,
	          rrc_publish(c, argv[optind], id, message_key, key_len, value_buf, value_len, headers,
	                      header_args, &result));

	if (st != RRC_OK) {
		rc = cli_report("rr_publish", c, st);
	} else if (result == RRC_PUBLISH_CONFLICT) {
		printf("conflict: id %s was published before, the first message stays\n", id_text);
	} else {
		printf("published to %s, id %s\n", argv[optind], id_text);
	}

	rrc_close(c);
	return rc;
}
