/* SPDX-License-Identifier: AGPL-3.0-only */

/*
 * A stand-in for rrd that rr_ctl tests run. It reads FAKE_RRD_DIR (where its files go) and
 * FAKE_RRD_MODE: normal, crash (exit 1 before the pid file), stuck (ignores SIGTERM) or badconfig
 * (--check fails).
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_hup;

static void on_term(int sig)
{
	(void) sig;
	g_stop = 1;
}

static void on_hup(int sig)
{
	(void) sig;
	g_hup = 1;
}

static void path_of(char *out, size_t cap, const char *name)
{
	const char *dir = getenv("FAKE_RRD_DIR");

	snprintf(out, cap, "%s/%s", dir != NULL ? dir : ".", name);
}

static void append(const char *name, const char *text)
{
	char path[512];
	FILE *f;

	path_of(path, sizeof(path), name);
	f = fopen(path, "a");

	if (f != NULL) {
		fputs(text, f);
		fclose(f);
	}
}

int main(int argc, char **argv)
{
	const char *mode = getenv("FAKE_RRD_MODE") != NULL ? getenv("FAKE_RRD_MODE") : "normal";
	char path[512];

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--print-pid-file") == 0) {
			path_of(path, sizeof(path), "rrd.pid");
			puts(path);
			return 0;
		}

		if (strcmp(argv[i], "--print-log-file") == 0) {
			path_of(path, sizeof(path), "rrd.log");
			puts(path);
			return 0;
		}

		if (strcmp(argv[i], "--check") == 0) {
			if (strcmp(mode, "badconfig") == 0) {
				fputs("rrd: config error: fake bad config\n", stderr);
				return 1;
			}

			puts("rrd: config ok");
			return 0;
		}
	}

	if (strcmp(mode, "badconfig") == 0) {
		fputs("rrd: config error: fake bad config\n", stderr);
		return 1;
	}

	append("rrd.log", "fake rrd starting\n");

	if (strcmp(mode, "crash") == 0) {
		fputs("boom: fake start-up fault\n", stderr);
		append("rrd.log", "fake rrd failed\n");
		return 1;
	}

	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = strcmp(mode, "stuck") == 0 ? SIG_IGN : on_term;
	sigaction(SIGTERM, &sa, NULL);
	sa.sa_handler = on_hup;
	sigaction(SIGHUP, &sa, NULL);

	path_of(path, sizeof(path), "rrd.pid");

	FILE *f = fopen(path, "w");

	if (f == NULL) {
		return 1;
	}

	fprintf(f, "%d\n", (int) getpid());
	fclose(f);

	while (!g_stop) {
		if (g_hup) {
			g_hup = 0;
			append("events", "hup\n");
		}

		struct timespec pause = {0, 20000000L};

		nanosleep(&pause, NULL);
	}

	unlink(path);
	return 0;
}
