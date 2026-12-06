/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_BENCH_TOOL_H
#define RR_BENCH_TOOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ratchet/config/config.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/status.h"
#include "ratchet/format/record.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/platform/sysinfo.h"

#define BENCH_FIXTURE_TOPIC "bench"
#define BENCH_FIXTURE_MANIFEST "fixture.ini"
#define BENCH_FIXTURE_VERSION 1u

/* More than one encoded message needs besides its value. */
#define BENCH_MESSAGE_OVERHEAD 128u

/* Message number i of a seed, from 0. The same seed and number always give the same bytes. */
void bench_data_id(uint64_t seed, uint64_t i, uint8_t id[RR_IDEM_KEY_BYTES]);
void bench_data_value(uint64_t seed, uint64_t i, uint8_t *out, size_t len);

/* dir/name in out. RR_ERR_INVALID when it does not fit. */
rr_status_t bench_join(char *out, size_t cap, const char *dir, const char *name);

/* Make the folder, or take it when it is empty. RR_ERR_EXISTS when it holds anything. */
rr_status_t bench_make_dir(const char *dir);

/* Messages per transaction: batch, or fewer so that one transaction stays below txn_max_bytes. */
uint32_t bench_txn_batch(uint32_t message_bytes, uint32_t batch, uint64_t txn_max_bytes);

/* Message i has topic sequence i + 1. */
typedef struct bench_fixture {
	const char *dir;
	uint64_t seed;
	uint64_t data_bytes; /* message values in all */
	uint64_t segment_bytes;
	uint32_t message_bytes;
	uint32_t partitions;
	uint32_t batch; /* messages per transaction. A transaction holds fewer when they are large */
	bool encryption;
} bench_fixture_t;

void bench_fixture_defaults(bench_fixture_t *f);

/* Prints the first bad value to stderr and returns RR_ERR_INVALID. */
rr_status_t bench_fixture_check(const bench_fixture_t *f);

/* The config of a server on the fixture. RR_ERR_INVALID when the path is too long. */
rr_status_t bench_fixture_config(const char *dir, bool encryption, rr_config_t *cfg);

uint64_t bench_fixture_messages(const bench_fixture_t *f);

/*
 * Build the fixture with a server in this process. RR_ERR_EXISTS when the folder is not empty. The
 * manifest is written last: a fixture without one is not complete. Prints the reason of a failure.
 */
rr_status_t bench_fixture_build(const bench_fixture_t *f);

/* What fixture.ini records. f.data_bytes is messages times the message size. */
typedef struct bench_manifest {
	bench_fixture_t f;
	uint32_t topic_id;
	uint64_t messages;
} bench_manifest_t;

/* Written through a temporary file and a rename, then the folder is synced. */
rr_status_t bench_manifest_write(const bench_manifest_t *m);

/*
 * Read the manifest of the fixture in dir. m->f.dir is dir. RR_ERR_NOT_FOUND when there is none,
 * RR_ERR_CORRUPT for an unknown key, a missing key, a bad value or another version. Prints why.
 */
rr_status_t bench_manifest_load(const char *dir, bench_manifest_t *m);

/* The counters at one moment. */
typedef struct bench_sample {
	uint64_t mono_us;
	uint64_t user_us;
	uint64_t sys_us;
	rr_mem_stats_t mem;
	rr_io_stats_t io;
} bench_sample_t;

rr_status_t bench_sample_take(bench_sample_t *s);

/* What a measured stage did, summed over every span from one sample to the next. */
typedef struct bench_report {
	uint64_t messages;
	uint64_t transactions;
	uint64_t elapsed_us;
	uint64_t user_us;
	uint64_t sys_us;
	uint64_t allocs;
	uint64_t alloc_bytes;
	rr_io_stats_t io;
} bench_report_t;

void bench_report_add(bench_report_t *r, const bench_sample_t *before, const bench_sample_t *after);

/* The totals and the amounts per message. Timings are marked as such: they vary between runs. */
void bench_report_print(FILE *out, const char *name, const bench_report_t *r);

typedef struct bench_commit {
	const char *dir; /* work folder: missing or empty */
	uint64_t count;  /* messages */
	uint64_t seed;
	uint32_t message_bytes;
	uint32_t batch;
	bool encryption;
	bool fsync;
} bench_commit_t;

void bench_commit_defaults(bench_commit_t *c);

/* Append the transactions to a new log in dir and sync after each one when c->fsync is set. */
rr_status_t bench_commit_run(const bench_commit_t *c, bench_report_t *r);

typedef struct bench_apply {
	const char *fixture;
	const char *dir; /* work folder: missing or empty */
	uint64_t count;  /* messages; 0 means all of the fixture */
} bench_apply_t;

/*
 * Apply the COMMIT entries of the fixture's log to new segments in dir, one per partition, then
 * sync them. Only the apply step and the final sync are measured, not the reads of the log.
 */
rr_status_t bench_apply_run(const bench_apply_t *a, bench_report_t *r);

/* a / b <= c / d, exactly, with no rounding. b and d are above 0. */
bool bench_frac_le(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* Digits with an optional point and at most decimals_max decimals, as num / scale. */
rr_status_t bench_decimal_parse(const char *s, unsigned decimals_max, uint64_t *num,
                                uint64_t *scale);

/* Exit code of a run that finished but passed a budget. */
#define BENCH_EXIT_BUDGET 4

#define BENCH_BUDGETS_MAX 16u

typedef enum bench_budget_key {
	BENCH_BUDGET_ALLOCS,
	BENCH_BUDGET_ALLOC_BYTES,
	BENCH_BUDGET_READS,
	BENCH_BUDGET_READ_BYTES,
	BENCH_BUDGET_WRITES,
	BENCH_BUDGET_WRITE_BYTES,
	BENCH_BUDGET_SYNCS,
	BENCH_BUDGET_KEY_COUNT
} bench_budget_key_t;

/* An upper bound on an exact count per message: count / messages <= num / scale. */
typedef struct bench_budget {
	bench_budget_key_t key;
	uint64_t num;
	uint64_t scale; /* a power of 10, from the decimal places of the limit */
	char text[32];  /* the limit as given */
} bench_budget_t;

/* "allocs-per-msg=0.5". At most 6 decimal places. RR_ERR_INVALID for anything else. */
rr_status_t bench_budget_parse(const char *arg, bench_budget_t *out);

const char *bench_budget_name(bench_budget_key_t key);

/* The exact count of the key in the report. */
uint64_t bench_budget_count(const bench_report_t *r, bench_budget_key_t key);

/* Exact, with no rounding. A run of 0 messages passes only with a count of 0. */
bool bench_budget_pass(const bench_budget_t *b, const bench_report_t *r);

/* One line per budget. Returns true when all pass. */
bool bench_budget_print(FILE *out, const bench_budget_t *b, size_t n, const bench_report_t *r);

#define BENCH_PROFILE_MAX (16u * 1024u)
#define BENCH_PROFILE_LINE_MAX 256u
#define BENCH_PROFILE_KEYS_MAX 32u

/* One key line of a profile as the option it stands for. */
typedef struct bench_profile_entry {
	const char *key;   /* as in the file: message_size */
	const char *value; /* as in the file */
	const char *arg;   /* the value of the option, inside text: for a budget, allocs-per-msg=0 */
	unsigned line;
	bool budget;                             /* from [budgets] */
	size_t name_len;                         /* of the option name in text, after "--" */
	char text[BENCH_PROFILE_LINE_MAX + 16u]; /* --message-size=1KB, --budget=allocs-per-msg=0 */
} bench_profile_entry_t;

typedef struct bench_profile {
	const char *path;
	size_t count;
	bench_profile_entry_t entries[BENCH_PROFILE_KEYS_MAX];
	char text[BENCH_PROFILE_MAX + 1u];
} bench_profile_t;

/*
 * Read a profile: exactly one [command] section and, when budgets is set, an optional [budgets].
 * Keys are lower case letters, digits and _, each at most once in its section; which keys a
 * command takes is checked by the caller. RR_ERR_INVALID for a broken rule, RR_ERR_LIMIT for a
 * file above BENCH_PROFILE_MAX. Prints why, with the file and the line, to stderr.
 */
rr_status_t bench_profile_load(const char *path, const char *command, bool budgets,
                               bench_profile_t *p);

/* What a run record holds besides the report. */
typedef struct bench_run {
	const char *command;
	int argc; /* the options of the command, without its name */
	char *const *argv;
	const bench_profile_t *profile; /* NULL without one. Its lines come before argv in the record */
	bool durable;                   /* false when the run skipped syncs */
	const bench_budget_t *budgets;
	size_t budget_count;
} bench_run_t;

#define BENCH_RECORD_FORMAT 1u
#define BENCH_RECORD_MAX (16u * 1024u)

/* Write the run record as one JSON object to path, replacing the file. */
rr_status_t bench_record_write(const char *path, const bench_run_t *run, const bench_report_t *r);

/* A run record as bench_record_load reads it. The budgets are checked but not kept. */
typedef struct bench_record {
	bench_report_t report;
	bool git_dirty;
	bool sanitizers;
	bool fsync_valid;
	bool durable;
	char tool[64];
	char git[64];
	char command[32];
	char platform[RR_SYSINFO_FIELD_BYTES];
	char release[RR_SYSINFO_FIELD_BYTES];
	char machine[RR_SYSINFO_FIELD_BYTES];
	char compiler[128];
	char build[64];
	char args[BENCH_RECORD_MAX / 2u];
} bench_record_t;

/*
 * Read a record that bench_record_write made, and nothing else: RR_ERR_CORRUPT for another format,
 * an unknown, missing or repeated key, an escape the writer does not make, or trailing bytes.
 * RR_ERR_LIMIT when the file is above BENCH_RECORD_MAX. Prints why to stderr.
 */
rr_status_t bench_record_load(const char *path, bench_record_t *out);

/* The budget keys first, in their order, then the timings. */
typedef enum bench_metric {
	BENCH_METRIC_ELAPSED = BENCH_BUDGET_KEY_COUNT,
	BENCH_METRIC_USER,
	BENCH_METRIC_SYS,
	BENCH_METRIC_COUNT
} bench_metric_t;

const char *bench_metric_name(int metric);

uint64_t bench_metric_value(const bench_report_t *r, int metric);

/* "allocs,elapsed" into sel. RR_ERR_INVALID for an unknown, empty or repeated name. */
rr_status_t bench_metric_parse(const char *list, bool sel[BENCH_METRIC_COUNT]);

/* A rise in percent, num / scale, with at most 2 decimals. */
typedef struct bench_threshold {
	uint64_t num;
	uint64_t scale;
	char text[32]; /* as given */
} bench_threshold_t;

rr_status_t bench_threshold_parse(const char *arg, bench_threshold_t *out);

/*
 * Whether new_v / new_n is above old_v / old_n by more than t, exactly. The counts of messages are
 * above 0. RR_ERR_LIMIT when the exact products do not fit in 64 bits.
 */
rr_status_t bench_compare_regressed(uint64_t old_v, uint64_t old_n, uint64_t new_v, uint64_t new_n,
                                    const bench_threshold_t *t, bool *out);

/*
 * RR_ERR_INVALID when the records cannot be compared: another platform, machine or command, or a
 * run of 0 messages. Prints the reason, and a warning for each other fact that differs, to err.
 */
rr_status_t bench_compare_check(const bench_record_t *old_r, const bench_record_t *new_r,
                                FILE *err);

/*
 * One line per selected metric: the values per message and the change. With t, *regressed is set
 * when a metric rose by more than t. RR_ERR_LIMIT as bench_compare_regressed.
 */
rr_status_t bench_compare_print(FILE *out, const bench_record_t *old_r, const bench_record_t *new_r,
                                const bool sel[BENCH_METRIC_COUNT], const bench_threshold_t *t,
                                bool *regressed);

/* argv[0] is the name of the subcommand. Each returns a CLI_EXIT_* code. */
int bench_make_fixture(int argc, char **argv);
int bench_commit(int argc, char **argv);
int bench_apply(int argc, char **argv);
int bench_compare(int argc, char **argv);

#endif
