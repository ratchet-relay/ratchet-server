/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cli_common.h"
#include "cli_profile.h"

/* The backoff of a retry: the first wait, doubled after each try up to the last. */
#define RETRY_FIRST_MS 100u
#define RETRY_MAX_MS 1000u

/* The options of the connection that cli_connect opened last: a STOPPING retry connects again. */
static cli_conn_opts_t last_opts;
static const char *last_prog = "rr";

/* The last version that accepts the protocol of a connection, when it was deprecated, else 0. */
static uint16_t deprecated_last;
static const char *deprecated_prog = "rr";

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
	o->no_retry = false;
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

static void usage_text(FILE *to, bool retry)
{
	fputs("Connection options:\n"
	      "  -H, --host=HOST        node to call (default 127.0.0.1)\n"
	      "  -p, --port=PORT        client port of the node (default 7443)\n"
	      "  -c, --cert=FILE        client certificate, PEM (required)\n"
	      "  -k, --key=FILE         key of the client certificate, PEM (required)\n"
	      "  -A, --ca=FILE          CA that signed the server certificates, PEM (required)\n"
	      "  -s, --server-id=ID     SPIFFE ID the server must present (default: check the chain "
	      "only)\n",
	      to);
	fputs(
	    retry
	        ? "  -t, --timeout=SECONDS  limit for connect, read and write, and for trying again a\n"
	          "                         request that the node did not take (default 10)\n"
			: "  -t, --timeout=SECONDS  limit for connect, read and write (default 10)\n",
	    to);
	fputs(
	    "      --profile=NAME     read the options left out from a profile (default: RR_PROFILE,\n"
	    "                         else \"default\" when it exists and no --cert, --key or --ca is\n"
	    "                         given); a profile is "
	    "~/.config/ratchet/profiles/NAME/profile.conf\n\n",
	    to);

	if (retry) {
		fputs(
		    "Exit codes: 0 done, 1 failed or refused, 2 usage error, 3 no answer from the node or "
		    "no\nleader for the request (a change that was sent may be done: look before you run "
		    "it\nagain), 8 the node did not take the request within -t (busy or stopping: "
		    "nothing\nchanged, run it again).\n",
		    to);
	}
}

void cli_conn_opts_usage(FILE *to)
{
	usage_text(to, true);
}

void cli_conn_opts_usage_no_retry(FILE *to)
{
	usage_text(to, false);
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

bool cli_not_taken(rrc_status_t st, int server_error)
{
	return rrc_not_taken(st, server_error) != 0;
}

int cli_result_exit(rrc_status_t st, int server_error)
{
	if (st == RRC_ERR_SERVER && server_error == RRC_SRV_NO_LEADER) {
		return CLI_EXIT_NO_ANSWER;
	}

	if (cli_not_taken(st, server_error)) {
		return CLI_EXIT_NOT_TAKEN;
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

/* The CLI uses only the public client API (layering), so the clock is POSIX here. */
static uint64_t now_us(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}

	return (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
}

static void sleep_ms(uint32_t ms)
{
	struct timespec ts = {(time_t) (ms / 1000u), (long) (ms % 1000u) * 1000000L};

	/* A signal cuts the sleep short: sleep the rest. */
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
	}
}

/* The time left of the -t limit of the request. A clock that fails leaves none. */
static uint64_t left_us(const cli_retry_t *r)
{
	uint64_t now = now_us();
	uint64_t used = now >= r->start_us && now != 0 ? now - r->start_us : r->limit_us;

	return used < r->limit_us ? r->limit_us - used : 0;
}

/* The time left in ms for the limit of one try, at least 1 (0 means the default in the library). */
static uint32_t left_ms(const cli_retry_t *r)
{
	uint64_t ms = left_us(r) / 1000u;

	return ms == 0 ? 1u : (ms > UINT32_MAX ? UINT32_MAX : (uint32_t) ms);
}

static void retry_begin(cli_retry_t *r, uint32_t limit_ms)
{
	r->start_us = now_us();
	r->limit_us = (uint64_t) limit_ms * 1000u;
	r->wait_ms = RETRY_FIRST_MS;
}

/*
 * Wait before the next try: the backoff and up to a quarter more, so that many tools that met the
 * same election do not try again at once. False, without a wait, when the wait would end at or
 * after the limit: the request then gives up.
 */
static bool backoff(cli_retry_t *r)
{
	uint32_t wait = r->wait_ms + (uint32_t) (now_us() % (r->wait_ms / 4u + 1u));

	if ((uint64_t) wait * 1000u >= left_us(r)) {
		return false;
	}

	sleep_ms(wait);
	r->wait_ms = r->wait_ms >= RETRY_MAX_MS / 2u ? RETRY_MAX_MS : r->wait_ms * 2u;
	return left_us(r) >= 1000u;
}

static rrc_status_t fill_options(const cli_conn_opts_t *o, rrc_options_t **out)
{
	rrc_options_t *opts = NULL;
	rrc_status_t st = rrc_options_new(&opts);

	if (st == RRC_OK) {
		st = rrc_options_set_node(opts, o->host, o->port);
	}

	if (st == RRC_OK) {
		st = rrc_options_set_tls(opts, o->cert, o->key, o->ca);
	}

	if (st == RRC_OK) {
		st = rrc_options_set_server_id(opts, o->server_id);
	}

	if (st != RRC_OK) {
		rrc_options_free(opts);
		opts = NULL;
	}

	*out = opts;
	return st;
}

/* A protocol version as the release that brought it: 0x0001 is 0.1, 0x0103 is 1.3. */
static void version_text(uint16_t v, char *out, size_t cap)
{
	snprintf(out, cap, "%u.%u", (unsigned) (v >= 0x0100u ? v >> 8 : 0u),
	         (unsigned) (v >= 0x0100u ? v & 0xFFu : v));
}

static void print_versions(const char *prog, const rrc_versions_t *node)
{
	rrc_versions_t own;
	char lo[16];
	char hi[16];
	char own_lo[16];
	char own_hi[16];

	rrc_protocol_versions(&own);
	version_text(node->min, lo, sizeof(lo));
	version_text(node->max, hi, sizeof(hi));
	version_text(own.min, own_lo, sizeof(own_lo));
	version_text(own.max, own_hi, sizeof(own_hi));

	if (node->min != 0) {
		fprintf(stderr, "%s: the node speaks client protocol versions %s to %s, ", prog, lo, hi);
	} else {
		fprintf(stderr, "%s: the node speaks client protocol versions up to %s, ", prog, hi);
	}

	fprintf(stderr, "this client %s to %s: upgrade the %s\n", own_lo, own_hi,
	        node->min > own.max ? "client" : "node");
}

static void print_deprecated(void)
{
	rrc_versions_t own;
	char agreed[16];
	char last[16];

	(void) fflush(stdout);
	rrc_protocol_versions(&own);
	version_text(own.max, agreed, sizeof(agreed));

	if (deprecated_last >= 0x0100u) {
		snprintf(last, sizeof(last), "%u.x", (unsigned) (deprecated_last >> 8));
	} else {
		version_text(deprecated_last, last, sizeof(last));
	}

	fprintf(stderr,
	        "%s: this client's protocol (%s) is deprecated: nodes after %s refuse it; upgrade the "
	        "client\n",
	        deprecated_prog, agreed, last);
}

/* A deprecated protocol is reported once, after the command, on stderr. */
static void note_deprecated(const char *prog, const rrc_conn_t *c)
{
	uint16_t last = 0;

	if (rrc_conn_deprecated(c, &last) == 0 || deprecated_last != 0) {
		return;
	}

	deprecated_last = last;
	deprecated_prog = prog;

	if (atexit(print_deprecated) != 0) {
		print_deprecated();
	}
}

/*
 * Connect within the time left. A node that refuses the hello with STOPPING is tried again, and
 * once it did, so is a refused or timed out connect (the node restarts): nothing was sent on it.
 */
static rrc_status_t open_conn(const cli_conn_opts_t *o, cli_retry_t *r, bool stopping,
                              rrc_conn_t **out, int *server_error, rrc_versions_t *node)
{
	rrc_options_t *opts = NULL;
	rrc_status_t st = fill_options(o, &opts);

	*server_error = RRC_SRV_NONE;

	for (bool again = st == RRC_OK; again;) {
		st = rrc_options_set_timeout_ms(opts, left_ms(r));

		if (st == RRC_OK) {
			st = rrc_connect_ex(opts, out, server_error, node);
		}

		stopping = stopping || (st == RRC_ERR_SERVER && *server_error == RRC_SRV_STOPPING);
		again = (st == RRC_ERR_SERVER && *server_error == RRC_SRV_STOPPING) ||
		        (stopping && (st == RRC_ERR_IO || st == RRC_ERR_TIMEOUT));
		again = again && !o->no_retry && backoff(r);
	}

	rrc_options_free(opts);
	return st;
}

int cli_connect(const char *prog, const cli_conn_opts_t *in, rrc_conn_t **out)
{
	rrc_status_t st;
	int server_error = RRC_SRV_NONE;
	rrc_versions_t node = {0, 0};
	cli_retry_t r;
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

	retry_begin(&r, cli_timeout_ms(o));
	st = open_conn(o, &r, false, out, &server_error, &node);

	if (st != RRC_OK) {
		fprintf(stderr, "%s: cannot connect to %s:%u: %s\n", prog, o->host, (unsigned) o->port,
		        st == RRC_ERR_SERVER ? rrc_server_strerror(server_error) : rrc_strerror(st));

		if (st == RRC_ERR_VERSION) {
			print_versions(prog, &node);
		}

		connect_hint(prog, o, st);
		return o->no_retry ? cli_status_exit(st) : cli_result_exit(st, server_error);
	}

	note_deprecated(prog, *out);
	(void) rrc_set_timeout(*out, o->timeout_ms);
	last_opts = resolved;
	last_prog = prog;
	return CLI_EXIT_OK;
}

void cli_retry_start(cli_retry_t *r, rrc_conn_t *c)
{
	uint32_t limit_ms = cli_timeout_ms(&last_opts);

	retry_begin(r, limit_ms);
	(void) rrc_set_timeout(c, limit_ms);
}

uint32_t cli_retry_left_ms(const cli_retry_t *r)
{
	return left_ms(r);
}

bool cli_retry(cli_retry_t *r, rrc_conn_t **c, rrc_status_t st)
{
	return cli_retry_on(r, c, st, st == RRC_ERR_SERVER ? rrc_last_server_error(*c) : RRC_SRV_NONE);
}

bool cli_retry_on(cli_retry_t *r, rrc_conn_t **c, rrc_status_t st, int server_error)
{
	if (!cli_not_taken(st, server_error) || !backoff(r)) {
		return false;
	}

	if (server_error != RRC_SRV_STOPPING) {
		return rrc_set_timeout(*c, left_ms(r)) == RRC_OK;
	}

	/* The node stops: a new connection to --host, which may be another node by then. */
	rrc_conn_t *fresh = NULL;
	int hello_error = RRC_SRV_NONE;
	rrc_versions_t node = {0, 0};
	rrc_status_t cst = open_conn(&last_opts, r, true, &fresh, &hello_error, &node);

	if (cst != RRC_OK) {
		fprintf(stderr, "%s: cannot connect again to %s:%u: %s\n", last_prog, last_opts.host,
		        (unsigned) last_opts.port,
		        cst == RRC_ERR_SERVER ? rrc_server_strerror(hello_error) : rrc_strerror(cst));

		if (cst == RRC_ERR_VERSION) {
			print_versions(last_prog, &node);
		}

		return false;
	}

	note_deprecated(last_prog, fresh);
	rrc_close(*c);
	*c = fresh;
	return true;
}

int cli_report(const char *prog, const rrc_conn_t *c, rrc_status_t st)
{
	int server_error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (server_error == RRC_SRV_NO_LEADER) {
		fprintf(stderr, "%s: no leader for the group of this request: " CLI_NO_LEADER_FIX "\n",
		        prog);
	} else if (cli_not_taken(st, server_error) && !last_opts.no_retry) {
		fprintf(stderr, "%s: %s; nothing was changed (tried again until the -t limit)\n", prog,
		        rrc_server_strerror(server_error));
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

	if (st == RRC_ERR_VERSION) {
		rrc_versions_t node;

		rrc_last_node_versions(c, &node);
		print_versions(prog, &node);
	}

	return cli_result_exit(st, server_error);
}
