/* SPDX-License-Identifier: AGPL-3.0-only */

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "cli_common.h"

enum { OPT_ID = CLI_OPT_FIRST_FREE, OPT_MESSAGE_KEY, OPT_VALUE, OPT_VALUE_FILE };

/* The hard maximum of a message on the wire is 8 MB: the server refuses a larger one. */
#define VALUE_MAX (8u * 1024u * 1024u)

static uint8_t value_buf[VALUE_MAX + 1u];

static void usage(FILE *to)
{
	fputs("Usage: rr_publish --id UUID [options] TOPIC\n\n"
	      "Publish one message to a topic and wait until it is committed. Needs publish on the\n"
	      "topic. The value is read from --value, from --value-file, or from standard input. It is\n"
	      "sent as it is: a trailing newline is part of the value.\n\n"
	      "Options:\n"
	      "  --id UUID             message id, required: 32 hex digits, dashes allowed. Publishing\n"
	      "                        the same id again is safe: the first message stays\n"
	      "  --message-key TEXT    key of the message (default: empty)\n"
	      "  --value TEXT          value of the message\n"
	      "  --value-file FILE     read the value from this file\n"
	      "  -h, --help            show this text\n\n",
	      to);

	if (to == stderr) {
		cli_conn_opts_usage();
	} else {
		fputs("Connection options:\n"
		      "  --host HOST --port PORT --cert FILE --key FILE --ca FILE\n"
		      "  --server-id ID --timeout SECONDS --profile=NAME\n",
		      to);
	}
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
	    {"help", no_argument, NULL, 'h'},
	    CLI_COMMON_LONG_OPTIONS,
	    {NULL, 0, NULL, 0}};
	cli_conn_opts_t conn;
	uint8_t id[RRC_ID_BYTES] = {0};
	const char *id_text = NULL;
	const char *message_key = "";
	const char *value_text = NULL;
	const char *value_file = NULL;
	int code;

	cli_conn_opts_init(&conn);

	while ((code = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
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

		if (in == NULL || read_value(in, VALUE_MAX, &value_len) != 0) {
			fprintf(stderr, "rr_publish: cannot read the value from %s\n",
			        value_file == NULL ? "standard input" : value_file);
			return CLI_EXIT_USAGE;
		}

		if (value_file != NULL) {
			fclose(in);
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
	rrc_status_t st = rrc_publish(c, argv[optind], id, message_key, key_len, value_buf, value_len,
	                              &result);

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
