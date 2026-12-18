/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdatomic.h>
#include <stddef.h>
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

#define CERTS "test_consume.certs"
#define WORK "test_consume.work"
#define PROFILE "test_consume.ini"
#define RECORD "test_consume.json"
#define RECORD2 "test_consume2.json"
#define RECORD_ACK "test_consume_ack.json"
#define MERGED "test_consume_merged.json"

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

/* Publish and consume on every topic for the test principal, which is admin only. */
static int grant(void *arg)
{
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;

	RR_UNUSED(arg);
	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", BENCH_ADMIN_ID);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "*");
	row.rule.actions = RRC_ACL_PUBLISH | RRC_ACL_CONSUME;
	CHECK(rrc_acl_list(conn, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	CHECK(rrc_acl_change(conn, version, &row, 1, NULL) == RRC_OK);
	rrc_close(conn);
	return 0;
}

static int create_job(void *arg)
{
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;

	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);
	CHECK(rrc_topic_create(conn, arg, NULL, NULL) == RRC_OK);
	rrc_close(conn);
	return 0;
}

static int drop_job(void *arg)
{
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;

	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);
	CHECK(rrc_topic_drop(conn, arg, 0, NULL) == RRC_OK);
	rrc_close(conn);
	return 0;
}

/* A new topic that every node knows. */
static int create_topic(const char *name)
{
	static char copy[64];

	snprintf(copy, sizeof(copy), "%s", name);
	CHECK(on_thread(create_job, copy) == 0);
	settle(300);
	return 0;
}

static void publish_defaults(bench_publish_t *c, const char *topic, uint64_t run_id)
{
	bench_publish_defaults(c);
	client_defaults(&c->conn, ports[0]);
	c->topic = topic;
	c->message_bytes = 100;
	c->run_id = run_id;
}

static void consume_defaults(bench_consume_t *c, const char *topic, uint64_t run_id)
{
	bench_consume_defaults(c);
	client_defaults(&c->conn, ports[0]);
	c->topic = topic;
	c->run_id = run_id;
	c->idle_us = 2000000u;
}

/* The nodes run on this thread, so it ticks them while the publish threads work. */
static rr_status_t publish(const bench_publish_t *c, bench_report_t *r)
{
	bench_publish_run_t *pr = NULL;
	rr_status_t st = bench_publish_start(c, &pr);

	while (st == RR_OK && !bench_publish_poll(pr)) {
		st = bench_cluster_tick(&cluster);
	}

	rr_status_t fin = pr != NULL ? bench_publish_finish(pr, r) : RR_OK;

	return st != RR_OK ? st : fin;
}

static rr_status_t consume(const bench_consume_t *c, bench_report_t *r)
{
	bench_consume_run_t *cr = NULL;
	rr_status_t st = bench_consume_start(c, &cr);

	while (st == RR_OK && !bench_consume_poll(cr)) {
		st = bench_cluster_tick(&cluster);
	}

	rr_status_t fin = cr != NULL ? bench_consume_finish(cr, r) : RR_OK;

	return st != RR_OK ? st : fin;
}

/* What a publish wrote, read back by 2 consumers: every message once, all backlog, none failed. */
static int test_read_back(void)
{
	static bench_report_t pr;
	static bench_report_t r;
	bench_publish_t p;
	bench_consume_t c;

	CHECK(create_topic("c-read") == 0);
	publish_defaults(&p, "c-read", 2001);
	p.connections = 4;
	p.count = 2000;
	CHECK(publish(&p, &pr) == RR_OK && pr.messages == 2000 && pr.pub.errors == 0);
	consume_defaults(&c, "c-read", 3001);
	c.connections = 2;
	c.count = 2000;
	CHECK(bench_consume_check(&c) == RR_OK);
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(r.cons.connections == 2 && r.messages == 4000 && r.cons.backlog == 4000);
	CHECK(r.latency.count == 0 && r.e2e.count == 0);
	CHECK(r.cons.sources == 4 && bench_cons_failures(&r.cons) == 0);
	CHECK(r.cons.value_bytes == 4000u * 100u && r.cons.acks > 0);
	CHECK(r.cons.batches == r.transactions && r.cons.redelivered == 0);
	return 0;
}

/* The counts of the interval lines in f, added up. */
static bool interval_total(FILE *f, uint64_t *count, uint64_t *lines)
{
	char line[256];

	*count = 0;
	*lines = 0;

	if (fseek(f, 0, SEEK_SET) != 0) {
		return false;
	}

	while (fgets(line, sizeof(line), f) != NULL) {
		const char *at = strstr(line, ", \"count\": ");

		if (strncmp(line, "{\"t_ms\": ", 9) != 0 || at == NULL) {
			return false;
		}

		*count += strtoull(at + 11, NULL, 10);
		(*lines)++;
	}

	return true;
}

/*
 * Consumers open first, then a publish runs: every message is new, so each one is timed from its
 * commit and from its planned send, and the interval lines add up to them.
 */
static int live(FILE *lines)
{
	static bench_report_t pr;
	static bench_report_t r;
	bench_publish_t p;
	bench_consume_t c;
	bench_consume_run_t *cr = NULL;
	bench_publish_run_t *run = NULL;
	uint64_t total = 0;
	uint64_t n = 0;

	CHECK(create_topic("c-live") == 0);
	consume_defaults(&c, "c-live", 3101);
	c.connections = 2;
	c.count = 200;
	c.interval_us = 100000u;
	c.interval_out = lines;
	CHECK(bench_consume_start(&c, &cr) == RR_OK);

	for (int i = 0; i < 1000; i++) {
		CHECK(!bench_consume_poll(cr) && bench_cluster_tick(&cluster) == RR_OK);
	}

	settle(500);
	publish_defaults(&p, "c-live", 2101);
	p.connections = 2;
	p.count = 200;
	p.rate = 1000;
	CHECK(bench_publish_start(&p, &run) == RR_OK);

	bool pub_done = false;
	bool cons_done = false;

	while (!pub_done || !cons_done) {
		pub_done = pub_done || bench_publish_poll(run);
		cons_done = cons_done || bench_consume_poll(cr);
		CHECK(bench_cluster_tick(&cluster) == RR_OK);
	}

	CHECK(bench_publish_finish(run, &pr) == RR_OK && pr.messages == 200);
	CHECK(bench_consume_finish(cr, &r) == RR_OK);
	CHECK(r.messages == 400 && r.cons.backlog == 0);
	CHECK(r.latency.count == 400 && r.e2e.count == 400 && r.latency.overflow == 0);
	CHECK(r.e2e.min >= r.latency.min && r.e2e.sum > r.latency.sum);
	CHECK(bench_cons_failures(&r.cons) == 0);
	CHECK(interval_total(lines, &total, &n));
	CHECK(total == r.latency.count && n >= 1);
	return 0;
}

static int test_live(void)
{
	FILE *lines = tmpfile();

	CHECK(lines != NULL);

	int rc = live(lines);

	fclose(lines);
	return rc;
}

/* Transactions of 10: each starts and ends where the flags say, and none overlaps. */
static int test_txn(void)
{
	static bench_report_t pr;
	static bench_report_t r;
	bench_publish_t p;
	bench_consume_t c;

	CHECK(create_topic("c-txn") == 0);
	publish_defaults(&p, "c-txn", 2201);
	p.connections = 2;
	p.count = 100;
	p.txn = true;
	p.batch = 10;
	CHECK(publish(&p, &pr) == RR_OK && pr.messages == 100);
	consume_defaults(&c, "c-txn", 3201);
	c.count = 100;
	c.batch_max = 7;
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(r.messages == 100 && r.cons.sources == 2 && r.cons.batches >= 15);
	CHECK(r.cons.txn_breaks == 0 && bench_cons_failures(&r.cons) == 0);
	return 0;
}

typedef struct fault {
	const char *topic;
	uint64_t run_id;
	uint64_t seqs[8];
	size_t count;
	bool plain; /* one more message, without a header */
} fault_t;

/* Messages of connection 0 with the given sequences, each with a header and an id that match. */
static int publish_faults(void *arg)
{
	const fault_t *f = arg;
	bench_node_t node;
	rrc_options_t *o = NULL;
	rrc_conn_t *conn = NULL;
	uint8_t value[64] = {0};
	uint8_t id[RRC_ID_BYTES];
	int result = 0;

	client_defaults(&node, ports[0]);
	CHECK(bench_node_options(&node, &o) == RR_OK);
	CHECK(rrc_connect(o, &conn) == RRC_OK);
	rrc_options_free(o);

	for (size_t i = 0; i < f->count; i++) {
		memset(id, 0, sizeof(id));
		rr_put_le64(id, f->run_id);
		rr_put_le16(id + 10, (uint16_t) f->seqs[i]);
		rr_put_le32(id + 12, (uint32_t) (f->seqs[i] >> 16));
		rr_put_le32(value, rr_get_le32((const uint8_t *) BENCH_PUB_MARKER));
		rr_put_le64(value + 4, f->run_id);
		rr_put_le32(value + 12, 0);
		rr_put_le64(value + 16, f->seqs[i]);
		rr_put_le64(value + 24, 1);
		CHECK(rrc_publish(conn, f->topic, id, NULL, 0, value, sizeof(value), NULL, 0, &result) ==
		      RRC_OK);
		CHECK(result == RRC_PUBLISH_OK);
	}

	if (f->plain) {
		memset(id, 0xab, sizeof(id));
		CHECK(rrc_publish(conn, f->topic, id, NULL, 0, "hello", 5, NULL, 0, &result) == RRC_OK);
	}

	rrc_close(conn);
	return 0;
}

typedef struct cli_args {
	int argc;
	char **argv;
} cli_args_t;

static int consume_job(void *arg)
{
	const cli_args_t *a = arg;

	return bench_consume(a->argc, a->argv);
}

static int cli(int argc, char **argv)
{
	cli_args_t a = {argc, argv};

	return on_thread(consume_job, &a);
}

/*
 * A publisher that skips sequence 2, sends it after 3, and a message without a header: one gap,
 * one message back, one foreign, and the command exits 1.
 */
static int test_publisher_faults(void)
{
	static bench_report_t r;
	fault_t f = {.topic = "c-fault", .run_id = 2301, .seqs = {0, 1, 3, 2}, .count = 4};
	bench_consume_t c;
	char port[16];

	f.plain = true;
	CHECK(create_topic("c-fault") == 0);
	CHECK(on_thread(publish_faults, &f) == 0);
	settle(300);
	consume_defaults(&c, "c-fault", 3301);
	c.count = 5;
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(r.messages == 5 && r.cons.sources == 1);
	CHECK(r.cons.source_gaps == 1 && r.cons.source_back == 1 && r.cons.foreign == 1);
	CHECK(r.cons.topic_gaps == 0 && r.cons.txn_breaks == 0);
	CHECK(bench_cons_failures(&r.cons) == 3);

	snprintf(port, sizeof(port), "--port=%u", (unsigned) ports[0]);

	char *argv[] = {"consume",
	                port,
	                "--cert=" CERTS "/admin.crt",
	                "--key=" CERTS "/admin.key",
	                "--ca=" CERTS "/nodes-ca.pem",
	                "--topic=c-fault",
	                "--count=5",
	                NULL};

	CHECK(cli(7, argv) == CLI_EXIT_FAIL);
	return 0;
}

static void message(rrc_message_t *m, uint8_t *value, uint64_t seq, uint64_t commit, int first,
                    int last, uint64_t run_id, uint32_t conn, uint64_t pseq)
{
	memset(m, 0, sizeof(*m));
	m->sequence = seq;
	m->commit_time_us = commit;
	m->txn_first = first;
	m->txn_last = last;
	rr_put_le32(value, rr_get_le32((const uint8_t *) BENCH_PUB_MARKER));
	rr_put_le64(value + 4, run_id);
	rr_put_le32(value + 12, conn);
	rr_put_le64(value + 16, pseq);
	rr_put_le64(value + 24, 7);
	rr_put_le64(m->message_id, run_id);
	rr_put_le16(m->message_id + 8, (uint16_t) conn);
	rr_put_le16(m->message_id + 10, (uint16_t) pseq);
	rr_put_le32(m->message_id + 12, (uint32_t) (pseq >> 16));
	m->value = value;
	m->value_len = BENCH_PUB_HEADER_BYTES;
}

/* The checks a sound server never trips, on messages built by hand. */
static int test_checker(void)
{
	static bench_cons_check_t k;
	uint8_t v[BENCH_PUB_HEADER_BYTES];
	rrc_message_t m;
	uint64_t planned = 0;

	CHECK(bench_cons_check_init(&k) == RR_OK);
	message(&m, v, 5, 100, 1, 1, 9, 0, 0);
	CHECK(bench_cons_check_message(&k, &m, &planned) && planned == 7);
	message(&m, v, 8, 101, 1, 1, 9, 0, 1);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.topic_gaps == 2);
	message(&m, v, 8, 102, 1, 1, 9, 0, 2);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.topic_repeats == 1);
	message(&m, v, 9, 99, 1, 1, 9, 0, 3);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.time_back == 1);
	message(&m, v, 10, 200, 1, 0, 9, 0, 4);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.txn_breaks == 0);
	message(&m, v, 11, 201, 1, 1, 9, 0, 5);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.txn_breaks == 1);
	message(&m, v, 12, 202, 0, 1, 9, 0, 6);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.txn_breaks == 2);
	CHECK(k.counts.foreign == 0 && k.counts.source_gaps == 0 && k.counts.source_back == 0);

	/* Header and id disagree: another run id, connection or sequence in the id. */
	message(&m, v, 13, 203, 1, 1, 9, 0, 7);
	m.message_id[0] ^= 1u;
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 1);
	message(&m, v, 14, 204, 1, 1, 9, 0, 7);
	m.message_id[8] ^= 1u;
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 2);
	message(&m, v, 15, 205, 1, 1, 9, 0, 7);
	m.message_id[12] ^= 1u;
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 3);
	message(&m, v, 16, 206, 1, 1, 9, 0, 7);
	m.value_len = BENCH_PUB_HEADER_BYTES - 1u;
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 4);
	message(&m, v, 17, 207, 1, 1, 9, BENCH_CONNECTIONS_MAX, 0);
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 5);
	message(&m, v, 18, 208, 1, 1, 9, 0, 7);
	v[3] = '2';
	CHECK(!bench_cons_check_message(&k, &m, &planned) && k.counts.foreign == 6);
	CHECK(k.counts.sources == 1 && k.counts.sources_full == 0);

	/* Every slot of the table taken: one more source cannot be checked, and that is counted. */
	uint64_t seq = 19;

	for (uint64_t run = 100; run < 100u + BENCH_CONS_SOURCES_MAX - 1u; run++, seq++) {
		message(&m, v, seq, 300 + seq, 1, 1, run, 1, 0);
		CHECK(bench_cons_check_message(&k, &m, &planned));
	}

	CHECK(k.counts.sources == BENCH_CONS_SOURCES_MAX && k.counts.sources_full == 0);
	message(&m, v, seq, 300 + seq, 1, 1, 1, 2, 0);
	CHECK(bench_cons_check_message(&k, &m, &planned) && k.counts.sources_full == 1);
	CHECK(k.counts.topic_gaps == 2 && k.counts.topic_repeats == 1 && k.counts.time_back == 1);
	bench_cons_check_free(&k);
	return 0;
}

/* Each count that fails a run is in the sum, and no other count is. */
static int test_failures(void)
{
	static const size_t fails[] = {
	    offsetof(bench_cons_report_t, topic_gaps),  offsetof(bench_cons_report_t, topic_repeats),
	    offsetof(bench_cons_report_t, time_back),   offsetof(bench_cons_report_t, txn_breaks),
	    offsetof(bench_cons_report_t, foreign),     offsetof(bench_cons_report_t, source_gaps),
	    offsetof(bench_cons_report_t, source_back), offsetof(bench_cons_report_t, sources_full),
	    offsetof(bench_cons_report_t, ended),       offsetof(bench_cons_report_t, lost),
	    offsetof(bench_cons_report_t, stalls)};
	bench_cons_report_t c;
	uint64_t one = 1;

	for (size_t i = 0; i < sizeof(fails) / sizeof(fails[0]); i++) {
		memset(&c, 0, sizeof(c));
		memcpy((char *) &c + fails[i], &one, sizeof(one));
		CHECK(bench_cons_failures(&c) == 1);
	}

	memset(&c, 0, sizeof(c));
	c.connections = c.ack_every = c.batch_max = c.batch_bytes = c.batches = c.acks = 1;
	c.value_bytes = c.backlog = c.sources = c.redelivered = 1;
	CHECK(bench_cons_failures(&c) == 0);
	return 0;
}

/* The topic is dropped while a consumer waits for more: the server ends it, and that fails. */
static int test_ended(void)
{
	static bench_report_t pr;
	static bench_report_t r;
	bench_publish_t p;
	bench_consume_t c;
	bench_consume_run_t *cr = NULL;

	CHECK(create_topic("c-drop") == 0);
	publish_defaults(&p, "c-drop", 2401);
	p.count = 10;
	CHECK(publish(&p, &pr) == RR_OK);
	consume_defaults(&c, "c-drop", 3401);
	c.count = 1000;
	c.idle_us = 60000000u;
	CHECK(bench_consume_start(&c, &cr) == RR_OK);

	for (int i = 0; i < 1000; i++) {
		CHECK(!bench_consume_poll(cr) && bench_cluster_tick(&cluster) == RR_OK);
	}

	settle(300);
	CHECK(on_thread(drop_job, "c-drop") == 0);

	while (!bench_consume_poll(cr)) {
		CHECK(bench_cluster_tick(&cluster) == RR_OK);
	}

	CHECK(bench_consume_finish(cr, &r) == RR_OK);
	CHECK(r.messages == 10 && r.cons.ended == 1 && r.cons.lost == 0 && r.cons.stalls == 0);
	CHECK(bench_cons_failures(&r.cons) == 1);
	return 0;
}

/* More messages asked than the topic has: the consumer stalls after --idle, and that fails. */
static int test_stall(void)
{
	static bench_report_t r;
	bench_consume_t c;
	uint64_t start = 0;
	uint64_t end = 0;

	consume_defaults(&c, "c-read", 3501);
	c.count = 3000;
	c.idle_us = 300000u;
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(rr_clock_monotonic_us(&end) == RR_OK);
	CHECK(r.messages == 2000 && r.cons.stalls == 1 && bench_cons_failures(&r.cons) == 1);
	CHECK(end - start < 10000000u);
	return 0;
}

/*
 * The only ack of a run below the window is the one at its end: a second run under the same name
 * resumes after it, so it finds 1500 of the 2000 messages and stalls short of 1501.
 */
static int test_resume(void)
{
	static bench_report_t r;
	bench_consume_t c;

	consume_defaults(&c, "c-read", 3601);
	c.prefix = "again";
	c.count = 500;
	c.batch_max = 100;
	c.ack_every = BENCH_CONS_ACK_EVERY_MAX;
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(r.messages == 500 && r.cons.acks == 1 && bench_cons_failures(&r.cons) == 0);
	c.count = 1501;
	c.ack_every = 1;
	c.idle_us = 300000u;
	CHECK(consume(&c, &r) == RR_OK);
	CHECK(r.messages == 1500 && r.cons.stalls == 1);
	return 0;
}

/* A topic that does not exist: no consumer opens, and the run fails before it begins. */
static int test_unknown_topic(void)
{
	static bench_report_t r;
	bench_consume_t c;

	consume_defaults(&c, "no-such-topic", 3701);
	c.connections = 2;
	CHECK(consume(&c, &r) != RR_OK);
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

/* A [consume] profile through the command, the record, merge, its refusal, and compare. */
static int test_command_and_record(void)
{
	static bench_record_t rec;
	char text[512];

	snprintf(text, sizeof(text),
	         "[consume]\n"
	         "port = %u\n"
	         "cert = " CERTS "/admin.crt\n"
	         "key = " CERTS "/admin.key\n"
	         "ca = " CERTS "/nodes-ca.pem\n"
	         "topic = c-read\n"
	         "connections = 2\n"
	         "count = 2000\n"
	         "ack_every = 100\n",
	         (unsigned) ports[0]);
	CHECK(write_file(PROFILE, text) == 0);

	char *argv[] = {"consume", "-P", PROFILE, "-o", RECORD, NULL};
	char *argv2[] = {"consume", "-P", PROFILE, "-n", "1000", "-o", RECORD2, NULL};
	char *ack[] = {"consume", "-P", PROFILE, "--ack-every=7", "-o", RECORD_ACK, NULL};

	CHECK(cli(5, argv) == CLI_EXIT_OK);
	CHECK(cli(7, argv2) == CLI_EXIT_OK);
	CHECK(cli(6, ack) == CLI_EXIT_OK);
	CHECK(bench_record_load(RECORD, &rec) == RR_OK);
	CHECK(strcmp(rec.command, "consume") == 0);
	CHECK(rec.report.cons.connections == 2 && rec.report.cons.ack_every == 100);
	CHECK(rec.report.messages == 4000 && rec.report.cons.backlog == 4000);
	CHECK(rec.report.cons.sources == 4 && bench_cons_failures(&rec.report.cons) == 0);
	CHECK(strstr(rec.args, "--topic=c-read") != NULL);

	char *merge[] = {"merge", "-o", MERGED, RECORD, RECORD2, NULL};
	char *other[] = {"merge", "-o", MERGED, RECORD, RECORD_ACK, NULL};
	char *compare[] = {"compare", RECORD, RECORD2, NULL};

	CHECK(bench_merge(5, merge) == CLI_EXIT_OK);
	CHECK(bench_record_load(MERGED, &rec) == RR_OK);
	CHECK(rec.merged == 2 && rec.report.cons.connections == 4);
	CHECK(rec.report.messages >= 6000 && rec.report.cons.sources == 4);
	CHECK(rec.report.cons.backlog == rec.report.messages);
	CHECK(bench_merge(5, other) == CLI_EXIT_FAIL);
	CHECK(bench_compare(3, compare) == CLI_EXIT_OK);
	return 0;
}

/* A record whose consume counts do not add up is refused. */
static int test_loader(void)
{
	static bench_record_t rec;
	static char text[BENCH_RECORD_MAX];
	FILE *f = fopen(RECORD2, "r");

	CHECK(f != NULL);

	size_t len = fread(text, 1, sizeof(text) - 1u, f);

	fclose(f);
	text[len] = '\0';

	char *at = strstr(text, "\"backlog\": ");

	CHECK(at != NULL);
	at[11] = at[11] == '9' ? '8' : '9';
	CHECK(write_file(RECORD2, text) == 0);
	CHECK(bench_record_load(RECORD2, &rec) == RR_ERR_CORRUPT);
	return 0;
}

#define BASE "consume", "-c", "a", "-k", "b", "-A", "c", "--topic=t"

static int test_usage(void)
{
	char *no_topic[] = {"consume", "-c", "a", "-k", "b", "-A", "c", NULL};
	char *bad_topic[] = {"consume", "-c", "a", "-k", "b", "-A", "c", "--topic=a b", NULL};
	char *conns0[] = {BASE, "--connections=0", NULL};
	char *conns[] = {BASE, "--connections=1025", NULL};
	char *ack0[] = {BASE, "--ack-every=0", NULL};
	char *ack_big[] = {BASE, "--ack-every=65537", NULL};
	char *batch_big[] = {BASE, "--batch-max=4097", NULL};
	char *bytes_small[] = {BASE, "--batch-bytes=4095", NULL};
	char *bytes_big[] = {BASE, "--batch-bytes=9MB", NULL};
	char *idle_small[] = {BASE, "--idle=99ms", NULL};
	char *idle_big[] = {BASE, "--idle=2h", NULL};
	static char long_name[160];
	char *name_long[] = {BASE, long_name, NULL};
	char *name_empty[] = {BASE, "--subscription=", NULL};
	char *count0[] = {BASE, "--count=0", NULL};

	memset(long_name, 'a', sizeof(long_name) - 1u);
	memcpy(long_name, "--subscription=", 15);
	long_name[15 + BENCH_CONS_PREFIX_MAX + 1u] = '\0';
	CHECK(bench_consume(7, no_topic) == CLI_EXIT_USAGE);
	CHECK(bench_consume(8, bad_topic) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, conns0) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, conns) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, ack0) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, ack_big) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, batch_big) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, bytes_small) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, bytes_big) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, idle_small) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, idle_big) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, name_long) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, name_empty) == CLI_EXIT_USAGE);
	CHECK(bench_consume(9, count0) == CLI_EXIT_USAGE);
	return 0;
}

int main(void)
{
	int rc = 0;

	rr_log_set_level(RR_LOG_ERROR);
	rc |= test_usage();
	rc |= test_checker();
	rc |= test_failures();

	if (make_certs() != 0) {
		return 1;
	}

	if (start_cluster() != 0) {
		bench_cluster_stop(&cluster);
		return 1;
	}

	if (on_thread(grant, NULL) != 0) {
		bench_cluster_stop(&cluster);
		return 1;
	}

	settle(300);
	rc |= test_read_back();
	rc |= test_live();
	rc |= test_txn();
	rc |= test_publisher_faults();
	rc |= test_ended();
	rc |= test_stall();
	rc |= test_resume();
	rc |= test_unknown_topic();
	rc |= test_command_and_record();
	rc |= rc == 0 ? test_loader() : 0;
	bench_cluster_stop(&cluster);

	if (rc == 0 && getenv("RR_TEST_KEEP") == NULL) {
		rm_dir(CERTS);
		rm_dir(WORK);
		remove(PROFILE);
		remove(RECORD);
		remove(RECORD2);
		remove(RECORD_ACK);
		remove(MERGED);
	}

	return rc;
}
