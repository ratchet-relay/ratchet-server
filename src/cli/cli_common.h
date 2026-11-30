#ifndef RR_CLI_COMMON_H
#define RR_CLI_COMMON_H

#include <getopt.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"

#define CLI_EXIT_OK 0
#define CLI_EXIT_FAIL 1
#define CLI_EXIT_USAGE 2

#define CLI_PORT_DEFAULT 7443u

/* Option codes above the range of a character. A tool must not use these for its own options. */
enum {
	CLI_OPT_HOST = 256,
	CLI_OPT_PORT,
	CLI_OPT_CERT,
	CLI_OPT_KEY,
	CLI_OPT_CA,
	CLI_OPT_SERVER_ID,
	CLI_OPT_TIMEOUT,
	CLI_OPT_FIRST_FREE
};

/* The connection options as long options. Put this in the long option table of a tool. */
#define CLI_COMMON_LONG_OPTIONS                                                                    \
	{"host", required_argument, NULL, CLI_OPT_HOST},                                               \
	    {"port", required_argument, NULL, CLI_OPT_PORT},                                           \
	    {"cert", required_argument, NULL, CLI_OPT_CERT},                                           \
	    {"key", required_argument, NULL, CLI_OPT_KEY},                                             \
	    {"ca", required_argument, NULL, CLI_OPT_CA},                                               \
	    {"server-id", required_argument, NULL, CLI_OPT_SERVER_ID},                                 \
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
	uint32_t timeout_ms;
} cli_conn_opts_t;

void cli_conn_opts_init(cli_conn_opts_t *o);

/* Handle a CLI_OPT_* code. Returns 1 when taken, 0 when it is not a common one, -1 on a bad value.
 */
int cli_conn_opts_take(cli_conn_opts_t *o, int code, const char *arg);

/* The long name of the option with this code, for an error message. */
const char *cli_option_name(const struct option *opts, int code);

/* The help text of the common options, for the usage message of a tool. */
void cli_conn_opts_usage(void);

/* Connect. Prints the reason to stderr on failure. Returns a CLI_EXIT_* code. */
int cli_connect(const char *prog, const cli_conn_opts_t *o, rrc_conn_t **out);

/* Print the failure of a request to stderr and return CLI_EXIT_FAIL. */
int cli_report(const char *prog, const rrc_conn_t *c, rrc_status_t st);

/* Plain decimal. Returns 0 on success, -1 on a bad or too large value. */
int cli_parse_u64(const char *s, uint64_t *out);

/* A decimal number with an optional KB, MB, GB or TB suffix (steps of 1,024), as in rr.conf. */
int cli_parse_size(const char *s, uint64_t *out);

/* A decimal number with the unit ms, s, m, h or d. A bare 0 needs no unit. The result is in ms. */
int cli_parse_duration_ms(const char *s, uint64_t *out);

#endif
