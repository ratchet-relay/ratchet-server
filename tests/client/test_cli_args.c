#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cli_common.h"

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
	int check;                 /* expected cli_args_check result */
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

	if (cli_args_check("tool", argc, argv, longopts) != c->check) {
		return 10;
	}

	if (c->check != CLI_EXIT_OK) {
		return 0;
	}

	int n = 0;
	int code;

	while ((code = cli_getopt(argc, argv, "n:", longopts)) != -1) {
		if (c->codes[n] != code) {
			return 11;
		}

		if (c->values[n] != NULL && (optarg == NULL || strcmp(optarg, c->values[n]) != 0)) {
			return 12;
		}

		n++;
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
	    /* The space form is refused, also for an unambiguous prefix. */
	    {.args = {"--host", "a"}, .check = CLI_EXIT_USAGE},
	    {.args = {"--name", "b"}, .check = CLI_EXIT_USAGE},
	    {.args = {"--na", "b"}, .check = CLI_EXIT_USAGE},
	    {.args = {"--help", "--host", "a"}, .check = CLI_EXIT_USAGE},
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

int main(void)
{
	if (test_cases() != 0) {
		return 1;
	}

	puts("cli_args: ok");
	return 0;
}
