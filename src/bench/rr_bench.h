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

/* What a run record holds besides the report. */
typedef struct bench_run {
	const char *command;
	int argc; /* the options of the command, without its name */
	char *const *argv;
	bool durable; /* false when the run skipped syncs */
	const bench_budget_t *budgets;
	size_t budget_count;
} bench_run_t;

/* Write the run record as one JSON object to path, replacing the file. */
rr_status_t bench_record_write(const char *path, const bench_run_t *run, const bench_report_t *r);

/* argv[0] is the name of the subcommand. Each returns a CLI_EXIT_* code. */
int bench_make_fixture(int argc, char **argv);
int bench_commit(int argc, char **argv);
int bench_apply(int argc, char **argv);

#endif
