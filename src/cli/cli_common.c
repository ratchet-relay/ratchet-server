/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "cli_common.h"
#include "cli_profile.h"

void cli_conn_opts_init(cli_conn_opts_t *o)
{
	o->host = "127.0.0.1";
	o->port = (uint16_t) CLI_PORT_DEFAULT;
	o->cert = NULL;
	o->key = NULL;
	o->ca = NULL;
	o->server_id = NULL;
	o->profile = NULL;
	o->timeout_ms = 0;
	o->given = 0;
	o->resolved = false;
}

uint32_t cli_timeout_ms(const cli_conn_opts_t *o)
{
	return o->timeout_ms != 0 ? o->timeout_ms : CLI_TIMEOUT_MS_DEFAULT;
}

int cli_conn_opts_take(cli_conn_opts_t *o, int code, const char *arg)
{
	uint64_t v = 0;

	switch (code) {
		case CLI_OPT_HOST:
			o->host = arg;
			o->given |= CLI_FIELD_HOST;
			return 1;
		case CLI_OPT_PORT:
			if (cli_parse_u64(arg, &v) != 0 || v == 0 || v > UINT16_MAX) {
				return -1;
			}

			o->port = (uint16_t) v;
			o->given |= CLI_FIELD_PORT;
			return 1;
		case CLI_OPT_CERT:
			o->cert = arg;
			o->given |= CLI_FIELD_CERT;
			return 1;
		case CLI_OPT_KEY:
			o->key = arg;
			o->given |= CLI_FIELD_KEY;
			return 1;
		case CLI_OPT_CA:
			o->ca = arg;
			o->given |= CLI_FIELD_CA;
			return 1;
		case CLI_OPT_SERVER_ID:
			o->server_id = arg;
			o->given |= CLI_FIELD_SERVER_ID;
			return 1;
		case CLI_OPT_PROFILE:
			if (!cli_profile_name_valid(arg)) {
				return -1;
			}

			o->profile = arg;
			return 1;
		case CLI_OPT_TIMEOUT:
			if (cli_parse_u64(arg, &v) != 0 || v == 0 || v > UINT32_MAX / 1000u) {
				return -1;
			}

			o->timeout_ms = (uint32_t) (v * 1000u);
			o->given |= CLI_FIELD_TIMEOUT;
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

void cli_conn_opts_usage(FILE *to)
{
	fputs(
	    "Connection options:\n"
	    "  -H, --host=HOST        node to call (default 127.0.0.1)\n"
	    "  -p, --port=PORT        client port of the node (default 7443)\n"
	    "  -c, --cert=FILE        client certificate, PEM (required)\n"
	    "  -k, --key=FILE         key of the client certificate, PEM (required)\n"
	    "  -A, --ca=FILE          CA that signed the server certificates, PEM (required)\n"
	    "  -s, --server-id=ID     SPIFFE ID the server must present (default: check the chain "
	    "only)\n"
	    "  -t, --timeout=SECONDS  limit for connect, read and write (default 10)\n"
	    "      --profile=NAME     read the options left out from a profile (default: RR_PROFILE,\n"
	    "                         else \"default\" when it exists and no --cert, --key or --ca is\n"
	    "                         given); a profile is "
	    "~/.config/ratchet/profiles/NAME/profile.conf\n\n"
	    "Exit codes: 0 done, 1 failed or refused, 2 usage error, 3 no answer from the node or no\n"
	    "leader for the request (a change that was sent may be done: look before you run it\n"
	    "again).\n",
	    to);
}

static void apply(cli_conn_opts_t *o, const cli_profile_t *p)
{
	uint8_t take = (uint8_t) (p->fields & ~o->given);

	if ((take & CLI_FIELD_HOST) != 0) {
		o->host = p->host;
	}

	if ((take & CLI_FIELD_PORT) != 0) {
		o->port = p->port;
	}

	if ((take & CLI_FIELD_CERT) != 0) {
		o->cert = p->cert;
	}

	if ((take & CLI_FIELD_KEY) != 0) {
		o->key = p->key;
	}

	if ((take & CLI_FIELD_CA) != 0) {
		o->ca = p->ca;
	}

	if ((take & CLI_FIELD_SERVER_ID) != 0) {
		o->server_id = p->server_id;
	}

	if ((take & CLI_FIELD_TIMEOUT) != 0) {
		o->timeout_ms = p->timeout_ms;
	}
}

int cli_conn_opts_resolve(const char *prog, cli_conn_opts_t *o)
{
	static cli_profile_t profile;
	const char *name = o->profile;
	const char *from = "--profile";
	bool found = false;

	if (o->resolved) {
		return CLI_EXIT_OK;
	}

	o->resolved = true;

	if (name == NULL) {
		name = getenv("RR_PROFILE");
		from = "RR_PROFILE";
	}

	if (name != NULL && name[0] == '\0') {
		name = NULL;
	}

	if (name == NULL) {
		if ((o->given & (CLI_FIELD_CERT | CLI_FIELD_KEY | CLI_FIELD_CA)) != 0) {
			return CLI_EXIT_OK;
		}

		name = CLI_PROFILE_DEFAULT;
		from = NULL;
	}

	if (!cli_profile_name_valid(name)) {
		fprintf(stderr,
		        "%s: not a profile name: 1 to %u letters, digits . _ -, starting with a letter or "
		        "a digit (%s = %s)\n",
		        prog, (unsigned) CLI_PROFILE_NAME_MAX, from, name);
		return CLI_EXIT_USAGE;
	}

	if (from == NULL && cli_profile_dir(name, profile.path, sizeof(profile.path)) != 0) {
		return CLI_EXIT_OK;
	}

	if (cli_profile_load(prog, name, &profile, &found) != 0) {
		return CLI_EXIT_FAIL;
	}

	if (!found && from != NULL) {
		fprintf(stderr, "%s: profile %s not found: %s does not exist (%s = %s)\n", prog, name,
		        profile.path, from, name);
		return CLI_EXIT_USAGE;
	}

	if (found) {
		apply(o, &profile);
	}

	return CLI_EXIT_OK;
}

/* TLS 1.3: a node that refuses the client certificate closes the link after the handshake. */
static void connect_hint(const char *prog, const cli_conn_opts_t *o, rrc_status_t st)
{
	if (st == RRC_ERR_TLS) {
		fprintf(stderr,
		        "%s: hint: the CA file %s must hold the CA that signed the node certificates,\n"
		        "  and the key %s must belong to the certificate %s\n",
		        prog, o->ca, o->key, o->cert);
	} else if (st == RRC_ERR_IO) {
		fprintf(stderr,
		        "%s: hint: is a node listening on %s:%u? If one is, it refused the certificate:\n"
		        "  the node trusts another client CA (tls_ca in its rr.conf), or the certificate\n"
		        "  expired (openssl x509 -noout -enddate -in %s)\n",
		        prog, o->host, (unsigned) o->port, o->cert);
	}
}

static bool readable(const char *prog, const char *option, const char *path)
{
	FILE *f = fopen(path, "rb");

	if (f == NULL) {
		fprintf(stderr, "%s: cannot read the file (%s = %s)\n", prog, option, path);
		return false;
	}

	fclose(f);
	return true;
}

int cli_tls_files_check(const char *prog, const cli_conn_opts_t *o)
{
	if (!readable(prog, "--cert", o->cert) || !readable(prog, "--key", o->key) ||
	    !readable(prog, "--ca", o->ca)) {
		return CLI_EXIT_FAIL;
	}

	return CLI_EXIT_OK;
}

int cli_status_exit(rrc_status_t st)
{
	switch (st) {
		case RRC_OK:
			return CLI_EXIT_OK;
		case RRC_ERR_IO:
		case RRC_ERR_TIMEOUT:
		case RRC_ERR_TLS:
		case RRC_ERR_REDIRECTS:
			return CLI_EXIT_NO_ANSWER;
		default:
			return CLI_EXIT_FAIL;
	}
}

int cli_result_exit(rrc_status_t st, int server_error)
{
	if (st == RRC_ERR_SERVER && server_error == RRC_SRV_NO_LEADER) {
		return CLI_EXIT_NO_ANSWER;
	}

	return cli_status_exit(st);
}

int cli_health_exit(int state)
{
	switch (state) {
		case RRC_HEALTH_OK:
			return CLI_EXIT_OK;
		case RRC_HEALTH_UNHEALTHY:
			return CLI_EXIT_UNHEALTHY;
		default:
			return CLI_EXIT_DEGRADED;
	}
}

int cli_connect(const char *prog, const cli_conn_opts_t *in, rrc_conn_t **out)
{
	rrc_options_t opts = {0};
	rrc_status_t st;
	cli_conn_opts_t resolved = *in;
	const cli_conn_opts_t *o = &resolved;
	int rc = cli_conn_opts_resolve(prog, &resolved);

	if (rc != CLI_EXIT_OK) {
		return rc;
	}

	if (o->cert == NULL || o->key == NULL || o->ca == NULL) {
		fprintf(stderr, "%s: --cert, --key and --ca are required, or a profile (--profile=NAME)\n",
		        prog);
		return CLI_EXIT_USAGE;
	}

	rc = cli_tls_files_check(prog, o);

	if (rc != CLI_EXIT_OK) {
		return rc;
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
		connect_hint(prog, o, st);
		return cli_status_exit(st);
	}

	return CLI_EXIT_OK;
}

int cli_report(const char *prog, const rrc_conn_t *c, rrc_status_t st)
{
	int server_error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (server_error == RRC_SRV_NO_LEADER) {
		fprintf(stderr, "%s: no leader for the group of this request: " CLI_NO_LEADER_FIX "\n",
		        prog);
	} else if (st == RRC_ERR_SERVER) {
		fprintf(stderr, "%s: the server refused the request: %s\n", prog,
		        rrc_server_strerror(server_error));
	} else if (st == RRC_ERR_REJECTED) {
		const rrc_rejection_t *j = rrc_last_rejection(c);

		fprintf(stderr, "%s: extension %s rejected the message, code %u%s%s\n", prog, j->ext,
		        (unsigned) j->code, j->text[0] != '\0' ? ": " : "", j->text);
	} else {
		fprintf(stderr, "%s: %s\n", prog, rrc_strerror(st));
	}

	return cli_result_exit(st, server_error);
}
