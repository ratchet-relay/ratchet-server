#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "rr_bench.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PROFILE "test_profile.ini"
#define WORK "test_profile.work"
#define FIXTURE "test_profile.fx"
#define RECORD "test_profile.json"
#define ERR "test_profile.err"

static bench_profile_t p;

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void rm_dir(const char *dir)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", dir);

	if (rr_dir_list(dir, rm_visit, base) == RR_OK) {
		rr_dir_remove(dir);
	}
}

static void clean(void)
{
	rm_dir(WORK);
	rr_file_unlink(RECORD);
}

static int write_profile(const char *text, size_t len)
{
	FILE *f = fopen(PROFILE, "wb");

	if (f == NULL) {
		return -1;
	}

	size_t n = fwrite(text, 1, len, f);

	return fclose(f) == 0 && n == len ? 0 : -1;
}

static rr_status_t load(const char *text, const char *command, bool budgets)
{
	if (write_profile(text, strlen(text)) != 0) {
		return RR_ERR_IO;
	}

	return bench_profile_load(PROFILE, command, budgets, &p);
}

static int record_has(const char *text)
{
	char buf[16384];
	FILE *f = fopen(RECORD, "r");
	size_t n = f == NULL ? 0 : fread(buf, 1, sizeof(buf) - 1u, f);

	if (f != NULL) {
		fclose(f);
	}

	buf[n] = '\0';
	return strstr(buf, text) != NULL;
}

static int test_good(void)
{
	CHECK(load("# a comment\n"
	           "; another\n"
	           "\n"
	           "[commit]\n"
	           "  message_size = 2KB  \r\n"
	           "count = 10\n"
	           "[budgets]\n"
	           "allocs_per_msg = 0.5\n",
	           "commit", true) == RR_OK);
	CHECK(p.count == 3);
	CHECK(strcmp(p.entries[0].text, "--message-size=2KB") == 0);
	CHECK(strcmp(p.entries[0].key, "message_size") == 0 && p.entries[0].line == 5);
	CHECK(strcmp(p.entries[0].arg, "2KB") == 0 && p.entries[0].name_len == 12);
	CHECK(strcmp(p.entries[1].text, "--count=10") == 0 && !p.entries[1].budget);
	CHECK(strcmp(p.entries[2].text, "--budget=allocs-per-msg=0.5") == 0 && p.entries[2].budget);
	CHECK(strcmp(p.entries[2].arg, "allocs-per-msg=0.5") == 0 && p.entries[2].name_len == 6);

	/* A key of the command and of [budgets] may share a name: they are other options. */
	CHECK(load("[budgets]\nsyncs_per_msg = 0\n[commit]\nsyncs_per_msg = 1\n", "commit", true) ==
	      RR_OK);
	return 0;
}

static int test_refused(void)
{
	CHECK(load("[commit]\ncount = 1\n[apply]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\n[other]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[make_fixture]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\n[budgets]\nallocs_per_msg = 0\n", "make_fixture", false) ==
	      RR_ERR_INVALID);
	CHECK(load("[make_fixture]\n[budgets]\n", "make_fixture", false) == RR_ERR_INVALID);
	CHECK(load("[make_fixture]\n", "make_fixture", false) == RR_OK);
	CHECK(load("count = 1\n[commit]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\ncount = 1\ncount = 2\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[budgets]\nsyncs_per_msg = 0\n[commit]\n[budgets]\n", "commit", true) ==
	      RR_ERR_INVALID);
	CHECK(load("[budgets]\nsyncs_per_msg = 0\nsyncs_per_msg = 1\n[commit]\n", "commit", true) ==
	      RR_ERR_INVALID);
	CHECK(load("[commit]\n[commit]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\ncount =\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\ncount = \n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\ncount=1\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\ncount\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\nmessage-size = 1KB\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit]\nCount = 1\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[commit\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("[budgets]\n", "commit", true) == RR_ERR_INVALID);
	CHECK(load("", "commit", true) == RR_ERR_INVALID);
	CHECK(write_profile("[commit]\ncount = 1\0\n", 20) == 0);
	CHECK(bench_profile_load(PROFILE, "commit", true, &p) == RR_ERR_INVALID);
	CHECK(bench_profile_load("test_profile.missing", "commit", true, &p) == RR_ERR_NOT_FOUND);
	return 0;
}

/* A line of exactly len bytes before its newline. */
static int test_line_limit(void)
{
	static char text[BENCH_PROFILE_MAX + 64];
	const char *head = "[commit]\ndir = ";

	for (size_t len = BENCH_PROFILE_LINE_MAX; len <= BENCH_PROFILE_LINE_MAX + 1u; len++) {
		size_t n = (size_t) snprintf(text, sizeof(text), "%s", head);

		memset(text + n, 'a', len - 6u);
		n += len - 6u;
		text[n++] = '\n';
		text[n] = '\0';
		CHECK(load(text, "commit", true) ==
		      (len <= BENCH_PROFILE_LINE_MAX ? RR_OK : RR_ERR_INVALID));
	}

	return 0;
}

/* A file of exactly size bytes: the section, then comment lines. */
static int test_file_limit(void)
{
	static char text[BENCH_PROFILE_MAX + 64];

	for (size_t size = BENCH_PROFILE_MAX; size <= BENCH_PROFILE_MAX + 1u; size++) {
		size_t n = (size_t) snprintf(text, sizeof(text), "[commit]\n");

		while (n < size) {
			size_t line = size - n > 200u ? 200u : size - n;

			memset(text + n, '#', line);
			n += line;
			text[n - 1] = '\n';
		}

		CHECK(write_profile(text, size) == 0);
		CHECK(bench_profile_load(PROFILE, "commit", true, &p) ==
		      (size <= BENCH_PROFILE_MAX ? RR_OK : RR_ERR_LIMIT));
	}

	return 0;
}

static int test_keys_limit(void)
{
	static char text[4096];
	size_t n = (size_t) snprintf(text, sizeof(text), "[commit]\n");

	for (unsigned i = 0; i < BENCH_PROFILE_KEYS_MAX; i++) {
		n += (size_t) snprintf(text + n, sizeof(text) - n, "k%u = 1\n", i);
	}

	CHECK(load(text, "commit", true) == RR_OK && p.count == BENCH_PROFILE_KEYS_MAX);
	snprintf(text + n, sizeof(text) - n, "k%u = 1\n", BENCH_PROFILE_KEYS_MAX);
	CHECK(load(text, "commit", true) == RR_ERR_INVALID);
	return 0;
}

static int commit_with(const char *text, char **argv, int argc)
{
	if (write_profile(text, strlen(text)) != 0) {
		return -1;
	}

	clean();
	optind = 1;
	return bench_commit(argc, argv);
}

/* Run commit with stderr in ERR. Returns 1 when the exit is usage and stderr holds want. */
static int commit_says(const char *text, char **argv, int argc, const char *want)
{
	char buf[1024];
	int saved = dup(fileno(stderr));

	fflush(stderr);

	if (saved < 0 || freopen(ERR, "w", stderr) == NULL) {
		return 0;
	}

	int code = commit_with(text, argv, argc);

	fflush(stderr);
	dup2(saved, fileno(stderr));
	close(saved);

	FILE *f = fopen(ERR, "r");
	size_t n = f == NULL ? 0 : fread(buf, 1, sizeof(buf) - 1u, f);

	if (f != NULL) {
		fclose(f);
	}

	buf[n] = '\0';
	rr_file_unlink(ERR);
	return code == CLI_EXIT_USAGE && strstr(buf, want) != NULL;
}

static int test_commit(void)
{
	const char *good = "[commit]\n"
	                   "dir = " WORK "\n"
	                   "count = 300\n"
	                   "fsync = off\n"
	                   "output = " RECORD "\n"
	                   "[budgets]\n"
	                   "syncs_per_msg = 0\n"
	                   "writes_per_msg = 0\n";
	char *plain[] = {"commit", "--profile=" PROFILE, NULL};

	/* commit of 300 messages with fsync off writes but makes no sync. */
	CHECK(commit_with(good, plain, 2) == BENCH_EXIT_BUDGET);
	CHECK(record_has("\"messages\": 300, \"transactions\": 3,"));
	CHECK(record_has("\"durable\": false"));
	CHECK(record_has("\"args\": \"--profile=" PROFILE " --dir=" WORK " --count=300 --fsync=off "
	                 "--output=" RECORD " --budget=syncs-per-msg=0 --budget=writes-per-msg=0\""));

	/* A flag wins over the profile, and a budget flag replaces the budget of the profile. */
	char *over[] = {"commit", "--count=100", "-P", PROFILE, "--budget=writes-per-msg=1", NULL};

	CHECK(commit_with(good, over, 5) == CLI_EXIT_OK);
	CHECK(record_has("\"messages\": 100, \"transactions\": 1,"));
	CHECK(record_has("{\"key\": \"writes-per-msg\", \"limit\": \"1\""));
	CHECK(record_has("{\"key\": \"syncs-per-msg\", \"limit\": \"0\""));

	char attached[] = "-P" PROFILE;
	char *twice[] = {"commit", attached, "--budget=writes-per-msg=1", "--budget=writes-per-msg=2",
	                 NULL};

	CHECK(commit_with(good, twice, 4) == CLI_EXIT_USAGE);

	char long_form[] = "--profile=" PROFILE;
	char *two_profiles[] = {"commit", "-P", PROFILE, long_form, NULL};

	CHECK(commit_with(good, two_profiles, 4) == CLI_EXIT_USAGE);

	CHECK(commit_says("[commit]\n\nmessage_size = 9MB\n", plain, 2,
	                  "rr_bench: bad value in " PROFILE " line 3 (message_size = 9MB)\n"));
	CHECK(commit_says("[commit]\nfoo = 1\n", plain, 2, "unknown key in " PROFILE " line 2"));
	CHECK(commit_says("[commit]\nprofile = x.ini\n", plain, 2, "key not allowed in a profile"));
	CHECK(commit_says("[commit]\nhelp = 1\n", plain, 2, "key not allowed in a profile"));
	CHECK(commit_says("[commit]\nversion = 1\n", plain, 2, "key not allowed in a profile"));
	CHECK(commit_says("[commit]\nfixture = x\n", plain, 2, "unknown key"));
	CHECK(commit_with("[commit]\n[budgets]\nelapsed_per_msg = 1\n", plain, 2) == CLI_EXIT_USAGE);
	CHECK(commit_with("[apply]\n", plain, 2) == CLI_EXIT_USAGE);

	char *missing[] = {"commit", "--profile=test_profile.missing", "--dir=" WORK, NULL};

	CHECK(commit_with(good, missing, 3) == CLI_EXIT_FAIL);
	clean();
	return 0;
}

static int test_apply(void)
{
	bench_fixture_t f;

	rm_dir(FIXTURE);
	bench_fixture_defaults(&f);
	f.dir = FIXTURE;
	f.data_bytes = 300u * 1000u;
	f.message_bytes = 1000u;
	f.partitions = 2;
	CHECK(bench_fixture_build(&f) == RR_OK);

	const char *good = "[apply]\n"
	                   "fixture = " FIXTURE "\n"
	                   "dir = " WORK "\n"
	                   "count = 200\n"
	                   "output = " RECORD "\n"
	                   "[budgets]\n"
	                   "syncs_per_msg = 1\n";
	char *argv[] = {"apply", "-P", PROFILE, NULL};

	CHECK(write_profile(good, strlen(good)) == 0);
	clean();
	optind = 1;
	CHECK(bench_apply(3, argv) == CLI_EXIT_OK);
	CHECK(record_has("\"command\": \"apply\""));
	CHECK(record_has("\"messages\": 200,"));
	CHECK(record_has("{\"key\": \"syncs-per-msg\", \"limit\": \"1\""));

	const char *wrong_key = "[apply]\nmessage_size = 1KB\n";

	CHECK(write_profile(wrong_key, strlen(wrong_key)) == 0);
	optind = 1;
	CHECK(bench_apply(3, argv) == CLI_EXIT_USAGE);
	CHECK(write_profile("[commit]\n", 9) == 0);
	optind = 1;
	CHECK(bench_apply(3, argv) == CLI_EXIT_USAGE);
	clean();
	rm_dir(FIXTURE);
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(test_good() == 0);
	CHECK(test_refused() == 0);
	CHECK(test_line_limit() == 0);
	CHECK(test_file_limit() == 0);
	CHECK(test_keys_limit() == 0);
	CHECK(test_commit() == 0);
	CHECK(test_apply() == 0);
	rr_file_unlink(PROFILE);
	return 0;
}
