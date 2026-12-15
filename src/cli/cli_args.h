/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CLI_ARGS_H
#define RR_CLI_ARGS_H

#include <getopt.h>

/* The option parser of every C tool, rrd included. It has no client library dependency. */

/* The exit codes of every tool, one meaning each. tools/cli_common.sh has the same table. */
#define CLI_EXIT_OK 0        /* done, or the state is ok */
#define CLI_EXIT_FAIL 1      /* refused, bad input or a local error: the same call fails again */
#define CLI_EXIT_USAGE 2     /* the command line is wrong */
#define CLI_EXIT_NO_ANSWER 3 /* no connection, no reply or no leader: a sent change may be done */
#define CLI_EXIT_NOT_FINISHED 4 /* committed and stays, but did not finish within the wait */
#define CLI_EXIT_DRY_RUN 5      /* nothing changed: run it again with --force */
#define CLI_EXIT_DEGRADED 6     /* works, but not fully: degraded, no report, over a budget */
#define CLI_EXIT_UNHEALTHY 7    /* unhealthy */
#define CLI_EXIT_NOT_TAKEN 8    /* not taken (busy, stopping) within -t: nothing changed */
#define CLI_EXIT_SKIPPED 10     /* nothing was looked at (ratchetize --register) */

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
