/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_ARGS_H
#define RR_CLI_ARGS_H

#include <getopt.h>

/* The option parser of every C tool, rrd included. It has no client library dependency. */

#define CLI_EXIT_OK 0
#define CLI_EXIT_FAIL 1
#define CLI_EXIT_USAGE 2

/* Option codes above the range of a character. A tool must not use these for its own options. */
enum {
	CLI_OPT_HOST = 256,
	CLI_OPT_PORT,
	CLI_OPT_CERT,
	CLI_OPT_KEY,
	CLI_OPT_CA,
	CLI_OPT_SERVER_ID,
	CLI_OPT_TIMEOUT,
	CLI_OPT_VERSION,
	CLI_OPT_PROFILE,
	CLI_OPT_FIRST_FREE
};

/*
 * Short letters of the common options: -h help, -v version, -H host, -p port, -t timeout, -c cert,
 * -k key, -A ca, -s server-id. A tool must not reuse them for another meaning.
 */
#define CLI_COMMON_SHORT "hvH:p:t:c:k:A:s:"

/*
 * getopt_long with the common short letters (CLI_COMMON_SHORT) plus extra_short. A common short
 * letter returns the code of its long option (-H gives CLI_OPT_HOST, -v gives CLI_OPT_VERSION),
 * and -h returns 'h'. A value takes the = form, the next word or, for a short option, the rest of
 * the word. A value in the next word that starts with '-' (other than "-" alone) is refused with
 * an error that shows the = form, and '?' is returned. Everything else is as getopt_long.
 */
int cli_getopt(int argc, char *const *argv, const char *extra_short, const struct option *opts);

/* Print "<prog> <version>" to stdout. */
void cli_print_version(const char *prog);

#endif
