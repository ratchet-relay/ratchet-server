/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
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

#define CERTS "test_publish.certs"
#define WORK "test_publish.work"
#define PROFILE "test_publish.ini"
#define RECORD "test_publish.json"
#define RECORD2 "test_publish2.json"
#define RECORD_TXN "test_publish_txn.json"
#define MERGED "test_publish_merged.json"
#define RECORD_LIB "test_publish_lib.json"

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

	for (uint32_t i = 0; i < BENCH_NODES_MIN; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
		snprintf(crt, sizeof(crt), CERTS "/node-%u.crt", (unsigned) ports[i]);
		snprintf(key, sizeof(key), CERTS "/node-%u.key", (unsigned) ports[i]);
		CHECK(rrt_issue_node(&ca, "127.0.0.1", ports[i], crt, key) == 0);
	}

	rrt_ca_free(&ca);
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

static void client_defaults(bench_node_t *o, uint16_t port)
{
	memset(o, 0, sizeof(*o));
	o->host = "127.0.0.1";
	o->port = port;
	o->cert_file = CERTS "/admin.crt";
	o->key_file = CERTS "/admin.key";
	o->ca_file = CERTS "/nodes-ca.pem";
}

static void publish_defaults(bench_publish_t *c, uint64_t run_id)
{
	bench_publish_defaults(c);
	client_defaults(&c->conn, ports[0]);
	c->topic = BENCH_FIXTURE_TOPIC;
	c->message_bytes = 100;
	c->run_id = run_id;
}

/* The nodes run on this thread, so it ticks them while the publish threads work. */
static rr_status_t run(const bench_publish_t *c, bench_report_t *r)
{
	bench_publish_run_t *pr = NULL;
	rr_status_t st = bench_publish_start(c, &pr);

	while (st == RR_OK && !bench_publish_poll(pr)) {
		st = bench_cluster_tick(&cluster);
	}

	rr_status_t fin = pr != NULL ? bench_publish_finish(pr, r) : RR_OK;

	return st != RR_OK ? st : fin;
}

typedef struct thread_job {
	int (*fn)(void *arg);
	void *arg;
	int rc;
	_Atomic bool done;
} thread_job_t;

static void *job_work(void *arg)
{
	thread_job_t *j = arg;

	j->rc = j->fn(j->arg);
	atomic_store(&j->done, true);
	return NULL;
}

/* fn on a thread of its own, while this one ticks the nodes. */
static int on_thread(int (*fn)(void *arg), void *arg)
{
	thread_job_t j = {.fn = fn, .arg = arg, .rc = -1};
	rr_thread_t t;

	atomic_store(&j.done, false);

	if (rr_thread_create(&t, job_work, &j) != RR_OK) {
		return -1;
	}

	while (!atomic_load(&j.done)) {
		if (bench_cluster_tick(&cluster) != RR_OK) {
			break;
		}
	}

	return rr_thread_join(&t, NULL) == RR_OK ? j.rc : -1;
}

/* Publish and consume on every topic for the test principal, which is admin only. */
static int grant(void *arg)
{
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;
	rrc_acl_batch_t *row = NULL;
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;

	RR_UNUSED(arg);
	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);
	CHECK(rrc_acl_batch_new(&row) == RRC_OK);
	CHECK(rrc_acl_batch_add(row, RRC_ACL_ADD, BENCH_ADMIN_ID, "*",
	                        RRC_ACL_PUBLISH | RRC_ACL_CONSUME) == RRC_OK);
	CHECK(rrc_acl_list(conn, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	CHECK(rrc_acl_change(conn, version, row, NULL) == RRC_OK);
	rrc_acl_batch_free(row);
	rrc_close(conn);
	return 0;
}

/* Tick the nodes for ms, so the followers apply what the leader did. */
static void settle(uint64_t ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return;
	}

	do {
		if (bench_cluster_tick(&cluster) != RR_OK || rr_clock_monotonic_us(&now) != RR_OK) {
			return;
		}
	} while (now - start < ms * 1000u);
}

/* What a read-back of one run found. */
typedef struct readback {
	uint64_t run_id;
	uint32_t connections;
	uint32_t message_bytes;
	uint64_t seed;
	uint64_t messages;       /* of this run */
	uint64_t per_conn[1024]; /* the next sequence expected of each connection */
	uint64_t bad;            /* a value or an id that does not match the header, or a gap */
	char name[32];
} readback_t;

static void check_message(readback_t *rb, const rrc_message_t *m)
{
	static uint8_t want[1024];

	if (m->value_len < BENCH_PUB_HEADER_BYTES || memcmp(m->value, BENCH_PUB_MARKER, 4) != 0 ||
	    rr_get_le64(m->value + 4) != rb->run_id) {
		return;
	}

	uint32_t conn = rr_get_le32(m->value + 12);
	uint64_t seq = rr_get_le64(m->value + 16);
	uint64_t id_seq = rr_get_le16(m->message_id + 10) | (uint64_t) rr_get_le32(m->message_id + 12)
	                                                        << 16;

	rb->messages++;

	if (conn >= rb->connections || m->value_len != rb->message_bytes ||
	    rr_get_le64(m->message_id) != rb->run_id || rr_get_le16(m->message_id + 8) != conn ||
	    id_seq != seq || seq != rb->per_conn[conn] || rr_get_le64(m->value + 24) == 0) {
		rb->bad++;
		return;
	}

	rb->per_conn[conn]++;
	bench_data_value(rb->seed, conn, want, rb->message_bytes - BENCH_PUB_HEADER_BYTES);

	if (memcmp(m->value + BENCH_PUB_HEADER_BYTES, want,
	           rb->message_bytes - BENCH_PUB_HEADER_BYTES) != 0) {
		rb->bad++;
	}
}

/* Read the whole topic with a new subscription name, which starts at the first message. */
static int read_back(void *arg)
{
	readback_t *rb = arg;
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_consumer_t *cons = NULL;
	uint32_t empty = 0;

	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_consumer_open(o, BENCH_FIXTURE_TOPIC, rb->name, NULL, &cons, NULL) == RRC_OK);
	rrc_options_free(o);

	while (empty < 3u) {
		const rrc_batch_t *b = NULL;

		CHECK(rrc_consumer_next(cons, 200, &b) == RRC_OK);
		empty = b->count == 0 ? empty + 1u : 0;

		for (size_t i = 0; i < b->count; i++) {
			check_message(rb, rrc_batch_message(b, i));
		}

		if (b->count > 0) {
			CHECK(rrc_consumer_ack(cons, b->last_sequence) == RRC_OK);
		}
	}

	rrc_consumer_close(cons);
	return 0;
}

static int read_run(readback_t *rb, const bench_publish_t *c, const char *name)
{
	memset(rb, 0, sizeof(*rb));
	rb->run_id = c->run_id;
	rb->connections = c->connections;
	rb->message_bytes = c->message_bytes;
	rb->seed = c->seed;
	snprintf(rb->name, sizeof(rb->name), "%s", name);
	CHECK(on_thread(read_back, rb) == 0);
	return 0;
}

/* Every message of 4 connections is published once, in order per connection, as it was built. */
static int test_closed_loop(void)
{
	static bench_report_t r;
	static readback_t rb;
	bench_publish_t c;

	publish_defaults(&c, 1001);
	c.connections = 4;
	c.count = 40;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.connections == 4 && r.pub.requests == 40 && r.pub.errors == 0);
	CHECK(r.pub.conflicts == 0 && r.pub.redirects == 0);
	CHECK(r.messages == 40 && r.transactions == 40 && r.latency.count == 40);
	CHECK(r.latency.min > 0 && r.latency.overflow == 0);
	CHECK(read_run(&rb, &c, "closed") == 0);
	CHECK(rb.messages == 40 && rb.bad == 0);

	for (uint32_t i = 0; i < 4; i++) {
		CHECK(rb.per_conn[i] == 10);
	}

	return 0;
}

/* From any node, each connection finds the leader before the run, so no REDIRECT comes in it. */
static int test_any_node(void)
{
	static bench_report_t r;

	for (uint32_t i = 0; i < BENCH_NODES_MIN; i++) {
		bench_publish_t c;

		publish_defaults(&c, 1100 + i);
		c.conn.port = ports[i];
		c.connections = 2;
		c.count = 4;
		CHECK(run(&c, &r) == RR_OK);
		CHECK(r.pub.errors == 0 && r.pub.redirects == 0 && r.messages == 4);
	}

	return 0;
}

/* A transaction of 10 messages is one request: its latency ends at COMMIT_OK. */
static int test_txn(void)
{
	static bench_report_t r;
	static readback_t rb;
	bench_publish_t c;

	publish_defaults(&c, 1201);
	c.connections = 2;
	c.count = 100;
	c.txn = true;
	c.batch = 10;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.requests == 10 && r.pub.errors == 0 && r.pub.conflicts == 0);
	CHECK(r.messages == 100 && r.transactions == 10 && r.latency.count == 10);
	CHECK(r.pub.txn == 1 && r.pub.batch == 10);
	CHECK(read_run(&rb, &c, "txn") == 0);
	CHECK(rb.messages == 100 && rb.bad == 0 && rb.per_conn[0] == 50 && rb.per_conn[1] == 50);
	return 0;
}

/* Without replies each connection ends with one publish that has one: every message is stored. */
static int test_ack_none(void)
{
	static bench_report_t r;
	static readback_t rb;
	bench_publish_t c;

	publish_defaults(&c, 1301);
	c.connections = 2;
	c.count = 30;
	c.ack_none = true;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.requests == 32 && r.pub.errors == 0 && r.messages == 32);
	CHECK(r.latency.count == 30 && r.pub.drain_us > 0 && r.pub.ack_none == 1);
	CHECK(read_run(&rb, &c, "none") == 0);
	CHECK(rb.messages == 32 && rb.bad == 0 && rb.per_conn[0] == 16 && rb.per_conn[1] == 16);
	return 0;
}

/* 40 messages at 200 per second are planned over 195 ms, so the run takes at least that long. */
static int test_rate(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1401);
	c.connections = 2;
	c.count = 40;
	c.rate = 200;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.errors == 0 && r.messages == 40 && r.latency.count == 40);
	CHECK(r.elapsed_us >= 195000u);
	return 0;
}

/*
 * One request in flight at a rate the connection cannot keep: sends wait for replies, are counted,
 * and the last one's latency is about the whole run.
 */
static int test_window(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1501);
	c.count = 30;
	c.rate = BENCH_PUB_RATE_MAX;
	c.inflight = 1;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.errors == 0 && r.messages == 30);
	CHECK(r.pub.window_full >= 20);
	CHECK(r.latency.max + 10000u >= r.elapsed_us);
	return 0;
}

/* A topic that does not exist: no connection starts, and the run fails before it begins. */
static int test_unknown_topic(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1601);
	c.topic = "no-such-topic";
	c.connections = 2;
	CHECK(run(&c, &r) != RR_OK);
	return 0;
}

/*
 * Two messages of 5 MB in one transaction pass the frame limit of 8 MB the node gives in its hello:
 * the connection refuses to start, before a request is sent.
 */
static int test_too_large(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1651);
	c.count = 2;
	c.txn = true;
	c.batch = 2;
	c.message_bytes = 5u << 20;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) != RR_OK);
	return 0;
}

/* A message above the topic's limit of 1 MB: each request gets an ERROR, which is counted. */
static int test_request_errors(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1661);
	c.count = 3;
	c.message_bytes = 2u << 20;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.requests == 3 && r.pub.errors == 3 && r.messages == 0 && r.latency.count == 0);
	return 0;
}

/* A second run with the same run id sends ids the topic holds: each is a conflict, not a store. */
static int test_conflict(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 1701);
	c.count = 4;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.conflicts == 0 && r.messages == 4);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.conflicts == 4 && r.pub.errors == 0 && r.messages == 0);
	return 0;
}

/* Through librr_client: every message of 4 connections is published once, in order, as built. */
static int test_library(void)
{
	static bench_report_t r;
	static readback_t rb;
	bench_publish_t c;

	publish_defaults(&c, 2001);
	c.connections = 4;
	c.count = 40;
	c.library = true;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.connections == 4 && r.pub.requests == 40 && r.pub.errors == 0);
	CHECK(r.pub.conflicts == 0 && r.pub.redirects == 0);
	CHECK(r.messages == 40 && r.transactions == 40 && r.latency.count == 40);
	CHECK(r.latency.min > 0 && r.latency.overflow == 0);
	CHECK(read_run(&rb, &c, "library") == 0);
	CHECK(rb.messages == 40 && rb.bad == 0);

	for (uint32_t i = 0; i < 4; i++) {
		CHECK(rb.per_conn[i] == 10);
	}

	return 0;
}

/* Through librr_client, a full window of the node's client_max_in_flight (16) is kept. */
static int test_library_window(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 2101);
	c.count = 100;
	c.inflight = 16;
	c.library = true;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.errors == 0 && r.messages == 100 && r.latency.count == 100);
	return 0;
}

/* Through librr_client, --inflight above the node's client_max_in_flight (16) cannot start. */
static int test_library_above_window(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 2151);
	c.inflight = 17;
	c.library = true;
	CHECK(bench_publish_check(&c) == RR_OK);
	CHECK(run(&c, &r) != RR_OK);
	return 0;
}

/* Through librr_client, ERROR answers and conflicts are counted as in the frames mode. */
static int test_library_answers(void)
{
	static bench_report_t r;
	bench_publish_t c;

	publish_defaults(&c, 2201);
	c.count = 3;
	c.message_bytes = 2u << 20;
	c.library = true;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.requests == 3 && r.pub.errors == 3 && r.messages == 0 && r.latency.count == 0);

	publish_defaults(&c, 2202);
	c.count = 4;
	c.library = true;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.conflicts == 0 && r.messages == 4);
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.conflicts == 4 && r.pub.errors == 0 && r.messages == 0);
	return 0;
}

/* The counts of the interval lines in f, added up, and how many lines count any. */
static bool interval_totals(FILE *f, uint64_t *count, uint64_t *busy, uint64_t *lines)
{
	char line[256];

	*count = 0;
	*busy = 0;
	*lines = 0;

	if (fseek(f, 0, SEEK_SET) != 0) {
		return false;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		const char *at = strstr(line, ", \"count\": ");

		if (strncmp(line, "{\"t_ms\": ", 9) != 0 || at == NULL) {
			return false;
		}

		uint64_t n = strtoull(at + 11, NULL, 10);

		*count += n;
		*busy += n > 0 ? 1u : 0u;
		(*lines)++;
	}

	return true;
}

/*
 * 400 ms at 100 per second plans 40 requests, the last at 390 ms. The lines add up to them and
 * split them: a commit stall of 100 ms (a slow fsync) leaves one line empty, so not every one.
 */
static int test_duration_lines(void)
{
	static bench_report_t r;
	bench_publish_t c;
	FILE *lines = tmpfile();
	uint64_t count = 0;
	uint64_t busy = 0;
	uint64_t n = 0;

	CHECK(lines != NULL);
	publish_defaults(&c, 1801);
	c.connections = 2;
	c.count = 0;
	c.duration_us = 400000u;
	c.rate = 100;
	c.interval_us = 100000u;
	c.interval_out = lines;
	CHECK(run(&c, &r) == RR_OK);
	CHECK(r.pub.errors == 0 && r.messages == 40 && r.elapsed_us >= 390000u);
	CHECK(interval_totals(lines, &count, &busy, &n));
	CHECK(count == r.latency.count && n >= 3 && busy >= 2);
	fclose(lines);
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

typedef struct cli_args {
	int argc;
	char **argv;
} cli_args_t;

static int cli_job(void *arg)
{
	const cli_args_t *a = arg;

	return bench_publish(a->argc, a->argv);
}

static int cli(int argc, char **argv)
{
	cli_args_t a = {argc, argv};

	return on_thread(cli_job, &a);
}

/* A [publish] profile through the command, the record, merge, and the merge refusal. */
static int test_command_and_record(void)
{
	static bench_record_t rec;
	char text[512];

	snprintf(text, sizeof(text),
	         "[publish]\n"
	         "port = %u\n"
	         "cert = " CERTS "/admin.crt\n"
	         "key = " CERTS "/admin.key\n"
	         "ca = " CERTS "/nodes-ca.pem\n"
	         "topic = " BENCH_FIXTURE_TOPIC "\n"
	         "connections = 2\n"
	         "count = 8\n"
	         "message_size = 64\n",
	         (unsigned) ports[0]);
	CHECK(write_file(PROFILE, text) == 0);

	char *argv[] = {"publish", "-P", PROFILE, "-o", RECORD, NULL};
	char *argv2[] = {"publish", "-P", PROFILE, "-n", "4", "-o", RECORD2, NULL};
	char *txn[] = {"publish", "-P", PROFILE, "--txn=on", "--batch=2", "-o", RECORD_TXN, NULL};
	char *lib[] = {"publish", "-P", PROFILE, "--client=library", "-o", RECORD_LIB, NULL};

	CHECK(cli(5, argv) == CLI_EXIT_OK);
	CHECK(cli(7, argv2) == CLI_EXIT_OK);
	CHECK(cli(7, txn) == CLI_EXIT_OK);
	CHECK(cli(6, lib) == CLI_EXIT_OK);
	CHECK(bench_record_load(RECORD, &rec) == RR_OK);
	CHECK(strcmp(rec.command, "publish") == 0);
	CHECK(rec.report.pub.connections == 2 && rec.report.pub.requests == 8);
	CHECK(rec.report.pub.errors == 0 && rec.report.pub.message_size == 64);
	CHECK(rec.report.pub.library == 0);
	CHECK(rec.report.messages == 8 && rec.report.latency.count == 8);
	CHECK(strstr(rec.args, "--topic=" BENCH_FIXTURE_TOPIC) != NULL);

	char *merge[] = {"merge", "-o", MERGED, RECORD, RECORD2, NULL};
	char *other[] = {"merge", "-o", MERGED, RECORD, RECORD_TXN, NULL};
	char *compare[] = {"compare", RECORD, RECORD2, NULL};

	CHECK(bench_merge(5, merge) == CLI_EXIT_OK);
	CHECK(bench_record_load(MERGED, &rec) == RR_OK);
	CHECK(rec.merged == 2 && rec.report.pub.connections == 4);
	CHECK(rec.report.pub.requests == 12 && rec.report.latency.count == 12);
	CHECK(bench_merge(5, other) == CLI_EXIT_FAIL);
	CHECK(bench_compare(3, compare) == CLI_EXIT_OK);

	char *merge_lib[] = {"merge", "-o", MERGED, RECORD, RECORD_LIB, NULL};
	char *compare_lib[] = {"compare", RECORD, RECORD_LIB, NULL};

	CHECK(bench_record_load(RECORD_LIB, &rec) == RR_OK);
	CHECK(strcmp(rec.command, "publish") == 0 && rec.report.pub.library == 1);
	CHECK(rec.report.pub.requests == 8 && rec.report.messages == 8);
	CHECK(strstr(rec.args, "--client=library") != NULL);
	CHECK(bench_merge(5, merge_lib) == CLI_EXIT_FAIL);
	CHECK(bench_compare(3, compare_lib) == CLI_EXIT_FAIL);
	return 0;
}

/* Move the leader of the default group to another voter, and wait until it leads. */
static int move_leader(void *arg)
{
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;
	const rrc_leader_transfer_t *t = NULL;
	int32_t leader = 0;
	rrc_status_t rc = RRC_ERR_SERVER;

	RR_UNUSED(arg);
	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);

	for (int attempt = 0; attempt < 100; attempt++) {
		rc = rrc_leader_transfer(conn, "default", NULL, 0, &t);

		if (!rrc_not_taken(rc, rrc_last_server_error(conn))) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	CHECK(rc == RRC_OK && t->node_id > 0);

	int32_t target = t->node_id;

	CHECK(rrc_group_wait_leader(conn, "default", target, 5000, &leader) == RRC_OK);
	rrc_close(conn);
	return 0;
}

/* The leader moves during a run: the REDIRECT is counted and fails the run, which ends early. */
static int test_leader_moves(uint64_t run_id, bool library)
{
	static bench_report_t r;
	bench_publish_t c;
	bench_publish_run_t *pr = NULL;
	uint64_t start = 0;
	uint64_t now = 0;

	publish_defaults(&c, run_id);
	c.library = library;
	c.count = 0;
	c.duration_us = 5000000u;
	c.rate = 100;
	CHECK(bench_publish_start(&c, &pr) == RR_OK);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	do {
		CHECK(!bench_publish_poll(pr) && bench_cluster_tick(&cluster) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	} while (now - start < 300000u);

	CHECK(on_thread(move_leader, NULL) == 0);

	while (!bench_publish_poll(pr)) {
		CHECK(bench_cluster_tick(&cluster) == RR_OK);
	}

	CHECK(bench_publish_finish(pr, &r) == RR_OK);
	CHECK(r.pub.redirects == 1 && r.pub.errors >= 1 && r.messages > 0);
	CHECK(r.elapsed_us < c.duration_us);
	return 0;
}

/* A record whose client is neither frames nor library is refused. */
static int test_loader_client(void)
{
	static bench_record_t rec;
	static char text[BENCH_RECORD_MAX];
	FILE *f = fopen(RECORD_LIB, "r");

	CHECK(f != NULL);

	size_t len = fread(text, 1, sizeof(text) - 1u, f);

	fclose(f);
	text[len] = '\0';

	char *at = strstr(text, "\"client\": \"library\"");

	CHECK(at != NULL);
	at[11] = 'L';
	CHECK(write_file(RECORD_LIB, text) == 0);
	CHECK(bench_record_load(RECORD_LIB, &rec) == RR_ERR_CORRUPT);
	return 0;
}

/* A record whose publish counts do not add up is refused. */
static int test_loader(void)
{
	static bench_record_t rec;
	static char text[BENCH_RECORD_MAX];
	FILE *f = fopen(RECORD2, "r");

	CHECK(f != NULL);

	size_t len = fread(text, 1, sizeof(text) - 1u, f);

	fclose(f);
	text[len] = '\0';

	char *pub = strstr(text, "\"publish\": {");

	CHECK(pub != NULL);

	char *at = strstr(pub, "\"errors\": 0");

	CHECK(at != NULL);
	at[10] = '9';
	CHECK(write_file(RECORD2, text) == 0);
	CHECK(bench_record_load(RECORD2, &rec) == RR_ERR_CORRUPT);
	return 0;
}

#define BASE "publish", "-c", "a", "-k", "b", "-A", "c", "--topic=t"

static int test_usage(void)
{
	char *no_topic[] = {"publish", "-c", "a", "-k", "b", "-A", "c", NULL};
	char *bad_topic[] = {"publish", "-c", "a", "-k", "b", "-A", "c", "--topic=a b", NULL};
	char *batch_alone[] = {BASE, "--batch=2", NULL};
	char *none_txn[] = {BASE, "--txn=on", "--ack=none", NULL};
	char *batch_big[] = {BASE, "--txn=on", "--batch=513", NULL};
	char *small[] = {BASE, "--message-size=31", NULL};
	char *memory[] = {BASE, "--connections=100", "--message-size=8MB", NULL};
	char *inflight0[] = {BASE, "--inflight=0", NULL};
	char *inflight_big[] = {BASE, "--inflight=257", NULL};
	char *rate_big[] = {BASE, "--rate=100000001", NULL};
	char *ack_bad[] = {BASE, "--ack=some", NULL};
	char *conns[] = {BASE, "--connections=1025", NULL};
	char *lib_txn[] = {BASE, "--client=library", "--txn=on", NULL};
	char *lib_none[] = {BASE, "--client=library", "--ack=none", NULL};
	char *lib_batch[] = {BASE, "--client=library", "--batch=2", NULL};
	char *client_bad[] = {BASE, "--client=lib", NULL};

	CHECK(bench_publish(7, no_topic) == CLI_EXIT_USAGE);
	CHECK(bench_publish(8, bad_topic) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, batch_alone) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, none_txn) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, batch_big) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, small) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, memory) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, inflight0) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, inflight_big) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, rate_big) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, ack_bad) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, conns) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, lib_txn) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, lib_none) == CLI_EXIT_USAGE);
	CHECK(bench_publish(10, lib_batch) == CLI_EXIT_USAGE);
	CHECK(bench_publish(9, client_bad) == CLI_EXIT_USAGE);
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

	if (on_thread(grant, NULL) != 0) {
		bench_cluster_stop(&cluster);
		return 1;
	}

	settle(300);
	rc |= test_closed_loop();
	rc |= test_any_node();
	rc |= test_txn();
	rc |= test_ack_none();
	rc |= test_rate();
	rc |= test_window();
	rc |= test_unknown_topic();
	rc |= test_too_large();
	rc |= test_request_errors();
	rc |= test_conflict();
	rc |= test_library();
	rc |= test_library_window();
	rc |= test_library_above_window();
	rc |= test_library_answers();
	rc |= test_duration_lines();
	rc |= test_command_and_record();
	rc |= rc == 0 ? test_loader() : 0;
	rc |= rc == 0 ? test_loader_client() : 0;
	rc |= test_leader_moves(1901, false);
	rc |= test_leader_moves(2301, true);
	bench_cluster_stop(&cluster);

	if (rc == 0 && getenv("RR_TEST_KEEP") == NULL) {
		rm_dir(CERTS);
		rm_dir(WORK);
		remove(PROFILE);
		remove(RECORD);
		remove(RECORD2);
		remove(RECORD_TXN);
		remove(MERGED);
		remove(RECORD_LIB);
	}

	return rc;
}
