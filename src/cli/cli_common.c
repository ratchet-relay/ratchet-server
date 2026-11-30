#include <stdio.h>

#include "cli_common.h"

void cli_conn_opts_init(cli_conn_opts_t *o)
{
	o->host = "127.0.0.1";
	o->port = (uint16_t) CLI_PORT_DEFAULT;
	o->cert = NULL;
	o->key = NULL;
	o->ca = NULL;
	o->server_id = NULL;
	o->timeout_ms = 0;
}

int cli_conn_opts_take(cli_conn_opts_t *o, int code, const char *arg)
{
	uint64_t v = 0;

	switch (code) {
		case CLI_OPT_HOST:
			o->host = arg;
			return 1;
		case CLI_OPT_PORT:
			if (cli_parse_u64(arg, &v) != 0 || v == 0 || v > UINT16_MAX) {
				return -1;
			}

			o->port = (uint16_t) v;
			return 1;
		case CLI_OPT_CERT:
			o->cert = arg;
			return 1;
		case CLI_OPT_KEY:
			o->key = arg;
			return 1;
		case CLI_OPT_CA:
			o->ca = arg;
			return 1;
		case CLI_OPT_SERVER_ID:
			o->server_id = arg;
			return 1;
		case CLI_OPT_TIMEOUT:
			if (cli_parse_u64(arg, &v) != 0 || v == 0 || v > UINT32_MAX / 1000u) {
				return -1;
			}

			o->timeout_ms = (uint32_t) (v * 1000u);
			return 1;
		default:
			return 0;
	}
}

const char *cli_option_name(const struct option *opts, int code)
{
	for (; opts->name != NULL; opts++) {
		if (opts->val == code) {
			return opts->name;
		}
	}

	return "option";
}

void cli_conn_opts_usage(void)
{
	fputs("Connection options:\n"
	      "  --host HOST        node to call (default 127.0.0.1)\n"
	      "  --port PORT        client port of the node (default 7443)\n"
	      "  --cert FILE        client certificate, PEM (required)\n"
	      "  --key FILE         key of the client certificate, PEM (required)\n"
	      "  --ca FILE          CA that signed the server certificates, PEM (required)\n"
	      "  --server-id ID     SPIFFE ID the server must present (default: check the chain only)\n"
	      "  --timeout SECONDS  limit for connect, read and write (default 10)\n",
	      stderr);
}

int cli_connect(const char *prog, const cli_conn_opts_t *o, rrc_conn_t **out)
{
	rrc_options_t opts = {0};
	rrc_status_t st;

	if (o->cert == NULL || o->key == NULL || o->ca == NULL) {
		fprintf(stderr, "%s: --cert, --key and --ca are required\n", prog);
		return CLI_EXIT_USAGE;
	}

	opts.host = o->host;
	opts.port = o->port;
	opts.cert_file = o->cert;
	opts.key_file = o->key;
	opts.ca_file = o->ca;
	opts.server_id = o->server_id;
	opts.timeout_ms = o->timeout_ms;
	st = rrc_connect(&opts, out);

	if (st != RRC_OK) {
		fprintf(stderr, "%s: cannot connect to %s:%u: %s\n", prog, o->host, (unsigned) o->port,
		        rrc_strerror(st));
		return CLI_EXIT_FAIL;
	}

	return CLI_EXIT_OK;
}

int cli_report(const char *prog, const rrc_conn_t *c, rrc_status_t st)
{
	if (st == RRC_ERR_SERVER) {
		fprintf(stderr, "%s: the server refused the request: %s\n", prog,
		        rrc_server_strerror(rrc_last_server_error(c)));
	} else if (st == RRC_ERR_REJECTED) {
		const rrc_rejection_t *j = rrc_last_rejection(c);

		fprintf(stderr, "%s: extension %s rejected the message, code %u%s%s\n", prog, j->ext,
		        (unsigned) j->code, j->text[0] != '\0' ? ": " : "", j->text);
	} else {
		fprintf(stderr, "%s: %s\n", prog, rrc_strerror(st));
	}

	return CLI_EXIT_FAIL;
}
