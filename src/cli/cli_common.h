/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_COMMON_H
#define RR_CLI_COMMON_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "cli_args.h"
#include "ratchet/client/rr_client.h"

#define CLI_PORT_DEFAULT 7443u
/* The limit of the client library when -t is not given; the help says "default 10". */
#define CLI_TIMEOUT_MS_DEFAULT 10000u

/* The connection options as long options. Put this in the long option table of a tool. */
#define CLI_COMMON_LONG_OPTIONS                                                                    \
	{"host", required_argument, NULL, CLI_OPT_HOST},                                               \
	    {"port", required_argument, NULL, CLI_OPT_PORT},                                           \
	    {"cert", required_argument, NULL, CLI_OPT_CERT},                                           \
	    {"key", required_argument, NULL, CLI_OPT_KEY},                                             \
	    {"ca", required_argument, NULL, CLI_OPT_CA},                                               \
	    {"server-id", required_argument, NULL, CLI_OPT_SERVER_ID},                                 \
	    {"version", no_argument, NULL, CLI_OPT_VERSION},                                           \
	    {"profile", required_argument, NULL, CLI_OPT_PROFILE},                                     \
	{                                                                                              \
		"timeout", required_argument, NULL, CLI_OPT_TIMEOUT                                        \
	}

typedef struct cli_conn_opts {
	const char *host;
	uint16_t port;
	const char *cert;
	const char *key;
	const char *ca;
	const char *server_id;
	const char *profile; /* from --profile, NULL when not given */
	uint32_t timeout_ms;
	uint8_t given; /* CLI_FIELD_* bits of the options on the command line */
	bool no_retry; /* one try: cli_connect does not wait for a stopping node (rr_health) */
	bool resolved; /* the profile was applied */
} cli_conn_opts_t;

void cli_conn_opts_init(cli_conn_opts_t *o);

/* The -t limit in ms for a wait of the tool itself: CLI_TIMEOUT_MS_DEFAULT when not given. */
uint32_t cli_timeout_ms(const cli_conn_opts_t *o);

/* Handle a CLI_OPT_* code. Returns 1 when taken, 0 when it is not a common one, -1 on a bad value.
 */
int cli_conn_opts_take(cli_conn_opts_t *o, int code, const char *arg);

/* The long name of the option with this code, for an error message. */
const char *cli_option_name(const struct option *opts, int code);

/* The help text of the common options, for the usage message of a tool. */
void cli_conn_opts_usage(FILE *to);

/* As cli_conn_opts_usage, for a tool that tries once and gives its own exit codes (rr_health). */
void cli_conn_opts_usage_no_retry(FILE *to);

/*
 * Fill the options that the command line left out from a profile: --profile, else RR_PROFILE, else
 * the profile "default" when it exists and no --cert, --key or --ca was given. A named profile
 * that does not exist is an error. Runs once: later calls return CLI_EXIT_OK. The strings stay
 * valid to the end of the process; one profile is read per process. Returns a CLI_EXIT_* code.
 * A tool that reads the options before cli_connect, or copies them and changes one, calls it
 * first.
 */
int cli_conn_opts_resolve(const char *prog, cli_conn_opts_t *o);

/*
 * Connect with the profile applied. Prints why it failed to stderr. Returns a CLI_EXIT_* code: an
 * unreadable --cert, --key or --ca is CLI_EXIT_FAIL, so CLI_EXIT_NO_ANSWER means only the node.
 */
int cli_connect(const char *prog, const cli_conn_opts_t *in, rrc_conn_t **out);

/*
 * Retry of a request that the node did not take: BUSY, STOPPING and NO_LEADER (after the NO_LEADER
 * tries of the client library). Never a timeout, a lost connection or any other answer: their
 * outcome is unknown or a retry gives the same. One request may use the whole -t: no try starts
 * and no wait ends after it, and each try gets only the time left (the client library's NO_LEADER
 * tries can still pass it by about 1.5 s, issue 245). STOPPING opens a new connection to --host,
 * also across a restart of the node. The tools run one connection at a time: cli_connect keeps
 * the options for it.
 *
 *     CLI_RETRY(st, c, rrc_topic_create(c, ...));
 *
 * c may change: a STOPPING retry replaces the connection, and the call is made on the new one.
 */
typedef struct cli_retry {
	uint64_t start_us;
	uint64_t limit_us;
	uint32_t wait_ms; /* the next backoff wait */
} cli_retry_t;

void cli_retry_start(cli_retry_t *r, rrc_conn_t *c);

/* True when the request is to be sent again on *c, after a wait. */
bool cli_retry(cli_retry_t *r, rrc_conn_t **c, rrc_status_t st);

/* As cli_retry, with the server error given: for a call that reports it elsewhere. */
bool cli_retry_on(cli_retry_t *r, rrc_conn_t **c, rrc_status_t st, int server_error);

/* The time left of the -t limit in ms, at least 1: the limit of a connection the call opens. */
uint32_t cli_retry_left_ms(const cli_retry_t *r);

/* st = call, tried again on c while cli_retry says so. c must be a variable of type rrc_conn_t *.
 */
#define CLI_RETRY(st, c, call)                                                                     \
	do {                                                                                           \
		cli_retry_t cli_retry_;                                                                    \
		cli_retry_start(&cli_retry_, (c));                                                         \
		do {                                                                                       \
			(st) = (call);                                                                         \
		} while (cli_retry(&cli_retry_, &(c), (st)));                                              \
	} while (0)

/* True for a server answer that says the request was not taken: BUSY, STOPPING, NO_LEADER. */
bool cli_not_taken(rrc_status_t st, int server_error);

/* CLI_EXIT_FAIL, after a line on stderr, when --cert, --key or --ca cannot be read. */
int cli_tls_files_check(const char *prog, const cli_conn_opts_t *o);

/* The exit code of a client status: CLI_EXIT_NO_ANSWER when no reply came, else CLI_EXIT_FAIL. */
int cli_status_exit(rrc_status_t st);

/*
 * As cli_status_exit, but a refusal with RRC_SRV_NO_LEADER is CLI_EXIT_NO_ANSWER, and one with
 * RRC_SRV_BUSY or RRC_SRV_STOPPING is CLI_EXIT_NOT_TAKEN: a retry helps.
 */
int cli_result_exit(rrc_status_t st, int server_error);

/* The fix for a group with no leader, to print after the error. */
#define CLI_NO_LEADER_FIX                                                                          \
	"a majority of the group's voters must be up (rr_cluster list-nodes shows which nodes "        \
	"answer)"

/* The exit code of a health state: 0 ok, CLI_EXIT_DEGRADED, CLI_EXIT_UNHEALTHY; unknown is
 * degraded. */
int cli_health_exit(int state);

/* Print the failure of a request to stderr and return its exit code (cli_result_exit). */
int cli_report(const char *prog, const rrc_conn_t *c, rrc_status_t st);

/* Plain decimal. Returns 0 on success, -1 on a bad or too large value. */
int cli_parse_u64(const char *s, uint64_t *out);

/* A decimal number with an optional KB, MB, GB or TB suffix (steps of 1,024), as in rr.conf. */
int cli_parse_size(const char *s, uint64_t *out);

/* The largest unit that divides v exactly, so the text parses back to the same number. */
void cli_format_size(uint64_t v, char *out, size_t cap);

/* A decimal number with the unit ms, s, m, h or d. A bare 0 needs no unit. The result is in ms. */
int cli_parse_duration_ms(const char *s, uint64_t *out);

#endif
