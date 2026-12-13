/* SPDX-License-Identifier: AGPL-3.0-only */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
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

#define CERTS "test_replicate.certs"
#define WORK "test_replicate.work"
#define WORK_CLI "test_replicate.cli"
#define PROFILE "test_replicate.ini"
#define RECORD "test_replicate.json"
#define MESSAGES 100u
#define MESSAGE_BYTES 1024u

static uint16_t ports[BENCH_NODES_MAX];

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

/* The files that tools/bench_certs.sh makes, from one test CA. */
static int make_certs(void)
{
	rrt_ca_t ca;
	char crt[128];
	char key[128];

	rm_dir(CERTS);
	CHECK(rr_dir_create_all(CERTS) == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr_bench test CA") == 0);
	CHECK(rrt_ca_write(&ca, CERTS "/nodes-ca.pem") == 0);
	CHECK(rrt_ca_write(&ca, CERTS "/clients-ca.pem") == 0);
	CHECK(rrt_issue(&ca, BENCH_ADMIN_ID, CERTS "/admin.crt", CERTS "/admin.key") == 0);

	for (uint32_t i = 0; i < BENCH_NODES_MAX; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
		snprintf(crt, sizeof(crt), CERTS "/node-%u.crt", (unsigned) ports[i]);
		snprintf(key, sizeof(key), CERTS "/node-%u.key", (unsigned) ports[i]);
		CHECK(rrt_issue_node(&ca, "127.0.0.1", ports[i], crt, key) == 0);
	}

	rrt_ca_free(&ca);
	return 0;
}

/* Three nodes, 100 messages of 1 KB: every node applied the last one and the counts add up. */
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

/* The counts of the interval lines in f, added up, or UINT64_MAX for a line that does not parse. */
static uint64_t interval_total(FILE *f)
{
	char line[256];
	uint64_t total = 0;

	if (fseek(f, 0, SEEK_SET) != 0) {
		return UINT64_MAX;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		uint64_t t_ms = 0;
		uint64_t count = 0;

		if (!field_u64(line, "{\"t_ms\": ", &t_ms) || !field_u64(line, ", \"count\": ", &count) ||
		    strstr(line, ", \"errors\": 0, ") == NULL) {
			return UINT64_MAX;
		}

		total += count;
	}

	return total;
}

static int test_run(void)
{
	static bench_report_t r;
	bench_replicate_t c;
	bench_replicate_end_t end;
	FILE *lines = tmpfile();

	CHECK(lines != NULL);

	rm_dir(WORK);
	bench_replicate_defaults(&c);
	c.dir = WORK;
	c.certs = CERTS;
	c.count = MESSAGES;
	c.message_bytes = MESSAGE_BYTES;
	c.inflight = 4;
	c.interval_us = 1;
	c.interval_out = lines;

	for (uint32_t i = 0; i <= c.followers; i++) {
		c.ports[i] = ports[i];
	}

	CHECK(bench_replicate_check(&c) == RR_OK);
	CHECK(bench_replicate_run(&c, &r, &end) == RR_OK);
	CHECK(end.voters == 3 && end.learners == 0);
	CHECK(end.last_index > 0 && end.applied_min == end.last_index);
	CHECK(r.messages == MESSAGES && r.transactions == MESSAGES);
	CHECK(r.repl.commits == MESSAGES);
	CHECK(r.repl.commit_max_us > 0 && r.repl.commit_total_us >= r.repl.commit_max_us);
	CHECK(r.repl.frames > 0);
	CHECK(r.latency.count == MESSAGES && r.latency.max == r.repl.commit_max_us);
	CHECK(r.latency.sum == r.repl.commit_total_us && r.latency.overflow == 0);
	CHECK(interval_total(lines) == MESSAGES);
	fclose(lines);

	/* Each follower got every value at least once. */
	CHECK(r.repl.frame_bytes >= (uint64_t) MESSAGES * MESSAGE_BYTES * c.followers);
	CHECK(r.repl.fragments == 0);
	CHECK(r.repl.queue_peak >= MESSAGE_BYTES);
	CHECK(r.repl.threads_max > 1);
	CHECK(r.repl.bench_cpu_us > 0 && r.repl.bench_cpu_us <= r.user_us + r.sys_us + 10000u);

	/* The folder is used: a second run into it is refused. */
	CHECK(bench_replicate_run(&c, &r, &end) == RR_ERR_EXISTS);
	return 0;
}

static int write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	CHECK(f != NULL);
	CHECK(fputs(text, f) >= 0);
	CHECK(fclose(f) == 0);
	return 0;
}

/* Four nodes from a [replicate] profile, through the command: 3 voters and a learner. */
static int test_profile_and_record(void)
{
	static bench_record_t rec;
	char text[512];
	char ports_arg[64];

	snprintf(ports_arg, sizeof(ports_arg), "%u,%u,%u,%u", (unsigned) ports[0], (unsigned) ports[1],
	         (unsigned) ports[2], (unsigned) ports[3]);
	snprintf(text, sizeof(text),
	         "[replicate]\n"
	         "dir = " WORK_CLI "\n"
	         "certs = " CERTS "\n"
	         "ports = %s\n"
	         "followers = 3\n"
	         "count = 20\n"
	         "message_size = 2KB\n"
	         "batch = 2\n"
	         "interval = 100ms\n",
	         ports_arg);
	rm_dir(WORK_CLI);
	CHECK(write_file(PROFILE, text) == 0);

	char *argv[] = {"replicate", "-P", PROFILE, "-o", RECORD, NULL};

	CHECK(bench_replicate(5, argv) == CLI_EXIT_OK);
	CHECK(bench_record_load(RECORD, &rec) == RR_OK);
	CHECK(strcmp(rec.command, "replicate") == 0);
	CHECK(rec.report.messages == 20 && rec.report.transactions == 10);
	CHECK(rec.report.repl.commits == 10 && rec.report.repl.frames > 0);
	CHECK(rec.report.latency.count == 10 &&
	      rec.report.latency.max == rec.report.repl.commit_max_us);
	CHECK(rec.report.repl.frame_bytes >= 20u * 2048u * 3u);
	CHECK(rec.report.repl.threads_max > 1);
	CHECK(strstr(rec.args, "--followers=3") != NULL);
	return 0;
}

static int test_usage(void)
{
	char ports_arg[64];
	char three[64];

	snprintf(ports_arg, sizeof(ports_arg), "--ports=%u,%u", (unsigned) ports[0],
	         (unsigned) ports[1]);
	snprintf(three, sizeof(three), "--ports=%u,%u,%u", (unsigned) ports[0], (unsigned) ports[1],
	         (unsigned) ports[2]);

	char *one_follower[] = {"replicate", "--dir=x", "--certs=y", ports_arg, "--followers=1", NULL};
	char *few_ports[] = {"replicate", "--dir=x", "--certs=y", ports_arg, NULL};
	char *many_ports[] = {"replicate", "--dir=x", "--certs=y", three, "--followers=3", NULL};
	char *same_port[] = {"replicate", "--dir=x", "--certs=y", "--ports=7001,7001,7002", NULL};
	char *no_certs[] = {"replicate", "--dir=x", three, NULL};
	char *big_inflight[] = {"replicate", "--dir=x", "--certs=y", three, "--inflight=257", NULL};
	char *small_frame[] = {"replicate", "--dir=x", "--certs=y", three, "--max-frame-bytes=1KB",
	                       NULL};

	CHECK(bench_replicate(5, one_follower) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(4, few_ports) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(5, many_ports) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(4, same_port) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(3, no_certs) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(5, big_inflight) == CLI_EXIT_USAGE);
	CHECK(bench_replicate(5, small_frame) == CLI_EXIT_USAGE);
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
	rc |= test_run();
	rc |= test_profile_and_record();

	if (rc == 0 && getenv("RR_TEST_KEEP") == NULL) {
		rm_dir(CERTS);
		rm_dir(WORK);
		rm_dir(WORK_CLI);
		remove(PROFILE);
		remove(RECORD);
	}

	return rc;
}
