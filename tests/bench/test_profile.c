/* SPDX-License-Identifier: AGPL-3.0-only */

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
#define OLD_RECORD "test_profile_old.json"
#define NEW_RECORD "test_profile_new.json"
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

typedef int (*command_fn)(int argc, char **argv);

/* Write the profile, clear the work folder and run the command. */
static int run_with(command_fn fn, const char *text, char **argv, int argc)
{
	if (write_profile(text, strlen(text)) != 0) {
		return -1;
	}

	clean();
	optind = 1;
	return fn(argc, argv);
}

static int commit_with(const char *text, char **argv, int argc)
{
	return run_with(bench_commit, text, argv, argc);
}

/* Run the command with stderr in ERR. Returns 1 when the exit is usage and stderr holds want. */
static int says(command_fn fn, const char *text, char **argv, int argc, const char *want)
{
	char buf[1024];
	int saved = dup(fileno(stderr));

	fflush(stderr);

	if (saved < 0 || freopen(ERR, "w", stderr) == NULL) {
		return 0;
	}

	int code = run_with(fn, text, argv, argc);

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
	CHECK(commit_with(good, plain, 2) == CLI_EXIT_DEGRADED);
	CHECK(record_has("\"messages\": 300, \"transactions\": 3,"));
	CHECK(record_has("\"durable\": false"));
	CHECK(record_has("\"args\": \"--dir=" WORK " --count=300 --fsync=off --output=" RECORD
	                 " --budget=syncs-per-msg=0 --budget=writes-per-msg=0 --profile=" PROFILE
	                 "\""));

	/* A flag wins over the profile, and a budget flag replaces the budget of the profile. */
	char *over[] = {"commit", "--count=100", "-P", PROFILE, "--budget=writes-per-msg=1", NULL};

	CHECK(commit_with(good, over, 5) == CLI_EXIT_OK);
	CHECK(record_has("\"messages\": 100, \"transactions\": 1,"));
	CHECK(record_has("{\"key\": \"writes-per-msg\", \"limit\": \"1\""));
	CHECK(record_has("{\"key\": \"syncs-per-msg\", \"limit\": \"0\""));
	CHECK(record_has("--budget=writes-per-msg=0 --count=100 -P " PROFILE
	                 " --budget=writes-per-msg=1\""));

	char attached[] = "-P" PROFILE;
	char *twice[] = {"commit", attached, "--budget=writes-per-msg=1", "--budget=writes-per-msg=2",
	                 NULL};

	CHECK(commit_with(good, twice, 4) == CLI_EXIT_USAGE);

	char long_form[] = "--profile=" PROFILE;
	char *two_profiles[] = {"commit", "-P", PROFILE, long_form, NULL};

	CHECK(commit_with(good, two_profiles, 4) == CLI_EXIT_USAGE);

	CHECK(says(bench_commit, "[commit]\n\nmessage_size = 9MB\n", plain, 2,
	           "rr_bench: bad value in " PROFILE " line 3 (message_size = 9MB)\n"));
	CHECK(says(bench_commit, "[commit]\nfoo = 1\n", plain, 2, "unknown key in " PROFILE " line 2"));
	CHECK(says(bench_commit, "[commit]\nprofile = x.ini\n", plain, 2,
	           "key not allowed in a profile"));
	CHECK(says(bench_commit, "[commit]\nhelp = 1\n", plain, 2, "key not allowed in a profile"));
	CHECK(says(bench_commit, "[commit]\nversion = 1\n", plain, 2, "key not allowed in a profile"));
	CHECK(says(bench_commit, "[commit]\nfixture = x\n", plain, 2, "unknown key"));
	CHECK(commit_with("[commit]\n[budgets]\nelapsed_per_msg = 1\n", plain, 2) == CLI_EXIT_USAGE);
	CHECK(commit_with("[apply]\n", plain, 2) == CLI_EXIT_USAGE);

	char *missing[] = {"commit", "--profile=test_profile.missing", "--dir=" WORK, NULL};

	CHECK(commit_with(good, missing, 3) == CLI_EXIT_FAIL);

	/* An interval from 100 ms to 1 h, as a duration of rr.conf. */
	const char *iv = "[commit]\ndir = " WORK "\ncount = 100\nfsync = off\ninterval = 100ms\n";
	char *iv_over[] = {"commit", "-P", PROFILE, "--interval=1h", NULL};

	CHECK(commit_with(iv, plain, 2) == CLI_EXIT_OK);
	CHECK(commit_with(iv, iv_over, 4) == CLI_EXIT_OK);
	CHECK(says(bench_commit, "[commit]\ninterval = 99ms\n", plain, 2,
	           "bad value in " PROFILE " line 2 (interval = 99ms)"));
	CHECK(says(bench_commit, "[commit]\ninterval = 61m\n", plain, 2, "bad value"));
	CHECK(says(bench_commit, "[commit]\ninterval = 100\n", plain, 2, "bad value"));

	char *iv_bad[] = {"commit", "-P", PROFILE, "--interval=0", NULL};

	CHECK(says(bench_commit, iv, iv_bad, 4, "bad value (--interval = 0)"));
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

	const char *writers = "[apply]\n"
	                      "fixture = " FIXTURE "\n"
	                      "dir = " WORK "\n"
	                      "writers = 3\n";

	CHECK(write_profile(writers, strlen(writers)) == 0);
	clean();
	optind = 1;
	CHECK(bench_apply(3, argv) == CLI_EXIT_OK);

	const char *too_many = "[apply]\nfixture = " FIXTURE "\ndir = " WORK "\nwriters = 65\n";

	CHECK(write_profile(too_many, strlen(too_many)) == 0);
	clean();
	optind = 1;
	CHECK(bench_apply(3, argv) == CLI_EXIT_USAGE);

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

static int fixture_field(const char *dir, bench_manifest_t *m)
{
	return bench_manifest_load(dir, m) == RR_OK ? 0 : -1;
}

static int test_make_fixture(void)
{
	const char *good = "[make_fixture]\n"
	                   "dir = " FIXTURE "\n"
	                   "data_size = 100KB\n"
	                   "message_size = 1000\n"
	                   "partitions = 3\n"
	                   "seed = 7\n"
	                   "batch = 50\n"
	                   "encryption = off\n";
	char *plain[] = {"make-fixture", "-P", PROFILE, NULL};
	bench_manifest_t m;

	rm_dir(FIXTURE);
	CHECK(run_with(bench_make_fixture, good, plain, 3) == CLI_EXIT_OK);
	CHECK(fixture_field(FIXTURE, &m) == 0);
	CHECK(m.f.partitions == 3 && m.f.seed == 7 && m.f.batch == 50 && !m.f.encryption);
	CHECK(m.f.message_bytes == 1000 && m.messages == 102);

	/* A flag wins over the profile. */
	char *over[] = {"make-fixture", "--partitions=2", "--profile=" PROFILE, NULL};

	rm_dir(FIXTURE);
	CHECK(run_with(bench_make_fixture, good, over, 3) == CLI_EXIT_OK);
	CHECK(fixture_field(FIXTURE, &m) == 0 && m.f.partitions == 2 && m.f.seed == 7);
	rm_dir(FIXTURE);

	CHECK(says(bench_make_fixture, "[make_fixture]\n[budgets]\nallocs_per_msg = 0\n", plain, 3,
	           "section not allowed for this command in " PROFILE " line 2 (budgets)"));
	CHECK(says(bench_make_fixture, "[make_fixture]\npartitions = x\n", plain, 3,
	           "bad value in " PROFILE " line 2 (partitions = x)"));
	CHECK(says(bench_make_fixture, "[make_fixture]\noutput = x.json\n", plain, 3,
	           "unknown key in " PROFILE " line 2 (output = x.json)"));
	CHECK(says(bench_make_fixture, "[commit]\n", plain, 3, "section of another command"));
	CHECK(run_with(bench_make_fixture, "[make_fixture]\ndir = " FIXTURE "\npartitions = 0\n", plain,
	               3) == CLI_EXIT_USAGE);
	rm_dir(FIXTURE);
	return 0;
}

/* Two commit records: the second writes twice the bytes per message. */
static int make_records(void)
{
	char *old_run[] = {"commit",      "--dir=" WORK,          "--count=100",
	                   "--fsync=off", "--output=" OLD_RECORD, NULL};
	char *new_run[] = {"commit",      "--dir=" WORK,        "--count=100",
	                   "--fsync=off", "--message-size=2KB", "--output=" NEW_RECORD,
	                   NULL};

	CHECK(commit_with("[commit]\n", old_run, 5) == CLI_EXIT_OK);
	CHECK(commit_with("[commit]\n", new_run, 6) == CLI_EXIT_OK);
	clean();
	return 0;
}

static int test_compare(void)
{
	char *plain[] = {"compare", "-P", PROFILE, OLD_RECORD, NEW_RECORD, NULL};
	const char *rise = "[compare]\nmetric = write-bytes\nthreshold = 0\n";

	CHECK(make_records() == 0);
	CHECK(run_with(bench_compare, rise, plain, 5) == CLI_EXIT_DEGRADED);

	/* Flags win over the profile: a wider threshold, or another metric. */
	char *wide[] = {"compare", "--threshold=500", "-P", PROFILE, OLD_RECORD, NEW_RECORD, NULL};
	char *syncs[] = {"compare", "-P", PROFILE, "--metric=syncs", OLD_RECORD, NEW_RECORD, NULL};

	CHECK(run_with(bench_compare, rise, wide, 6) == CLI_EXIT_OK);
	CHECK(run_with(bench_compare, rise, syncs, 6) == CLI_EXIT_OK);

	CHECK(says(bench_compare, "[compare]\nmetric = nosuch\n", plain, 5,
	           "bad value in " PROFILE " line 2 (metric = nosuch)"));
	CHECK(says(bench_compare, "[compare]\n[budgets]\nsyncs_per_msg = 0\n", plain, 5,
	           "section not allowed for this command"));
	CHECK(says(bench_compare, "[compare]\noutput = x\n", plain, 5, "unknown key"));
	CHECK(says(bench_compare, "[apply]\n", plain, 5, "section of another command"));
	CHECK(says(bench_compare, "[replicate]\n", plain, 5, "section of another command"));

	char *missing[] = {"compare", "-P", PROFILE, OLD_RECORD, NULL};

	CHECK(run_with(bench_compare, rise, missing, 4) == CLI_EXIT_USAGE);
	rr_file_unlink(OLD_RECORD);
	rr_file_unlink(NEW_RECORD);
	return 0;
}

static int test_merge(void)
{
	char *plain[] = {"merge", "-P", PROFILE, OLD_RECORD, NEW_RECORD, NULL};
	char *over[] = {"merge", "-P", PROFILE, "-o", RECORD, OLD_RECORD, NEW_RECORD, NULL};
	bench_record_t *rec = rr_alloc(RR_MEM_MISC, sizeof(*rec));

	CHECK(rec != NULL);
	CHECK(make_records() == 0);
	CHECK(run_with(bench_merge, "[merge]\noutput = " ERR "\n", plain, 5) == CLI_EXIT_OK);
	CHECK(bench_record_load(ERR, rec) == RR_OK && rec->merged == 2);
	CHECK(rec->report.messages == 200);
	rr_file_unlink(ERR);
	CHECK(run_with(bench_merge, "[merge]\noutput = " ERR "\n", over, 7) == CLI_EXIT_OK);
	CHECK(bench_record_load(RECORD, rec) == RR_OK && rec->merged == 2);
	CHECK(bench_record_load(ERR, rec) == RR_ERR_NOT_FOUND);
	CHECK(says(bench_merge, "[merge]\nmetric = allocs\n", plain, 5, "unknown key"));
	CHECK(says(bench_merge, "[merge]\n[budgets]\nsyncs_per_msg = 0\n", plain, 5,
	           "section not allowed for this command"));
	CHECK(says(bench_merge, "[compare]\n", plain, 5, "section of another command"));
	rr_free(rec);
	rr_file_unlink(RECORD);
	rr_file_unlink(OLD_RECORD);
	rr_file_unlink(NEW_RECORD);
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
	CHECK(test_make_fixture() == 0);
	CHECK(test_compare() == 0);
	CHECK(test_merge() == 0);
	rr_file_unlink(PROFILE);
	return 0;
}
