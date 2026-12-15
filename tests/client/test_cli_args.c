/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cli_common.h"
#include "cli_profile.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define MAXARGS 12

static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
                                         {"name", required_argument, NULL, 'n'},
                                         CLI_COMMON_LONG_OPTIONS,
                                         {NULL, 0, NULL, 0}};

typedef struct {
	const char *args[MAXARGS]; /* after the tool name, NULL ends the list */
	int refused;               /* cli_getopt returns '?' for the last option */
	int codes[MAXARGS];        /* expected option codes, 0 ends the list */
	const char *values[MAXARGS];
	const char *rest[MAXARGS]; /* expected operands, NULL ends the list */
} cli_case_t;

/* The parse runs in a child so that the getopt state starts clean in every case. */
static int run_child(const cli_case_t *c)
{
	char *argv[MAXARGS + 2];
	char store[MAXARGS + 1][32];
	int argc = 0;

	snprintf(store[0], sizeof(store[0]), "tool");
	argv[argc++] = store[0];

	for (int i = 0; c->args[i] != NULL; i++) {
		snprintf(store[argc], sizeof(store[argc]), "%s", c->args[i]);
		argv[argc] = store[argc];
		argc++;
	}

	argv[argc] = NULL;

	int n = 0;
	int code;

	while ((code = cli_getopt(argc, argv, "n:", longopts)) != -1) {
		if (code == '?') {
			return c->refused && c->codes[n] == 0 ? 0 : 16;
		}

		if (c->codes[n] != code) {
			return 11;
		}

		if (c->values[n] != NULL && (optarg == NULL || strcmp(optarg, c->values[n]) != 0)) {
			return 12;
		}

		n++;
	}

	if (c->refused) {
		return 17;
	}

	if (c->codes[n] != 0) {
		return 13;
	}

	int r = 0;

	for (; optind + r < argc; r++) {
		if (c->rest[r] == NULL || strcmp(argv[optind + r], c->rest[r]) != 0) {
			return 14;
		}
	}

	return c->rest[r] == NULL ? 0 : 15;
}

static int run_case(const cli_case_t *c)
{
	pid_t pid = fork();
	int status = 0;

	if (pid == 0) {
		_exit(run_child(c));
	}

	CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status));

	if (WEXITSTATUS(status) != 0) {
		fprintf(stderr, "case failed with %d (first arg %s)\n", WEXITSTATUS(status),
		        c->args[0] != NULL ? c->args[0] : "-");
		return 1;
	}

	return 0;
}

static int test_cases(void)
{
	static const cli_case_t cases[] = {
	    /* The = form works. */
	    {.args = {"--host=a", "--name=b"}, .codes = {CLI_OPT_HOST, 'n'}, .values = {"a", "b"}},
	    /* An empty value after = is a value. */
	    {.args = {"--host="}, .codes = {CLI_OPT_HOST}, .values = {""}},
	    /* The space form works, also for an unambiguous prefix. */
	    {.args = {"--host", "a"}, .codes = {CLI_OPT_HOST}, .values = {"a"}},
	    {.args = {"--name", "b"}, .codes = {'n'}, .values = {"b"}},
	    {.args = {"--na", "b"}, .codes = {'n'}, .values = {"b"}},
	    {.args = {"--help", "--host", "a", "op"},
		 .codes = {'h', CLI_OPT_HOST},
		 .values = {NULL, "a"},
		 .rest = {"op"}},
	    /* A next-word value that starts with '-' is refused, long and short. */
	    {.args = {"--host", "--port=1"}, .refused = 1},
	    {.args = {"--host=a", "--name", "-x"}, .codes = {CLI_OPT_HOST}, .refused = 1},
	    {.args = {"-H", "-p"}, .refused = 1},
	    {.args = {"-n", "-5"}, .refused = 1},
	    /* A '-' value is fine with =, attached, or as "-" alone. */
	    {.args = {"--name=-5"}, .codes = {'n'}, .values = {"-5"}},
	    {.args = {"-n-5"}, .codes = {'n'}, .values = {"-5"}},
	    {.args = {"--name", "-"}, .codes = {'n'}, .values = {"-"}},
	    {.args = {"-n", "-"}, .codes = {'n'}, .values = {"-"}},
	    /* A short option takes its value after a space or attached. */
	    {.args = {"-H", "a"}, .codes = {CLI_OPT_HOST}, .values = {"a"}},
	    {.args = {"-Ha"}, .codes = {CLI_OPT_HOST}, .values = {"a"}},
	    {.args = {"-p", "9"}, .codes = {CLI_OPT_PORT}, .values = {"9"}},
	    {.args = {"-t5"}, .codes = {CLI_OPT_TIMEOUT}, .values = {"5"}},
	    {.args = {"-c", "c", "-k", "k", "-A", "a", "-s", "s"},
		 .codes = {CLI_OPT_CERT, CLI_OPT_KEY, CLI_OPT_CA, CLI_OPT_SERVER_ID},
		 .values = {"c", "k", "a", "s"}},
	    {.args = {"-n", "x"}, .codes = {'n'}, .values = {"x"}},
	    /* A flag works short and long. */
	    {.args = {"-v"}, .codes = {CLI_OPT_VERSION}},
	    {.args = {"--version"}, .codes = {CLI_OPT_VERSION}},
	    {.args = {"-h"}, .codes = {'h'}},
	    {.args = {"--help"}, .codes = {'h'}},
	    /* A -- ends option parsing: the rest are operands, even when they look like options. */
	    {.args = {"--host=a", "--", "--host", "b"},
		 .codes = {CLI_OPT_HOST},
		 .values = {"a"},
		 .rest = {"--host", "b"}},
	    {.args = {"op", "--host=a", "op2"},
		 .codes = {CLI_OPT_HOST},
		 .values = {"a"},
		 .rest = {"op", "op2"}},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		CHECK(run_case(&cases[i]) == 0);
	}

	return 0;
}

#define PROFILE_ROOT "testdata/cli_profile"

static char xdg[PATH_MAX];

static int make_dirs(const char *path)
{
	char buf[PATH_MAX];

	snprintf(buf, sizeof(buf), "%s", path);

	for (char *s = buf + 1; *s != '\0'; s++) {
		if (*s == '/') {
			*s = '\0';
			CHECK(mkdir(buf, 0700) == 0 || errno == EEXIST);
			*s = '/';
		}
	}

	CHECK(mkdir(buf, 0700) == 0 || errno == EEXIST);
	return 0;
}

static int write_profile(const char *root, const char *name, const char *text)
{
	char dir[PATH_MAX];
	char path[PATH_MAX];

	snprintf(dir, sizeof(dir), "%s/ratchet/profiles/%s", root, name);
	CHECK(make_dirs(dir) == 0);
	CHECK(snprintf(path, sizeof(path), "%s/profile.conf", dir) < (int) sizeof(path));

	FILE *f = fopen(path, "w");

	CHECK(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
	return 0;
}

/* Parse the arguments as a tool does, then resolve. Returns the resolve result, or 100 + n. */
static int parse_resolve(const char *const *args, cli_conn_opts_t *o)
{
	/* The parsed options point into these, so they outlive the call. */
	static char *argv[MAXARGS + 2];
	static char store[MAXARGS + 1][64];
	int argc = 0;
	int code;

	snprintf(store[0], sizeof(store[0]), "tool");
	argv[argc++] = store[0];

	for (int i = 0; args[i] != NULL; i++) {
		snprintf(store[argc], sizeof(store[argc]), "%s", args[i]);
		argv[argc] = store[argc];
		argc++;
	}

	argv[argc] = NULL;
	cli_conn_opts_init(o);
#if defined(__APPLE__) || defined(__FreeBSD__)
	optreset = 1;
#endif
	optind = 1;

	while ((code = cli_getopt(argc, argv, "n:", longopts)) != -1) {
		if (cli_conn_opts_take(o, code, optarg) < 0) {
			return 101;
		}
	}

	return cli_conn_opts_resolve("tool", o);
}

static int ends_with(const char *s, const char *tail)
{
	if (s == NULL) {
		return 0;
	}

	size_t n = strlen(s);
	size_t t = strlen(tail);

	return n >= t && strcmp(s + n - t, tail) == 0;
}

/* The profile "dev" sets every key; "default" sets a host and the three files. */
static int profile_child(int which)
{
	cli_conn_opts_t o;
	char want[PATH_MAX];

	setenv("XDG_CONFIG_HOME", xdg, 1);
	unsetenv("RR_PROFILE");

	switch (which) {
		case 0: {
			/* A named profile fills every option; relative paths start at its folder. */
			const char *args[] = {"--profile=dev", NULL};

			CHECK(parse_resolve(args, &o) == CLI_EXIT_OK);
			CHECK(snprintf(want, sizeof(want), "%s/ratchet/profiles/dev/me.crt", xdg) <
			      (int) sizeof(want));
			CHECK(strcmp(o.host, "dev.example") == 0 && o.port == 7444);
			CHECK(strcmp(o.cert, want) == 0 && strcmp(o.key, "/abs/me.key") == 0);
			CHECK(ends_with(o.ca, "/ratchet/profiles/dev/sub/ca.crt"));
			CHECK(strcmp(o.server_id, "spiffe://example.org/node/*") == 0);
			CHECK(o.timeout_ms == 7000);
			return 0;
		}
		case 1: {
			/* A flag beats the profile. */
			const char *args[] = {"--host=flag", "-p", "9", "--cert=c.crt", "--profile=dev", NULL};

			CHECK(parse_resolve(args, &o) == CLI_EXIT_OK);
			CHECK(strcmp(o.host, "flag") == 0 && o.port == 9 && strcmp(o.cert, "c.crt") == 0);
			CHECK(strcmp(o.key, "/abs/me.key") == 0 && o.timeout_ms == 7000);
			return 0;
		}
		case 2: {
			/* RR_PROFILE names a profile; --profile beats it. */
			const char *none[] = {NULL};
			const char *named[] = {"--profile=default", NULL};

			setenv("RR_PROFILE", "dev", 1);
			CHECK(parse_resolve(none, &o) == CLI_EXIT_OK && strcmp(o.host, "dev.example") == 0);
			CHECK(parse_resolve(named, &o) == CLI_EXIT_OK && strcmp(o.host, "def.example") == 0);
			return 0;
		}
		case 3: {
			/* With no name the profile "default" is read, unless a file option is given. */
			const char *none[] = {NULL};
			const char *host[] = {"--host=h", NULL};
			const char *cert[] = {"--cert=c.crt", NULL};

			CHECK(parse_resolve(none, &o) == CLI_EXIT_OK && strcmp(o.host, "def.example") == 0);
			CHECK(o.port == CLI_PORT_DEFAULT && o.timeout_ms == 0 && o.server_id == NULL);
			CHECK(parse_resolve(host, &o) == CLI_EXIT_OK && strcmp(o.host, "h") == 0);
			CHECK(ends_with(o.cert, "/profiles/default/d.crt"));
			CHECK(parse_resolve(cert, &o) == CLI_EXIT_OK && strcmp(o.host, "127.0.0.1") == 0);
			CHECK(o.key == NULL && o.ca == NULL);
			return 0;
		}
		case 4: {
			/* A named profile that does not exist is an error; a missing default is not. */
			const char *missing[] = {"--profile=nope", NULL};
			const char *none[] = {NULL};

			CHECK(parse_resolve(missing, &o) == CLI_EXIT_USAGE);
			setenv("RR_PROFILE", "nope", 1);
			CHECK(parse_resolve(none, &o) == CLI_EXIT_USAGE);
			unsetenv("RR_PROFILE");
			setenv("XDG_CONFIG_HOME", "/nonexistent-rr-test", 1);
			CHECK(parse_resolve(none, &o) == CLI_EXIT_OK && o.cert == NULL);
			return 0;
		}
		case 5: {
			/* A bad name is refused from the flag and from the environment. */
			const char *dots[] = {"--profile=..", NULL};
			const char *slash[] = {"--profile=a/b", NULL};
			const char *dash[] = {"--profile=-x", NULL};
			const char *none[] = {NULL};

			CHECK(parse_resolve(dots, &o) == 101 && parse_resolve(slash, &o) == 101);
			CHECK(parse_resolve(dash, &o) == 101);
			setenv("RR_PROFILE", "../dev", 1);
			CHECK(parse_resolve(none, &o) == CLI_EXIT_USAGE);
			return 0;
		}
		case 6: {
			/* XDG_CONFIG_HOME that is not absolute is ignored for HOME/.config. */
			const char *named[] = {"--profile=dev", NULL};
			char home[PATH_MAX];

			CHECK(snprintf(home, sizeof(home), "%s/home", xdg) < (int) sizeof(home));
			setenv("HOME", home, 1);
			setenv("XDG_CONFIG_HOME", "relative", 1);
			CHECK(parse_resolve(named, &o) == CLI_EXIT_OK && strcmp(o.host, "home.example") == 0);
			return 0;
		}
		case 7: {
			/* Resolve runs once: a later change of an option stays. */
			const char *named[] = {"--profile=dev", NULL};

			CHECK(parse_resolve(named, &o) == CLI_EXIT_OK);
			o.host = "later";
			CHECK(cli_conn_opts_resolve("tool", &o) == CLI_EXIT_OK && strcmp(o.host, "later") == 0);
			return 0;
		}
		default:
			return 1;
	}
}

/* Profile files that break a rule fail the resolve, the default one included. */
static int bad_profile_child(const char *text, int named)
{
	cli_conn_opts_t o;
	const char *args[] = {named ? "--profile=bad" : NULL, NULL};

	setenv("XDG_CONFIG_HOME", xdg, 1);
	unsetenv("RR_PROFILE");
	CHECK(write_profile(xdg, named ? "bad" : "default", text) == 0);
	return parse_resolve(args, &o) == CLI_EXIT_FAIL ? 0 : 1;
}

static int child_status(pid_t pid)
{
	int status = 0;

	CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
	return WEXITSTATUS(status);
}

static int test_profiles(void)
{
	static char long_host[300];
	static char long_line[CLI_PROFILE_LINE_BYTES + 16];
	static const char *const bad[] = {
	    "colour = red\n", "host = a\nhost = b\n",
	    "host =\n",       "[client]\nhost = a\n",
	    "host a\n",       "port = 0\n",
	    "port = 65536\n", "port = 12x\n",
	    "timeout = 0\n",  long_host,
	    long_line,
	};

	CHECK(getcwd(xdg, sizeof(xdg) - 64) != NULL);
	strcat(xdg, "/" PROFILE_ROOT);
	CHECK(write_profile(xdg, "dev",
	                    "# a comment\n\n  host = dev.example  \nport=7444\ncert = me.crt\n"
	                    "key = /abs/me.key\nca = sub/ca.crt\n"
	                    "server_id = spiffe://example.org/node/*\ntimeout = 7\n") == 0);
	CHECK(write_profile(xdg, "default",
	                    "host = def.example\ncert = d.crt\nkey = d.key\nca = ca.crt\n") == 0);

	char home_cfg[PATH_MAX];

	CHECK(snprintf(home_cfg, sizeof(home_cfg), "%s/home/.config", xdg) < (int) sizeof(home_cfg));
	CHECK(write_profile(home_cfg, "dev", "host = home.example\n") == 0);

	for (int which = 0; which < 8; which++) {
		pid_t pid = fork();

		if (pid == 0) {
			_exit(profile_child(which));
		}

		if (child_status(pid) != 0) {
			fprintf(stderr, "profile case %d failed\n", which);
			return 1;
		}
	}

	memcpy(long_host, "host = ", 7);
	memset(long_host + 7, 'h', RRC_NODE_HOST_MAX + 1u);
	long_host[7 + RRC_NODE_HOST_MAX + 1u] = '\n';
	/* A comment one byte too long, then a good line that must not be read as its own. */
	long_line[0] = '#';
	memset(long_line + 1, 'x', CLI_PROFILE_LINE_BYTES - 2u);
	memcpy(long_line + CLI_PROFILE_LINE_BYTES - 1u, "host=a\n", 8);

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		for (int named = 0; named < 2; named++) {
			pid_t pid = fork();

			if (pid == 0) {
				_exit(bad_profile_child(bad[i], named));
			}

			if (child_status(pid) != 0) {
				fprintf(stderr, "bad profile %zu (named %d) was taken\n", i, named);
				return 1;
			}
		}
	}

	return 0;
}

/* The table is a contract: scripts, probes and RatchetExtConfig.cmake read these numbers. */
_Static_assert(CLI_EXIT_OK == 0 && CLI_EXIT_FAIL == 1 && CLI_EXIT_USAGE == 2, "exit table");
_Static_assert(CLI_EXIT_NO_ANSWER == 3 && CLI_EXIT_NOT_FINISHED == 4 && CLI_EXIT_DRY_RUN == 5,
               "exit table");
_Static_assert(CLI_EXIT_DEGRADED == 6 && CLI_EXIT_UNHEALTHY == 7 && CLI_EXIT_SKIPPED == 10,
               "exit table");

static int test_exit_codes(void)
{
	CHECK(cli_status_exit(RRC_OK) == CLI_EXIT_OK);
	CHECK(cli_status_exit(RRC_ERR_IO) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_status_exit(RRC_ERR_TIMEOUT) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_status_exit(RRC_ERR_TLS) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_status_exit(RRC_ERR_REDIRECTS) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_status_exit(RRC_ERR_ARG) == CLI_EXIT_FAIL);
	CHECK(cli_status_exit(RRC_ERR_NOMEM) == CLI_EXIT_FAIL);
	CHECK(cli_status_exit(RRC_ERR_PROTOCOL) == CLI_EXIT_FAIL);
	CHECK(cli_status_exit(RRC_ERR_SERVER) == CLI_EXIT_FAIL);
	CHECK(cli_result_exit(RRC_ERR_SERVER, RRC_SRV_NO_LEADER) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_result_exit(RRC_ERR_SERVER, RRC_SRV_BUSY) == CLI_EXIT_NOT_TAKEN);
	CHECK(cli_result_exit(RRC_ERR_SERVER, RRC_SRV_STOPPING) == CLI_EXIT_NOT_TAKEN);
	CHECK(cli_result_exit(RRC_ERR_SERVER, RRC_SRV_NOT_ACCEPTING) == CLI_EXIT_FAIL);
	CHECK(cli_result_exit(RRC_ERR_SERVER, RRC_SRV_DENIED) == CLI_EXIT_FAIL);
	CHECK(cli_not_taken(RRC_ERR_SERVER, RRC_SRV_BUSY) &&
	      cli_not_taken(RRC_ERR_SERVER, RRC_SRV_STOPPING) &&
	      cli_not_taken(RRC_ERR_SERVER, RRC_SRV_NO_LEADER));
	CHECK(!cli_not_taken(RRC_ERR_TIMEOUT, RRC_SRV_NONE) &&
	      !cli_not_taken(RRC_ERR_IO, RRC_SRV_NONE) &&
	      !cli_not_taken(RRC_ERR_SERVER, RRC_SRV_DENIED) &&
	      !cli_not_taken(RRC_ERR_SERVER, RRC_SRV_NOT_ACCEPTING) &&
	      !cli_not_taken(RRC_ERR_REDIRECTS, RRC_SRV_NONE));
	CHECK(cli_result_exit(RRC_ERR_REDIRECTS, RRC_SRV_NONE) == CLI_EXIT_NO_ANSWER);
	CHECK(cli_result_exit(RRC_OK, RRC_SRV_NONE) == CLI_EXIT_OK);
	CHECK(cli_status_exit(RRC_ERR_IDENTITY) == CLI_EXIT_FAIL);
	CHECK(cli_status_exit(RRC_ERR_REJECTED) == CLI_EXIT_FAIL);
	CHECK(cli_status_exit(RRC_ERR_ENDED) == CLI_EXIT_FAIL);
	CHECK(cli_health_exit(RRC_HEALTH_OK) == CLI_EXIT_OK);
	CHECK(cli_health_exit(RRC_HEALTH_DEGRADED) == CLI_EXIT_DEGRADED);
	CHECK(cli_health_exit(RRC_HEALTH_UNKNOWN) == CLI_EXIT_DEGRADED);
	CHECK(cli_health_exit(RRC_HEALTH_UNHEALTHY) == CLI_EXIT_UNHEALTHY);
	return 0;
}

int main(void)
{
	if (test_cases() != 0 || test_profiles() != 0 || test_exit_codes() != 0) {
		return 1;
	}

	puts("cli_args: ok");
	return 0;
}
