/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "rr_bench.h"
#include "testpki.h"
#include "testport.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define CERTS "test_connect.certs"
#define WORK "test_connect.work"
#define PROFILE "test_connect.ini"
#define RECORD "test_connect.json"
#define RECORD2 "test_connect2.json"
#define MERGED "test_connect_merged.json"
#define OTHER_CA CERTS "/other-ca.pem"

static uint16_t ports[BENCH_NODES_MIN];
static bench_cluster_t cluster;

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

/* The files that tools/bench_certs.sh makes, from one test CA, and a CA that signed nothing. */
static int make_certs(void)
{
	rrt_ca_t ca;
	rrt_ca_t other;
	char crt[128];
	char key[128];

	rm_dir(CERTS);
	CHECK(rr_dir_create_all(CERTS) == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr_bench test CA") == 0);
	CHECK(rrt_ca_write(&ca, CERTS "/nodes-ca.pem") == 0);
	CHECK(rrt_ca_write(&ca, CERTS "/clients-ca.pem") == 0);
	CHECK(rrt_issue(&ca, BENCH_ADMIN_ID, CERTS "/admin.crt", CERTS "/admin.key") == 0);

	for (uint32_t i = 0; i < BENCH_NODES_MIN; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
		snprintf(crt, sizeof(crt), CERTS "/node-%u.crt", (unsigned) ports[i]);
		snprintf(key, sizeof(key), CERTS "/node-%u.key", (unsigned) ports[i]);
		CHECK(rrt_issue_node(&ca, "127.0.0.1", ports[i], crt, key) == 0);
	}

	rrt_ca_free(&ca);
	CHECK(rrt_ca_create(&other, "rr_bench other CA") == 0);
	CHECK(rrt_ca_write(&other, OTHER_CA) == 0);
	rrt_ca_free(&other);
	return 0;
}

static int start_cluster(void)
{
	bench_replicate_t c;
	uint32_t topic_id = 0;

	rm_dir(WORK);
	bench_replicate_defaults(&c);
	c.dir = WORK;
	c.certs = CERTS;

	for (uint32_t i = 0; i <= c.followers; i++) {
		c.ports[i] = ports[i];
	}

	CHECK(bench_cluster_start(&cluster, &c, &topic_id) == RR_OK);
	return 0;
}

static void connect_defaults(bench_connect_t *c)
{
	bench_connect_defaults(c);
	c->conn.port = ports[0];
	c->conn.cert_file = CERTS "/admin.crt";
	c->conn.key_file = CERTS "/admin.key";
	c->conn.ca_file = CERTS "/nodes-ca.pem";
}

/* The nodes run on this thread, so it ticks them while the connect threads work. */
static rr_status_t run(const bench_connect_t *c, bench_report_t *r)
{
	bench_connect_run_t *cr = NULL;
	rr_status_t st = bench_connect_start(c, &cr);

	while (st == RR_OK && !bench_connect_poll(cr)) {
		st = bench_cluster_tick(&cluster);
	}

	rr_status_t fin = cr != NULL ? bench_connect_finish(cr, r) : RR_OK;

	return st != RR_OK ? st : fin;
}

/* The number after key in line. False when there is none or it does not fit in 64 bits. */
static bool field_u64(const char *line, const char *key, uint64_t *out)
{
	const char *at = strstr(line, key);

	if (at == NULL) {
		return false;
	}

	char *end = NULL;
	const char *digits = at + strlen(key);

	errno = 0;

	unsigned long long v = strtoull(digits, &end, 10);

	if (errno != 0 || end == digits || *digits < '0' || *digits > '9') {
		return false;
	}

	*out = (uint64_t) v;
	return true;
}

/* The counts and errors of the interval lines in f, added up. False for a line that does not parse.
 */
static bool interval_totals(FILE *f, uint64_t *count, uint64_t *errors, uint64_t *lines)
{
	char line[256];

	*count = 0;
	*errors = 0;
	*lines = 0;

	if (fseek(f, 0, SEEK_SET) != 0) {
		return false;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		uint64_t t_ms = 0;
		uint64_t n = 0;
		uint64_t e = 0;

		if (!field_u64(line, "{\"t_ms\": ", &t_ms) || !field_u64(line, ", \"count\": ", &n) ||
		    !field_u64(line, ", \"errors\": ", &e)) {
			return false;
		}

		*count += n;
		*errors += e;
		(*lines)++;
	}

	return true;
}

/* Every connect of 4 threads is counted once, and none failed. */
static int test_closed_loop(void)
{
	static bench_report_t r;
	bench_connect_t c;

	connect_defaults(&c);
	c.connections = 4;
	c.count = 20;
	CHECK(bench_connect_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.connections == 4 && r.conn.attempts == 20 && r.conn.errors == 0);
	CHECK(r.conn.held == 0);
	CHECK(r.messages == 20 && r.latency.count == 20 && r.latency.min > 0);
	CHECK(r.latency.overflow == 0 && r.elapsed_us >= r.latency.max);
	return 0;
}

/* 20 connects at 100 per second start over 190 ms, so the run takes at least that long. */
static int test_rate(void)
{
	static bench_report_t r;
	bench_connect_t c;

	connect_defaults(&c);
	c.connections = 2;
	c.count = 20;
	c.rate = 100;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.attempts == 20 && r.conn.errors == 0 && r.latency.count == 20);
	CHECK(r.elapsed_us >= 190000u);
	return 0;
}

/*
 * At a rate one thread cannot keep, every connect is planned within 40 us of the start, so the last
 * one's latency is about the whole run, not the time of one connect.
 */
static int test_late_start(void)
{
	static bench_report_t r;
	bench_connect_t c;

	connect_defaults(&c);
	c.count = 40;
	c.rate = BENCH_RATE_MAX;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.attempts == 40 && r.conn.errors == 0 && r.latency.count == 40);
	CHECK(r.latency.max + 10000u >= r.elapsed_us);
	return 0;
}

/* A CA that did not sign the node: every connect fails, is counted and gives no latency. */
static int test_errors(void)
{
	static bench_report_t r;
	bench_connect_t c;
	FILE *lines = tmpfile();
	uint64_t count = 0;
	uint64_t errors = 0;
	uint64_t n = 0;

	CHECK(lines != NULL);
	connect_defaults(&c);
	c.conn.ca_file = OTHER_CA;
	c.connections = 2;
	c.count = 6;
	c.interval_us = 100000u;
	c.interval_out = lines;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.attempts == 6 && r.conn.errors == 6);
	CHECK(r.messages == 0 && r.latency.count == 0);
	CHECK(interval_totals(lines, &count, &errors, &n));
	CHECK(count == 0 && errors == 6 && n >= 1);
	fclose(lines);
	return 0;
}

/* Each of 4 threads keeps one connection open until the duration ends. */
static int test_hold(void)
{
	static bench_report_t r;
	bench_connect_t c;

	connect_defaults(&c);
	c.connections = 4;
	c.count = 0;
	c.duration_us = 500000u;
	c.hold = true;
	CHECK(bench_connect_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.attempts == 4 && r.conn.errors == 0 && r.conn.held == 4);
	CHECK(r.latency.count == 4 && r.elapsed_us >= 500000u);
	return 0;
}

/* A run with a duration ends, and its interval lines add up to its connects. */
static int test_duration_lines(void)
{
	static bench_report_t r;
	bench_connect_t c;
	FILE *lines = tmpfile();
	uint64_t count = 0;
	uint64_t errors = 0;
	uint64_t n = 0;

	CHECK(lines != NULL);
	connect_defaults(&c);
	c.connections = 2;
	c.count = 0;
	c.duration_us = 400000u;
	c.interval_us = 100000u;
	c.interval_out = lines;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.conn.attempts > 0 && r.conn.errors == 0 && r.elapsed_us >= 400000u);
	CHECK(interval_totals(lines, &count, &errors, &n));
	CHECK(count == r.latency.count && errors == 0 && n >= 2);
	fclose(lines);
	return 0;
}

typedef struct cli_run {
	int argc;
	char **argv;
	int rc;
	_Atomic bool done;
} cli_run_t;

static void *cli_work(void *arg)
{
	cli_run_t *cr = arg;

	cr->rc = bench_connect(cr->argc, cr->argv);
	atomic_store(&cr->done, true);
	return NULL;
}

/* The command on a thread of its own, while this one ticks the nodes. */
static int cli(int argc, char **argv)
{
	cli_run_t cr = {.argc = argc, .argv = argv, .rc = -1};
	rr_thread_t t;

	atomic_store(&cr.done, false);

	if (rr_thread_create(&t, cli_work, &cr) != RR_OK) {
		return -1;
	}

	while (!atomic_load(&cr.done)) {
		if (bench_cluster_tick(&cluster) != RR_OK) {
			break;
		}
	}

	return rr_thread_join(&t, NULL) == RR_OK ? cr.rc : -1;
}

static int write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	CHECK(f != NULL);
	CHECK(fputs(text, f) >= 0);
	CHECK(fclose(f) == 0);
	return 0;
}

/* A [connect] profile through the command, the record, merge, and compare on timings only. */
static int test_command_and_record(void)
{
	static bench_record_t rec;
	char text[512];
	char port[32];

	snprintf(text, sizeof(text),
	         "[connect]\n"
	         "port = %u\n"
	         "cert = " CERTS "/admin.crt\n"
	         "key = " CERTS "/admin.key\n"
	         "ca = " CERTS "/nodes-ca.pem\n"
	         "connections = 2\n"
	         "count = 8\n",
	         (unsigned) ports[0]);
	CHECK(write_file(PROFILE, text) == 0);

	char *argv[] = {"connect", "-P", PROFILE, "-o", RECORD, NULL};
	char *argv2[] = {"connect", "-P", PROFILE, "-n", "4", "-o", RECORD2, NULL};

	CHECK(cli(5, argv) == CLI_EXIT_OK);
	CHECK(cli(7, argv2) == CLI_EXIT_OK);
	CHECK(bench_record_load(RECORD, &rec) == RR_OK);
	CHECK(strcmp(rec.command, "connect") == 0);
	CHECK(rec.report.conn.connections == 2 && rec.report.conn.attempts == 8);
	CHECK(rec.report.conn.errors == 0 && rec.report.latency.count == 8);
	CHECK(strstr(rec.args, "--connections=2") != NULL);

	char *merge[] = {"merge", "-o", MERGED, RECORD, RECORD2, NULL};

	CHECK(bench_merge(5, merge) == CLI_EXIT_OK);
	CHECK(bench_record_load(MERGED, &rec) == RR_OK);
	CHECK(rec.merged == 2 && rec.report.conn.connections == 4);
	CHECK(rec.report.conn.attempts == 12 && rec.report.latency.count == 12);

	/* librr_client counts its own allocations: the exact counts are refused, timings are not. */
	char *counts[] = {"compare", RECORD, RECORD2, NULL};
	char *one_count[] = {"compare", "--metric=elapsed,syncs", RECORD, RECORD2, NULL};
	char *timings[] = {"compare", "--metric=elapsed,p99", RECORD, RECORD2, NULL};

	CHECK(bench_compare(3, counts) == CLI_EXIT_FAIL);
	CHECK(bench_compare(4, one_count) == CLI_EXIT_FAIL);
	CHECK(bench_compare(4, timings) == CLI_EXIT_OK);

	/* A failed connect makes the command exit 1, after the record is written. */
	snprintf(port, sizeof(port), "--port=%u", (unsigned) ports[0]);

	char *bad_ca[] = {"connect", port,
	                  "-c",      CERTS "/admin.crt",
	                  "-k",      CERTS "/admin.key",
	                  "-A",      OTHER_CA,
	                  "-n",      "2",
	                  "-o",      RECORD,
	                  NULL};

	CHECK(cli(12, bad_ca) == CLI_EXIT_FAIL);
	CHECK(bench_record_load(RECORD, &rec) == RR_OK);
	CHECK(rec.report.conn.attempts == 2 && rec.report.conn.errors == 2);
	return 0;
}

/* A record whose connect counts do not add up is refused. */
static int test_loader(void)
{
	static bench_record_t rec;
	static char text[BENCH_RECORD_MAX];
	FILE *f = fopen(RECORD2, "r");

	CHECK(f != NULL);

	size_t len = fread(text, 1, sizeof(text) - 1u, f);

	fclose(f);
	text[len] = '\0';

	char *at = strstr(text, "\"errors\": 0");

	CHECK(at != NULL);
	at[10] = '9';
	CHECK(write_file(RECORD2, text) == 0);
	CHECK(bench_record_load(RECORD2, &rec) == RR_ERR_CORRUPT);
	return 0;
}

static int test_usage(void)
{
	char *zero[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--connections=0", NULL};
	char *many[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--connections=1025", NULL};
	char *rate0[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--rate=0", NULL};
	char *rate_big[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--rate=1000001", NULL};
	char *hold[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--hold=on", NULL};
	char *no_ca[] = {"connect", "-c", "a", "-k", "b", NULL};
	char *budget[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--budget=allocs-per-msg=0",
	                  NULL};
	char *long_run[] = {"connect", "-c", "a", "-k", "b", "-A", "c", "--duration=25h", NULL};
	char none[] = CERTS "/none.crt";
	char *missing[] = {"connect", "-c", none, "-k", "b", "-A", "c", NULL};

	CHECK(bench_connect(8, zero) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, many) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, rate0) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, rate_big) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, hold) == CLI_EXIT_USAGE);
	CHECK(bench_connect(5, no_ca) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, budget) == CLI_EXIT_USAGE);
	CHECK(bench_connect(8, long_run) == CLI_EXIT_USAGE);
	CHECK(bench_connect(7, missing) == CLI_EXIT_FAIL);
	return 0;
}

int main(void)
{
	int rc = 0;

	rr_log_set_level(RR_LOG_ERROR);

	if (make_certs() != 0) {
		return 1;
	}

	rc |= test_usage();

	if (start_cluster() != 0) {
		bench_cluster_stop(&cluster);
		return 1;
	}

	rc |= test_closed_loop();
	rc |= test_rate();
	rc |= test_late_start();
	rc |= test_errors();
	rc |= test_hold();
	rc |= test_duration_lines();
	rc |= test_command_and_record();
	rc |= rc == 0 ? test_loader() : 0;
	bench_cluster_stop(&cluster);

	if (rc == 0 && getenv("RR_TEST_KEEP") == NULL) {
		rm_dir(CERTS);
		rm_dir(WORK);
		remove(PROFILE);
		remove(RECORD);
		remove(RECORD2);
		remove(MERGED);
	}

	return rc;
}
