/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ratchet/abi/ext.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/peer_members_frame.h"
#include "ratchet/net/peers.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"
#include "ratchet/server/snapshot.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/txlog_reader.h"
#include "ratchet/storage/votefile.h"
#include "ratchet/txn/apply.h"
#include "testcase.h"
#include "testclient.h"
#include "testfound.h"
#include "testpki.h"
#include "testport.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata"
#define ADMIN "spiffe://rr.test/admin"
#define NODES 3 /* the nodes that start together */
#define SLOTS 4 /* room for one node that joins */

static rr_config_t cfgs[SLOTS];
static uint32_t pool_entries;       /* 0 keeps the default flusher queue */
static uint32_t writer_threads;     /* [resources] writer_threads */
static uint32_t large_threshold;    /* 0 keeps client_large_publish_threshold */
static uint64_t large_memory;       /* 0 keeps client_large_publish_memory */
static uint64_t limit_owner_ms;     /* [consume] owner_timeout, 0 keeps the default */
static uint64_t limit_hold_ms;      /* [cluster] prepare_hold_timeout, 0 keeps the default */
static uint64_t retention_check_ms; /* [storage] retention_check_interval, 0 keeps the default */
static uint64_t checkpoint_ms;      /* [storage] checkpoint_interval, 0 keeps 50 ms */
static uint64_t flush_ms;           /* [consume] ack_flush_interval, 0 keeps 20 ms */
static bool mark_every_sync;        /* [storage] synced_mark_interval 0, else the default */
static bool use_kek;                /* topics and files are encrypted; node 4 has its own KEK */
static bool place_labels;           /* node i > 0 gets zone-i; node i gets the tag t-i */
static const uint8_t *count_kek;    /* the KEK that count_visit opens segment files with */
static rr_server_t *srv[SLOTS];
static uint16_t ports[SLOTS];

static uint64_t now_ms(void)
{
	uint64_t us = 0;

	rr_clock_monotonic_us(&us);
	return us / 1000;
}

static void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void rm_tree(const char *path)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_list(path, rm_visit, base);
		rr_dir_remove(path);
	}
}

static void clean_nodes(void)
{
	char path[128];

	for (int i = 1; i <= SLOTS; i++) {
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/orders", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/audit", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/keep", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/txlog/1", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/txlog", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d", i);
		rm_tree(path);
	}
}

static void clean(void)
{
	clean_nodes();
	rm_tree(ROOT);
}

static const rrt_ca_t *pki_ca;

/* The node id of the node at ports[idx]: a hash of its address. */
static int32_t node_id_of(int idx)
{
	int32_t id = 0;

	return rr_crypto_node_id("127.0.0.1", ports[idx], &id) == RR_OK ? id : -1;
}

static int make_pki(rrt_ca_t *ca)
{
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(rrt_ca_create(ca, "rr cluster test ca") == 0);
	CHECK(rrt_ca_write(ca, ROOT "/ca.crt") == 0);
	CHECK(rrt_issue(ca, ADMIN, ROOT "/admin.crt", ROOT "/admin.key") == 0);
	pki_ca = ca;
	return 0;
}

static void make_config(int i)
{
	rr_config_t *c = &cfgs[i];
	rr_global_config_t *g;

	char cert[128];
	char key[128];

	/* The certificate of a node names 127.0.0.1 and the port of that node, so it is made here. */
	snprintf(cert, sizeof(cert), ROOT "/node%d.crt", i + 1);
	snprintf(key, sizeof(key), ROOT "/node%d.key", i + 1);

	if (rrt_issue_node(pki_ca, "127.0.0.1", ports[i], cert, key) != 0) {
		fprintf(stderr, "cannot issue the certificate of node %d\n", i + 1);
	}

	rr_config_defaults(c);
	c->global.segment_bytes_min = 256;
	g = &c->global;
	snprintf(g->admin_principal, sizeof(g->admin_principal), "%s", ADMIN);
	snprintf(g->datadir, sizeof(g->datadir), ROOT "/n%d", i + 1);
	g->encryption_enabled = use_kek;
	c->topic_defaults.encryption_enabled = use_kek;

	if (use_kek) {
		snprintf(g->kek_path, sizeof(g->kek_path), ROOT "/%s", i == NODES ? "kek4.bin" : "kek.bin");
	}

	g->txlog_file_bytes = 4096;
	g->cluster_txlog_file_bytes = 4096;
	g->checkpoint_interval_ms = checkpoint_ms != 0 ? checkpoint_ms : 50;

	if (mark_every_sync) {
		g->synced_mark_interval_ms = 0;
	}

	g->txlog_retain_bytes = 0;
	g->ack_flush_interval_ms = flush_ms != 0 ? flush_ms : 20;
	g->writer_threads = writer_threads;

	if (limit_owner_ms != 0) {
		g->owner_timeout_ms = limit_owner_ms;
	}

	if (limit_hold_ms != 0) {
		g->prepare_hold_timeout_ms = limit_hold_ms;
	}

	if (pool_entries != 0) {
		g->flusher_queue_entries = pool_entries;
	}

	if (large_threshold != 0) {
		g->client_large_publish_threshold = large_threshold;
	}

	if (large_memory != 0) {
		g->client_large_publish_memory = large_memory;
	}

	if (retention_check_ms != 0) {
		g->retention_check_interval_ms = retention_check_ms;
	}

	if (place_labels) {
		if (i > 0) {
			snprintf(g->zone, sizeof(g->zone), "zone-%d", i);
		}

		snprintf(g->tags[0], sizeof(g->tags[0]), "t-%d", i);
		g->tag_count = 1;
	}

	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = ports[i];
	g->listener = true;
	g->max_connections = 16;
	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), ROOT "/node%d.crt", i + 1);
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), ROOT "/node%d.key", i + 1);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), ROOT "/ca.crt");
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), ROOT "/n%d/txlog", i + 1);
	snprintf(g->data_dir, sizeof(g->data_dir), ROOT "/n%d/topics", i + 1);

	g->server_role = RR_ROLE_CLUSTERED;
}

#define FOUND_RESTART_MS 300

static uint64_t founded_ms[SLOTS];
static uint64_t found_late_ms[SLOTS]; /* more wait before that slot restarts, as a slow rrd */

/* A founded node is destroyed and created again after a short grace, as rrd does. */
static int restart_founded(int i)
{
	if (founded_ms[i] == 0) {
		founded_ms[i] = now_ms();
	}

	if (now_ms() - founded_ms[i] < FOUND_RESTART_MS + found_late_ms[i]) {
		return 0;
	}

	founded_ms[i] = 0;
	rr_server_destroy(srv[i]);
	srv[i] = NULL;
	CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	return 0;
}

static int tick_all(void)
{
	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL) {
			rr_status_t st = rr_server_tick(srv[i]);

			if (st != RR_OK) {
				fprintf(stderr, "node %d tick failed, status %d\n", i + 1, (int) st);
				return 1;
			}

			if (rr_server_founded(srv[i])) {
				CHECK(restart_founded(i) == 0);
			}
		}
	}

	return 0;
}

/* The case holds the server clock: each step advances it by 1 ms. */
static bool clock_held;
static bool real_clock; /* RR_TEST_REAL_CLOCK: hold_clock does nothing */
static bool stalling;   /* RR_TEST_STALL is set */
static rrt_stall_t stall;
static uint64_t steps;   /* steps of the case so far */
static unsigned stalls;  /* stalls injected so far */
static bool stall_fault; /* a led group lost its leader in a held case under stalls */
/* A held case under stalls counts the log lines of a node that lost the default group's leader. */
static atomic_bool lost_watch;
static _Atomic int leader_lost;

/* The timers of every server stop here and move only with step, tick_for and stall_for. */
static void hold_clock(void)
{
	if (real_clock) {
		return;
	}

	rr_server_test_clock_hold(true);
	clock_held = true;

	if (stalling) {
		atomic_store(&lost_watch, true);
		rr_log_set_level(RR_LOG_INFO);
	}
}

/* The highest term of the default group on a running node. *led: a running node leads it. */
static uint64_t top_term(bool *led)
{
	uint64_t term = 0;

	*led = false;

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL) {
			uint64_t t = rr_server_term(srv[i], RR_GROUP_DEFAULT_ID);

			term = t > term ? t : term;
			*led = *led || rr_server_is_leader(srv[i], RR_GROUP_DEFAULT_ID);
		}
	}

	return term;
}

/* Sleeps the injected stall when this step has one. */
static void step_stall(void)
{
	if (stalling && rrt_stall_due(&stall)) {
		stalls++;
		sleep_ms((long) stall.ms);
	}
}

/* One millisecond for the servers: the held clock moves 1 ms, every node ticks, 1 ms passes. */
static int step(void)
{
	bool led = false;
	bool led_now = false;

	step_stall();

	uint64_t term = top_term(&led);
	int lost = atomic_load(&leader_lost);

	steps++;

	if (clock_held) {
		rr_server_test_clock_advance(1000);
	}

	int rc = tick_all();

	/* A held clock shows the servers no time in a stall, so no node loses a leader that runs. */
	if (stalling && clock_held && led &&
	    (top_term(&led_now) > term || atomic_load(&leader_lost) > lost)) {
		fprintf(stderr, "a node lost the leader of term %llu under stalls of %llu ms (step %llu)\n",
		        (unsigned long long) term, (unsigned long long) stall.ms,
		        (unsigned long long) steps);
		stall_fault = true;
	}

	sleep_ms(1);
	return rc != 0 || stall_fault;
}

/*
 * The time a wait counts its limit in. A held case counts steps, so a slow or stalled runner cannot
 * use the limit up; the ctest timeout ends a case that hangs. Other cases count real ms.
 */
static uint64_t guard_ms(void)
{
	return clock_held ? steps : now_ms();
}

/* The test thread stalls: time passes for the servers and no node ticks. */
static void stall_for(long ms)
{
	if (clock_held) {
		rr_server_test_clock_advance((uint64_t) ms * 1000);
	} else {
		sleep_ms(ms);
	}
}

/* The server clock in ms: the held clock of the case, or the real clock. */
static uint64_t clock_ms(void)
{
	uint64_t us = 0;

	rr_server_test_clock_us(&us);
	return us / 1000;
}

static int leader_count(int *which)
{
	int n = 0;

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL && rr_server_is_leader(srv[i], RR_GROUP_DEFAULT_ID)) {
			n++;
			*which = i;
		}
	}

	return n;
}

/* Tick every node until exactly one is the leader and it has applied an entry of its own term. */
static int wait_leader(int *which)
{
	uint64_t end = guard_ms() + rrt_ms(30000);

	while (guard_ms() < end) {
		CHECK(step() == 0);

		if (leader_count(which) == 1 &&
		    rr_server_applied_index(srv[*which], RR_GROUP_DEFAULT_ID) > 0) {
			return 0;
		}
	}

	return 1;
}

/* Tick until exactly one node leads the cluster group and its topic table is ready. */
static int wait_cluster_leader(int *which)
{
	const rr_server_alter_spec_t none = {.name = "nothing", .mask = RR_SERVER_ALTER_RETENTION};
	rr_server_alter_impact_t im;
	uint64_t end = guard_ms() + rrt_ms(30000);

	while (guard_ms() < end) {
		int n = 0;

		CHECK(step() == 0);

		for (int i = 0; i < SLOTS; i++) {
			if (srv[i] != NULL && rr_server_is_leader(srv[i], RR_GROUP_CLUSTER_ID)) {
				n++;
				*which = i;
			}
		}

		if (n == 1 && rr_server_topic_alter_impact(srv[*which], &none, &im) == RR_ERR_NOT_FOUND) {
			return 0;
		}
	}

	return 1;
}

/* The node that leads the cluster group: membership changes go there. */
static int cluster_leader(void)
{
	int which = -1;

	return wait_cluster_leader(&which) == 0 ? which : -1;
}

/* The default group leader and term, -1 when not exactly one node leads it. */
static int default_leader(uint64_t *term)
{
	int which = -1;

	*term = 0;

	if (leader_count(&which) != 1) {
		return -1;
	}

	*term = rr_server_term(srv[which], RR_GROUP_DEFAULT_ID);
	return which;
}

/* One node's default group state, for a wait that timed out. */
static void print_apply_state(int i, uint64_t index, uint64_t still_ms)
{
	rr_server_test_group_t t;

	if (rr_server_test_group(srv[i], RR_GROUP_DEFAULT_ID, &t) != RR_OK) {
		fprintf(stderr, "  node %d (id %d): default group not open\n", i + 1, (int) node_id_of(i));
		return;
	}

	size_t voters = 0;

	for (size_t m = 0; m < t.member_count; m++) {
		if (t.members[m].voting != 0) {
			voters++;
		}
	}

	fprintf(stderr,
	        "  node %d (id %d): %s term %llu applied %llu commit %llu synced %llu, applied still "
	        "%llu %s; members %zu, voters %zu%s\n",
	        i + 1, (int) node_id_of(i), t.leader ? "leader" : "not leader",
	        (unsigned long long) t.term, (unsigned long long) t.applied,
	        (unsigned long long) t.commit, (unsigned long long) t.synced,
	        (unsigned long long) still_ms, clock_held ? "steps" : "ms", t.member_count, voters,
	        t.applied < index ? " BEHIND" : "");
}

/*
 * Why the wait timed out: the leader changed, a node behind stopped applying (its commit tells an
 * apply stall from a replication stall), or every node behind still moves.
 */
static void print_apply_verdict(uint64_t index, int lead0, uint64_t term0, const uint64_t *moved,
                                uint64_t now)
{
	uint64_t term = 0;
	int lead = default_leader(&term);
	uint64_t quiet = rrt_ms(5000);

	if (lead0 < 0 || lead != lead0 || term != term0) {
		fprintf(stderr,
		        "  verdict: leader changed or no leader (node %d term %llu at the start, "
		        "node %d term %llu at the end)\n",
		        lead0 + 1, (unsigned long long) term0, lead + 1, (unsigned long long) term);
		return;
	}

	bool stuck = false;

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_group_t t;

		if (srv[i] == NULL || rr_server_test_group(srv[i], RR_GROUP_DEFAULT_ID, &t) != RR_OK ||
		    t.applied >= index || now - moved[i] < quiet) {
			continue;
		}

		stuck = true;
		fprintf(stderr, "  verdict: node %d stuck at applied %llu for %llu %s: %s\n", i + 1,
		        (unsigned long long) t.applied, (unsigned long long) (now - moved[i]),
		        clock_held ? "steps" : "ms",
		        t.commit >= index ? "committed, not applied (apply stall)"
		                          : "not committed on it (replication stall)");
	}

	if (!stuck) {
		fprintf(stderr, "  verdict: every node behind applied within %llu %s: slow\n",
		        (unsigned long long) quiet, clock_held ? "steps" : "ms");
	}
}

static int wait_applied(uint64_t index, long timeout_ms)
{
	uint64_t start = guard_ms();
	uint64_t end = start + rrt_ms((uint64_t) timeout_ms);
	uint64_t applied[SLOTS] = {0};
	uint64_t moved[SLOTS];
	uint64_t term0 = 0;
	int lead0 = default_leader(&term0);

	for (int i = 0; i < SLOTS; i++) {
		moved[i] = start;
	}

	while (guard_ms() < end) {
		int all = 1;

		CHECK(step() == 0);

		for (int i = 0; i < SLOTS; i++) {
			if (srv[i] == NULL) {
				continue;
			}

			uint64_t a = rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID);

			if (a != applied[i]) {
				applied[i] = a;
				moved[i] = guard_ms();
			}

			if (a < index) {
				all = 0;
			}
		}

		if (all) {
			return 0;
		}
	}

	uint64_t now = guard_ms();

	fprintf(stderr, "wait_applied: index %llu not applied on every node within %llu %s\n",
	        (unsigned long long) index, (unsigned long long) (now - start),
	        clock_held ? "steps" : "ms");

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL) {
			print_apply_state(i, index, now - moved[i]);
		}
	}

	print_apply_verdict(index, lead0, term0, moved, now);
	return 1;
}

static int commit_n(int leader, uint64_t first_seq, uint64_t n, uint64_t *last)
{
	for (uint64_t i = 0; i < n; i++) {
		rr_txn_payload_t p = {0};

		p.producer_id = 1;
		p.txn_seq = first_seq + i;
		CHECK(rr_server_commit(srv[leader], RR_GROUP_DEFAULT_ID, &p, last) == RR_OK);
	}

	return 0;
}

/* Tick until the leader takes the commit: its flusher queue is small. */
static int commit_ticking(int leader, uint64_t first_seq, uint64_t n, uint64_t *last)
{
	for (uint64_t i = 0; i < n; i++) {
		rr_txn_payload_t p = {0};
		rr_status_t st = RR_ERR_NOMEM;
		uint64_t end = now_ms() + rrt_ms(15000);

		p.producer_id = 1;
		p.txn_seq = first_seq + i;

		while (st == RR_ERR_NOMEM && now_ms() < end) {
			st = rr_server_commit(srv[leader], RR_GROUP_DEFAULT_ID, &p, last);

			if (st == RR_ERR_NOMEM) {
				CHECK(tick_all() == 0);
				sleep_ms(1);
			}
		}

		CHECK(st == RR_OK);
	}

	return 0;
}

/*
 * Tick until every running founder has the topic change of a cluster log entry in its data group.
 * *index gets the data log index that has it.
 */
static int wait_topic(uint32_t id, uint64_t *index)
{
	uint64_t end = guard_ms() + rrt_ms(20000);
	uint64_t last = 0;
	int all = 0;

	while (!all) {
		CHECK(guard_ms() < end);
		CHECK(step() == 0);
		all = 1;

		for (int i = 0; i < NODES; i++) {
			if (srv[i] != NULL && !rr_server_topic_settled(srv[i], *index, id)) {
				all = 0;
			}
		}
	}

	for (int i = 0; i < NODES; i++) {
		if (srv[i] != NULL && rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID) > last) {
			last = rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID);
		}
	}

	*index = last;
	return 0;
}

/* Create on the leader of the cluster group and wait until every running founder has the topic. */
static int new_topic(const rr_server_topic_spec_t *spec, uint32_t *id, uint64_t *index)
{
	uint64_t end = guard_ms() + rrt_ms(10000);
	rr_status_t st = RR_ERR_EXT_MISSING;

	/*
	 * A new leader waits for the nodes to report their extensions, and a create is refused with a
	 * timeout until the leader has applied the create before it.
	 */
	for (;;) {
		int cl = cluster_leader();

		CHECK(cl >= 0);
		st = rr_server_topic_create(srv[cl], spec, id, index);

		if ((st != RR_ERR_EXT_MISSING && st != RR_ERR_TIMEOUT) || guard_ms() >= end) {
			break;
		}

		CHECK(step() == 0);
	}

	if (st != RR_OK) {
		fprintf(stderr, "new_topic: the create ended with status %d\n", (int) st);
	}

	CHECK(st == RR_OK);
	return wait_topic(*id, index);
}

/* A founder that is neither a nor b. */
static int bystander(int a, int b)
{
	int i = 0;

	while (i == a || i == b) {
		i++;
	}

	return i;
}

/* Change the extensions of a topic, and wait. *index is then a data log index. */
static int change_ext(const rr_server_ext_spec_t *es, uint32_t id, uint64_t *index)
{
	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_topic_ext(srv[cl], es, index) == RR_OK && *index > 0);
	return wait_topic(id, index);
}

static int put_file(const rr_server_extfile_spec_t *fs)
{
	int cl = cluster_leader();
	uint64_t end = now_ms() + rrt_ms(20000);
	uint64_t index = 0;

	CHECK(cl >= 0);

	rr_status_t st = rr_server_ext_file_propose(srv[cl], fs, &index);

	if (st != RR_OK) {
		fprintf(stderr, "node %d refused the extension file %s, status %d\n", cl + 1, fs->name,
		        (int) st);
		CHECK(st == RR_OK);
	}

	for (int i = 0; i < NODES; i++) {
		while (srv[i] != NULL && rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID) < index) {
			CHECK(now_ms() < end);
			CHECK(tick_all() == 0);
			sleep_ms(1);
		}
	}

	return 0;
}

static int create_topic(const char *name, uint64_t *index)
{
	rr_server_topic_spec_t spec = {0};
	uint32_t id = 0;

	spec.name = name;
	spec.partition_count = 2;
	return new_topic(&spec, &id, index);
}

/* Every running node has the topic, with the same id. */
static int all_have_topic(const char *name, uint32_t want_id)
{
	for (int i = 0; i < SLOTS; i++) {
		uint32_t id = 0;

		if (srv[i] != NULL) {
			CHECK(rr_server_topic_find(srv[i], name, &id) == RR_OK && id == want_id);
		}
	}

	return 0;
}

static int commit_msg(int leader, uint32_t topic_id, uint8_t key, uint64_t seq, uint64_t *last)
{
	static const uint8_t value[1] = {7};
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};

	m.topic_id = topic_id;
	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = seq;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_server_commit(srv[leader], RR_GROUP_DEFAULT_ID, &p, last) == RR_OK);
	return 0;
}

static int pending_restarts(void)
{
	int n = 0;

	for (int i = 0; i < SLOTS; i++) {
		n += srv[i] != NULL && rr_server_founded(srv[i]);
	}

	return n;
}

/* Tick until the founding work ends and every founded node has restarted as a member. */
static int finish_found(rrt_found_t *f)
{
	uint64_t end = guard_ms() + rrt_ms(30000);
	int done = 0;
	int rc = 1;

	while (guard_ms() < end && !(done && pending_restarts() == 0)) {
		CHECK(step() == 0);
		done = done || rrt_found_poll(f, &rc);
	}

	rrt_found_free(f);
	CHECK(done && rc == 0 && pending_restarts() == 0);
	return 0;
}

/* The first n servers are forming: found them as one cluster of 3 voters. */
static int found_cluster(int n)
{
	rrt_found_t *f = NULL;

	CHECK(rrt_found_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports, n, 3, &f) ==
	      0);
	return finish_found(f);
}

/* Give the forming node in slot the member list of the cluster, as rr_cluster add-node does. */
static int join_forming(int slot)
{
	rrt_found_t *f = NULL;
	int via = -1;

	for (int i = 0; i < NODES && via < 0; i++) {
		via = i != slot && srv[i] != NULL ? i : -1;
	}

	CHECK(via >= 0);
	CHECK(rrt_join_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports[via],
	                     ports[slot], &f) == 0);
	return finish_found(f);
}

/* A new node 4 with no saved list: it is forming until join_forming gives it one. */
static int make_joiner(void)
{
	ports[3] = rrt_port_reserve();
	CHECK(ports[3] != 0);
	CHECK(rr_dir_create(ROOT "/n4") == RR_OK);
	make_config(3);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	return 0;
}

/* Send a vote request of a high term from a stand-in for node v to node to, for 1.5 s. */
static int send_votes(rr_net_peers_t *rogue, int to, uint32_t group, uint64_t term, int32_t from)
{
	rr_consensus_msg_t m;
	uint64_t end = now_ms() + 1500;

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_VOTE_REQ;
	m.term = term;
	m.candidate_id = from;

	while (now_ms() < end) {
		CHECK(rr_net_peers_send(rogue, group, node_id_of(to), &m) == RR_OK);
		CHECK(tick_all() == 0);
		sleep_ms(20);
	}

	return 0;
}

/* A stand-in for the stopped node v on the peer network, with its certificate and address. */
static int stand_in(int v, rr_net_peers_t **out)
{
	static rr_net_peer_t peers[NODES];
	static char cert[64];
	static char key[64];
	rr_net_peers_config_t pc;
	size_t n = 0;

	for (int i = 0; i < NODES; i++) {
		if (i != v) {
			peers[n].id = node_id_of(i);
			peers[n].host = "127.0.0.1";
			peers[n].port = ports[i];
			n++;
		}
	}

	snprintf(cert, sizeof(cert), ROOT "/node%d.crt", v + 1);
	snprintf(key, sizeof(key), ROOT "/node%d.key", v + 1);
	memset(&pc, 0, sizeof(pc));
	pc.node_id = node_id_of(v);
	pc.peers = peers;
	pc.peer_count = n;
	pc.listen_addr = "127.0.0.1";
	pc.listen_port = ports[v];
	pc.cert_path = cert;
	pc.key_path = key;
	pc.ca_path = ROOT "/ca.crt";
	pc.frame_bytes = 64u * 1024u;
	CHECK(rr_net_peers_start(&pc, out) == RR_OK);
	return 0;
}

/* A member's certificate and port, held by a stand-in that sends frames of chosen groups. */
static int test_unknown_group(void)
{
	rr_net_peers_t *rogue = NULL;
	int v = 2;
	int to = 0;

	rr_server_destroy(srv[v]);
	srv[v] = NULL;
	CHECK(stand_in(v, &rogue) == 0);

	/* Losing node v may cost a leader: let both groups settle before the terms are read. */
	int settled = -1;

	CHECK(wait_leader(&settled) == 0 && cluster_leader() >= 0);

	for (int t = 0; t < 40; t++) {
		CHECK(tick_all() == 0);
		sleep_ms(50);
	}

	uint64_t data_term = rr_server_term(srv[to], RR_GROUP_DEFAULT_ID);
	uint64_t cluster_term = rr_server_term(srv[to], RR_GROUP_CLUSTER_ID);

	/* A group that does not exist is dropped: no term moves. */
	CHECK(send_votes(rogue, to, 77, data_term + 1000, node_id_of(v)) == 0);
	CHECK(rr_server_term(srv[to], RR_GROUP_DEFAULT_ID) == data_term &&
	      rr_server_term(srv[to], RR_GROUP_CLUSTER_ID) == cluster_term);

	/* The same frame in group 0 reaches the cluster group, which proves the stand-in is heard. */
	CHECK(send_votes(rogue, to, 0, cluster_term + 1000, node_id_of(v)) == 0);
	CHECK(rr_server_term(srv[to], RR_GROUP_CLUSTER_ID) > cluster_term);
	CHECK(rr_server_term(srv[to], RR_GROUP_DEFAULT_ID) == data_term);

	rr_net_peers_stop(rogue);
	return 0;
}

/* The log lines of leaders, of contact and of group copies that the tests wait for. */
static const char *const watch_needles[] = {
    "group cluster is led by node",
    "group default is led by node",
    "group default lost its leader",
    "no contact with group default, consumers stop (term ",
    "contact with group default is back",
    "its copy is deleted (group = 2)",
    "the copy is kept (group = 2)",
    "cut short is finished (group = 2)",
    "so the group is not opened here",
    "forming: no member list yet",
    "forming: run rr_cluster start-cluster",
    "has no state but is a voting member",
    "holding a member list of",
    "joins it without a vote (group = 1)",
    "joins it without a vote (group = 0)",
    "it sent a message that was refused",
    "it is not a peer that dials this node",
    "it is linked and added without a vote",
    "lists node 91 (",
    "lists node 92 (",
    "lists node 93 (",
    "lists node 94 (",
    "the cluster has 0 voters",
    "at or below min_voters = 3: it tolerates 1 node",
    "on a committed log entry",
    "is a voting member with no state yet",
    "so the group is held out on this node until rrd",
    "the consensus of a running group failed",
    "failed a write or sync and takes no more entries",
    "log write failed, status",
    "found the disk full and takes no entries on this",
    "a new log file found the disk full",
    "takes entries again after",
    "; it hands the group to node",
    "so the group applies no entry on this node",
    "take writes again after",
    "and the failure does not clear while rrd runs",
    "a new topic waits until the files of its dropped",
    "for the files of its dropped namesake to be deleted, so",
    "the new topic opens after",
    "group closed (group = 2)",
    "still waits for its checkpoint after",
    "the held topic attach is no longer the next entry",
    "is behind: entries are stored from the log (group = 2",
    "the final checkpoint failed"};
/* Indexes of the needles of the held attach and the failed close. */
#define W_HOLD_START 37
#define W_HOLD_ERROR 38
#define W_HOLD_END 39
#define W_CLOSED_2 40
#define W_CLOSE_WAIT 41
#define W_HOLD_STALE 42
#define W_COLD_BEHIND 43
#define W_FINAL_FAILED 44
#define WATCH_NEEDLES (sizeof(watch_needles) / sizeof(watch_needles[0]))
static _Atomic int watch_seen[WATCH_NEEDLES];
static atomic_bool watching;
/* WARN lines of a leader that holds a snapshot back for a prepared transaction. */
static _Atomic int snap_held;

static void watch_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];
	bool lost = atomic_load(&lost_watch);

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (lost && strstr(buf, "group default lost its leader") != NULL) {
		atomic_fetch_add(&leader_lost, 1);
	}

	if (level == RR_LOG_WARN && strstr(buf, "no snapshot is sent until they are decided") != NULL) {
		atomic_fetch_add(&snap_held, 1);
	}

	if (!atomic_load(&watching)) {
		if (!lost || level >= RR_LOG_ERROR) {
			rr_log_stderr_sink(ctx, level, line, len);
		}

		return;
	}

	for (size_t i = 0; i < WATCH_NEEDLES; i++) {
		if (strstr(buf, watch_needles[i]) != NULL) {
			atomic_fetch_add(&watch_seen[i], 1);
		}
	}
}

static void watch_start(void)
{
	for (size_t i = 0; i < WATCH_NEEDLES; i++) {
		atomic_store(&watch_seen[i], 0);
	}

	rr_log_set_level(RR_LOG_INFO);
	atomic_store(&watching, true);
}

static void watch_stop(void)
{
	atomic_store(&watching, false);
	rr_log_set_level(atomic_load(&lost_watch) ? RR_LOG_INFO : RR_LOG_ERROR);
}

static int test_cluster(void)
{
	int leader = -1;
	int old;
	uint64_t last = 0;

	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	watch_start();

	for (int i = 0; i < NODES; i++) {
		char dir[64];

		snprintf(dir, sizeof(dir), ROOT "/n%d", i + 1);
		CHECK(rr_dir_create(dir) == RR_OK);
		make_config(i);
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	int late = 0;

	for (int i = 1; i < NODES; i++) {
		late = node_id_of(i) > node_id_of(late) ? i : late;
	}

	/* The others dial the highest id: restarted first, they meet its old instance on the link. */
	found_late_ms[late] = 1000;
	CHECK(found_cluster(NODES) == 0);
	found_late_ms[late] = 0;
	CHECK(wait_leader(&leader) == 0);
	CHECK(cluster_leader() >= 0);

	for (uint64_t settle = now_ms() + 1000u; now_ms() < settle;) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	watch_stop();

	/* Every founder names the first leader of each group. No founder is taken for a lost one. */
	CHECK(atomic_load(&watch_seen[0]) >= NODES && atomic_load(&watch_seen[1]) >= NODES);
	CHECK(atomic_load(&watch_seen[11]) == 0);
	/* A forming node has no voters to warn about; the founded cluster sits at the floor. */
	CHECK(atomic_load(&watch_seen[22]) == 0);
	CHECK(atomic_load(&watch_seen[23]) >= NODES);
	CHECK(commit_n(leader, 1, 25, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* A topic made on the leader reaches every node, and so does a message to it. */
	CHECK(create_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(all_have_topic("orders", 1) == 0);
	CHECK(commit_msg(leader, 1, 1, 50, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* Lose the leader: the other two elect a new one and keep committing. */
	old = leader;
	watch_start();
	rr_server_destroy(srv[old]);
	srv[old] = NULL;
	CHECK(wait_leader(&leader) == 0 && leader != old);

	/* Both survivors name the new leader; the one that started the election dropped the old. */
	uint64_t end = now_ms() + rrt_ms(15000u);

	while (now_ms() < end && atomic_load(&watch_seen[1]) < NODES - 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[1]) >= NODES - 1);
	CHECK(atomic_load(&watch_seen[2]) >= 1);
	CHECK(commit_n(leader, 100, 10, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* The new leader makes a topic while the old one is down: it takes the next id. */
	CHECK(create_topic("audit", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(all_have_topic("audit", 2) == 0);
	CHECK(commit_msg(leader, 2, 2, 60, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* The saved state of a cluster member does not start as a standalone node. */
	cfgs[old].global.server_role = RR_ROLE_STANDALONE;
	CHECK(rr_server_create(&cfgs[old], &srv[old]) == RR_ERR_INVALID && srv[old] == NULL);
	cfgs[old].global.server_role = RR_ROLE_CLUSTERED;

	/* The old leader comes back as a follower and catches up from the log on disk. */
	CHECK(rr_server_create(&cfgs[old], &srv[old]) == RR_OK);
	CHECK(commit_n(leader, 200, 5, &last) == 0);
	CHECK(wait_applied(last, 20000) == 0);
	CHECK(!rr_server_is_leader(srv[old], RR_GROUP_DEFAULT_ID));
	CHECK(all_have_topic("orders", 1) == 0 && all_have_topic("audit", 2) == 0);
	CHECK(test_unknown_group() == 0);
	return 0;
}

static int voting_of(int idx, int32_t id, size_t *count);

/* The founding commits the highest id this long after the others, which restart in the meantime. */
#define LATE_FOUNDER_MS 1500u

/* A founder whose FOUND_COMMIT is late is refused with a WARN, never the lost-voter ERROR. */
static int test_late_founder(void)
{
	uint16_t list[NODES];
	rrt_found_t *f = NULL;
	int late = 0;
	int leader = -1;
	size_t count = 0;

	hold_clock();

	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	watch_start();

	for (int i = 0; i < NODES; i++) {
		char dir[64];

		snprintf(dir, sizeof(dir), ROOT "/n%d", i + 1);
		CHECK(rr_dir_create(dir) == RR_OK);
		make_config(i);
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		late = node_id_of(i) > node_id_of(late) ? i : late;
	}

	/* The restarted founders dial the highest id, so they meet it while it has no list. */
	for (int i = 0, n = 0; i < NODES; i++) {
		if (i != late) {
			list[n++] = ports[i];
		}
	}

	list[NODES - 1] = ports[late];
	CHECK(rrt_found_start_late(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", list, NODES, 3,
	                           (uint32_t) rrt_ms(LATE_FOUNDER_MS), &f) == 0);
	CHECK(finish_found(f) == 0);
	CHECK(wait_leader(&leader) == 0);

	for (int i = 0; i < 1000; i++) {
		CHECK(step() == 0);
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[25]) >= 1);
	CHECK(atomic_load(&watch_seen[11]) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(voting_of(leader, node_id_of(i), &count) == 1 && count == NODES);
	}

	return 0;
}

static int tick_ms(uint64_t ms)
{
	uint64_t end = now_ms() + ms;

	while (now_ms() < end) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	return 0;
}

static rr_status_t first_visit(const char *name, void *ctx)
{
	unsigned long long v = 0;
	unsigned long long *first = ctx;

	if (strncmp(name, "log-", 4) == 0 && sscanf(name + 4, "%llu", &v) == 1 &&
	    (*first == 0 || v < *first)) {
		*first = v;
	}

	return RR_OK;
}

/* The first index of the oldest log file of a node. */
static unsigned long long first_group_index(int i, unsigned group)
{
	char dir[64];
	unsigned long long first = 0;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/%u", i + 1, group);
	rr_dir_list(dir, first_visit, &first);
	return first;
}

static unsigned long long first_log_index(int i)
{
	return first_group_index(i, 1);
}

/* Tick until cond(i, arg) holds, failing after ms; a fixed window is too short on a busy runner. */
static int wait_for(bool (*cond)(int, uint64_t), int i, uint64_t arg, long ms)
{
	uint64_t end = guard_ms() + rrt_ms((uint64_t) ms);

	while (!cond(i, arg)) {
		CHECK(guard_ms() < end);
		CHECK(step() == 0);
	}

	return 0;
}

static bool applied_to(int i, uint64_t index)
{
	return rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID) >= index;
}

static bool snapshot_to(int i, uint64_t index)
{
	return rr_server_snapshot_index(srv[i], RR_GROUP_DEFAULT_ID) >= index;
}

/* The default group of node i deleted its first log file. */
static bool log_cut(int i, uint64_t unused)
{
	RR_UNUSED(unused);
	return first_log_index(i) > 1;
}

/* Log line watch_needles[i] was seen at least n times. */
static bool seen(int i, uint64_t n)
{
	return (uint64_t) atomic_load(&watch_seen[i]) >= n;
}

static int start_all(void)
{
	for (int i = 0; i < NODES; i++) {
		char dir[64];

		snprintf(dir, sizeof(dir), ROOT "/n%d", i + 1);
		CHECK(rr_dir_create(dir) == RR_OK);
		make_config(i);
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	/* Nodes that saved a member list in an earlier run restart as members: no founding. */
	rr_path_kind_t kind;

	return rr_path_kind(ROOT "/n1/txlog/0/meta.mta", &kind) == RR_OK ? 0 : found_cluster(NODES);
}

/*
 * A voter that lost its state restarts with no saved list: it is forming, applies nothing and takes
 * no part, and the other two voters keep committing.
 */
static int test_wiped_voter(void)
{
	int leader = -1;
	uint64_t last = 0;
	size_t count = 0;
	char dir[64];

	limit_hold_ms = 1000;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	/* The higher id of the other two: a node with a lower id dials it and meets its new state. */
	int gone = (leader + 1) % NODES;
	int other = (leader + 2) % NODES;

	gone = node_id_of(other) > node_id_of(gone) ? other : gone;

	int32_t gone_id = node_id_of(gone);

	rr_server_destroy(srv[gone]);
	srv[gone] = NULL;
	snprintf(dir, sizeof(dir), ROOT "/n%d", gone + 1);
	rm_tree(dir);
	CHECK(rr_dir_create(dir) == RR_OK);

	/* It comes back with nothing, on its old address. */
	make_config(gone);
	watch_start();
	CHECK(rr_server_create(&cfgs[gone], &srv[gone]) == RR_OK);
	CHECK(tick_ms(4000) == 0);
	watch_stop();
	limit_hold_ms = 0;
	CHECK(rr_server_applied_index(srv[gone], RR_GROUP_DEFAULT_ID) == 0);
	/* Refused with a WARN first, as a late founder; the ERROR once past prepare_hold_timeout. */
	CHECK(atomic_load(&watch_seen[25]) >= 1 && atomic_load(&watch_seen[11]) >= 1);
	CHECK(wait_leader(&leader) == 0);
	CHECK(voting_of(leader, gone_id, &count) == 1);
	CHECK(commit_msg(leader, 1, 9, 9, &last) == 0);
	CHECK(tick_ms(1000) == 0);
	CHECK(wait_for(applied_to, leader, last, 15000) == 0);
	CHECK(rr_server_applied_index(srv[gone], RR_GROUP_DEFAULT_ID) == 0);
	return 0;
}

/* A peer that is down pins the leader's log. When it returns, it catches up from that log. */
static int test_pinning(void)
{
	int leader = -1;
	uint64_t last = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 100, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(tick_ms(500) == 0);

	/* Every peer is caught up: the leader gave up its old files. */
	CHECK(first_log_index(leader) > 1);

	int down = (leader + 1) % NODES;
	uint64_t at_down = rr_server_applied_index(srv[down], RR_GROUP_DEFAULT_ID);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(commit_n(leader, 200, 150, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(tick_ms(500) == 0);
	CHECK(last > at_down + 100);

	/* The checkpoint is far ahead, but the files that the down peer needs stay. */
	CHECK(rr_server_checkpoint_index(srv[leader], RR_GROUP_DEFAULT_ID) > at_down + 100);
	CHECK(first_log_index(leader) <= at_down + 40);

	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(commit_n(leader, 500, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(tick_ms(500) == 0);

	/* Caught up again: the pin is gone. */
	CHECK(first_log_index(leader) > at_down + 40);
	return 0;
}

/* The voting flag of a member in the table of a node, or -1. *count is the size of the table. */
static int voting_of(int idx, int32_t id, size_t *count)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];

	*count = rr_server_group_members(srv[idx], RR_GROUP_CLUSTER_ID, tab, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < *count; i++) {
		if (tab[i].id == id) {
			return tab[i].voting;
		}
	}

	return -1;
}

/* The read-only flag of a member in the table of a node, or -1. */
static int read_only_of(int idx, int32_t id)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];
	size_t count =
	    rr_server_group_members(srv[idx], RR_GROUP_CLUSTER_ID, tab, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < count; i++) {
		if (tab[i].id == id) {
			return tab[i].read_only;
		}
	}

	return -1;
}

/* Tick until the leader's table has n members. */
static int wait_member_count(int leader, size_t n, long timeout_ms)
{
	uint64_t end = now_ms() + rrt_ms((uint64_t) timeout_ms);
	size_t count = 0;

	while (now_ms() < end) {
		CHECK(tick_all() == 0);
		voting_of(leader, 0, &count);

		if (count == n) {
			return 0;
		}

		sleep_ms(1);
	}

	return 1;
}

/*
 * A node joins read-only, catches up and is promoted. A founder is removed. A node that
 * restarts takes the saved member list, not the stale peers of rr.conf.
 */
static int test_membership(void)
{
	int leader = -1;
	uint64_t last = 0;
	size_t count = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	CHECK(make_joiner() == 0);
	CHECK(join_forming(3) == 0);
	CHECK(!rr_server_is_leader(srv[3], RR_GROUP_DEFAULT_ID));

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int follower = (cl + 1) % NODES;

	CHECK(rr_server_member_add(srv[follower], node_id_of(3), "127.0.0.1", ports[3], false) ==
	      RR_ERR_DENIED);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);

	/* It gets the whole log, and the leader sees that it has caught up. */
	CHECK(wait_applied(rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID), 30000) == 0);

	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && !rr_server_member_caught_up(srv[cl], node_id_of(3))) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(rr_server_member_caught_up(srv[cl], node_id_of(3)));
	CHECK(voting_of(leader, node_id_of(3), &count) == 0 && count == 4);
	CHECK(read_only_of(leader, node_id_of(3)) == 1);

	/* The joiner applies the entry a little after the leader sees it caught up. */
	end = now_ms() + rrt_ms(10000);

	while (now_ms() < end && read_only_of(3, node_id_of(3)) != 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(read_only_of(3, node_id_of(3)) == 1);

	/* The leader does not promote a read-only node by itself. */
	end = now_ms() + 1000;

	while (now_ms() < end) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(leader, node_id_of(3), &count) == 0 &&
	      read_only_of(leader, node_id_of(3)) == 1);

	CHECK(rr_server_member_promote(srv[cl], node_id_of(3)) == RR_OK);
	CHECK(commit_n(leader, 100, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);

	/* Each node applies the cluster entry on its own time. */
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && (voting_of(leader, node_id_of(3), &count) != 1 ||
	                          voting_of(3, node_id_of(3), &count) != 1)) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(leader, node_id_of(3), &count) == 1 &&
	      voting_of(3, node_id_of(3), &count) == 1 && count == 4);
	CHECK(read_only_of(leader, node_id_of(3)) == 0 && read_only_of(3, node_id_of(3)) == 0);

	/* A founder goes. The cluster leader cannot remove itself. The data leader stays too. */
	int gone = 0;

	while (gone == cl || gone == leader) {
		gone++;
	}

	CHECK(gone < 3);

	CHECK(rr_server_member_remove(srv[cl], node_id_of(cl)) == RR_ERR_DENIED);
	CHECK(rr_server_member_remove(srv[cl], node_id_of(gone)) == RR_OK);
	CHECK(wait_member_count(leader, 3, 30000) == 0);
	CHECK(wait_member_count(3, 3, 30000) == 0);
	rr_server_destroy(srv[gone]);
	srv[gone] = NULL;
	CHECK(commit_n(leader, 200, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);

	/* The joiner restarts with the old rr.conf: the saved list has 3 members and it votes. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(voting_of(3, node_id_of(3), &count) == 1 && count == 3 &&
	      voting_of(3, node_id_of(gone), &count) == -1);
	CHECK(commit_n(leader, 300, 3, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	return 0;
}

/* The leader promotes a node that is not read-only as soon as it has caught up. */
static int test_auto_promote(void)
{
	int leader = -1;
	uint64_t last = 0;
	size_t count = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	CHECK(make_joiner() == 0);
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);

	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && voting_of(leader, node_id_of(3), &count) != 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(leader, node_id_of(3), &count) == 1 &&
	      read_only_of(leader, node_id_of(3)) == 0);
	CHECK(commit_n(leader, 100, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && voting_of(3, node_id_of(3), &count) != 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(3, node_id_of(3), &count) == 1 && count == 4);
	return 0;
}

/* 0 when the data group table of node idx lists id as a voter and has count members. */
static int data_voter_of(int idx, int32_t id, size_t count)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];
	size_t n =
	    rr_server_group_members(srv[idx], RR_GROUP_DEFAULT_ID, tab, RR_CONSENSUS_MEMBERS_MAX);

	for (size_t i = 0; i < n; i++) {
		if (tab[i].id == id) {
			return n == count && tab[i].voting ? 0 : 1;
		}
	}

	return 1;
}

/* 0 when every running node has the same four voters in both groups within 30 s. */
static int wait_both_groups(int32_t id)
{
	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end) {
		int ok = 1;

		for (int i = 0; i < SLOTS && ok; i++) {
			size_t count = 0;

			if (srv[i] != NULL) {
				ok = voting_of(i, id, &count) == 1 && count == 4 && data_voter_of(i, id, 4) == 0;
			}
		}

		if (ok) {
			return 0;
		}

		CHECK(tick_all() == 0);
		sleep_ms(5);
	}

	return 1;
}

/*
 * The data leader goes down right after the cluster group accepted add-node, before it can follow
 * with its own change. A new data leader repairs the gap, and both groups survive a restart.
 */
static int test_follow_crash(void)
{
	int leader = -1;
	uint64_t last = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(make_joiner() == 0);
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);

	/* One node holds both leaders: it goes only after another node has the cluster entry. */
	if (cl == leader) {
		int other = (cl + 1) % NODES;
		size_t count = 0;
		uint64_t end = now_ms() + rrt_ms(30000);

		while (now_ms() < end && voting_of(other, node_id_of(3), &count) == -1) {
			CHECK(tick_all() == 0);
			sleep_ms(1);
		}

		CHECK(voting_of(other, node_id_of(3), &count) != -1);
	}

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;

	int down = leader;

	CHECK(wait_leader(&leader) == 0 && leader != down);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_both_groups(node_id_of(3)) == 0);
	CHECK(commit_n(leader, 100, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < SLOTS; i++) {
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	CHECK(wait_both_groups(node_id_of(3)) == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 200, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* The size of the member table of node idx: cluster group when cluster is set, else data group. */
static size_t table_size(int idx, int cluster)
{
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];

	return cluster ? rr_server_group_members(srv[idx], RR_GROUP_CLUSTER_ID, tab,
	                                         RR_CONSENSUS_MEMBERS_MAX)
	               : rr_server_group_members(srv[idx], RR_GROUP_DEFAULT_ID, tab,
	                                         RR_CONSENSUS_MEMBERS_MAX);
}

/* 0 when the founders have applied index within timeout_ms; the joiner is not waited for. */
static int wait_founders_applied(uint64_t index, long timeout_ms)
{
	uint64_t end = now_ms() + rrt_ms((uint64_t) timeout_ms);

	while (now_ms() < end) {
		int all = 1;

		CHECK(tick_all() == 0);

		for (int i = 0; i < NODES; i++) {
			if (rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID) < index) {
				all = 0;
			}
		}

		if (all) {
			return 0;
		}

		sleep_ms(1);
	}

	return 1;
}

/* One follower hears nothing of the cluster group. It keeps serving the data group. */
static int test_cluster_cut(void)
{
	int leader = -1;
	uint64_t last = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(make_joiner() == 0);
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();
	int cut = 0;

	CHECK(cl >= 0);

	while (cut == leader || cut == cl) {
		cut++;
	}

	CHECK(cut < NODES);
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);

	/* The data group does not notice: it commits and the cut node applies it. */
	CHECK(commit_n(leader, 100, 5, &last) == 0);
	CHECK(wait_founders_applied(last, 30000) == 0);

	/* The other two nodes still change the cluster group. The cut node never hears of it. */
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);

	size_t count = 0;
	int other = 3 - cl - cut;
	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && voting_of(other, node_id_of(3), &count) == -1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(other, node_id_of(3), &count) != -1 && count == 4);
	CHECK(commit_n(leader, 200, 5, &last) == 0);
	CHECK(wait_founders_applied(last, 30000) == 0);
	CHECK(table_size(cut, 1) == 3);

	/* The data group follows the change, and the cut node gets it from there. */
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && table_size(cut, 0) != 4) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(table_size(cut, 0) == 4 && table_size(cut, 1) == 3);

	/* The cut ends and the cluster group catches the node up. */
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, false);
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && table_size(cut, 1) != 4) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(table_size(cut, 1) == 4);
	return 0;
}
#endif

/*
 * A follower that catches up gets more entries in one message than its flusher queue holds. It
 * waits for the writer and does not stop.
 */
static int test_small_pool(void)
{
	int leader = -1;
	uint64_t last = 0;

	pool_entries = 64;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_ticking(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	int down = (leader + 1) % NODES;

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(commit_ticking(leader, 100, 400, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);

	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(commit_ticking(leader, 1000, 5, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	pool_entries = 0;
	return 0;
}

/* Tick until every running node has this replicated cursor. */
static int wait_cursor(uint32_t topic, const char *name, uint32_t gen, uint64_t value, long ms)
{
	uint64_t end = guard_ms() + rrt_ms((uint64_t) ms);

	while (guard_ms() < end) {
		int all = 1;

		CHECK(step() == 0);

		for (int i = 0; i < SLOTS; i++) {
			uint32_t g = 0;
			uint64_t v = 0;

			if (srv[i] != NULL) {
				rr_server_cursor_get(srv[i], RR_GROUP_DEFAULT_ID, topic, name, 1, &g, &v);

				if (g != gen || v != value) {
					all = 0;
				}
			}
		}

		if (all) {
			return 0;
		}
	}

	return 1;
}

#define JOIN_STAGING ROOT "/n4/snapshot-in-1"
#define JOIN_TOPICS_STAGING ROOT "/n4/topics/1/.snapshot-in"
#define JOIN_STREAM_MAX (1u << 20)

/* The whole stream of the leader's snapshot, in a buffer. */
static int leader_stream(int leader, uint8_t *buf, size_t *len, uint64_t *index, uint64_t *term,
                         size_t *first_seg)
{
	const rr_snapshot_t *s = NULL;
	uint64_t off = 0;
	bool last = false;

	CHECK(rr_snapshot_acquire(srv[leader], RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(s->stream_len <= JOIN_STREAM_MAX && (s->files[0].flags & RR_SNAPSHOT_FILE_STAGED) == 0);

	while (!last) {
		size_t n = 0;

		CHECK(rr_snapshot_read(srv[leader], s, off, buf + off, 4096, &n, &last) == RR_OK);
		off += n;
	}

	*len = (size_t) off;
	*index = s->index;
	*term = s->term;
	*first_seg = (size_t) s->files[0].stream_off + 2u + s->files[0].name_len + 8u + 1u;
	rr_snapshot_release(srv[leader], RR_GROUP_DEFAULT_ID);
	return 0;
}

/* Feed the stream to the ops of a node. The status of the first chunk that fails, else RR_OK. */
static rr_status_t feed_ops(rr_server_t *node, const uint8_t *buf, size_t len)
{
	for (size_t off = 0; off < len; off += 4096) {
		size_t n = len - off < 4096 ? len - off : 4096;
		rr_status_t st = rr_server_snapshot_store(node, RR_GROUP_DEFAULT_ID, 0, off, buf + off, n,
		                                          off + n == len);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

static int staging_gone(void)
{
	rr_path_kind_t kind;

	CHECK(rr_path_kind(JOIN_STAGING, &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(JOIN_TOPICS_STAGING, &kind) == RR_ERR_NOT_FOUND);
	return 0;
}

/* Bad streams and a node with data are refused and change nothing. */
static int join_cut_default(bool kek);

static int join_refusals(int leader, int joiner)
{
	static uint8_t good[JOIN_STREAM_MAX];
	static uint8_t bad[JOIN_STREAM_MAX];
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	size_t len = 0;
	size_t seg = 0;
	size_t count = 0;
	uint64_t index = 0;
	uint64_t term = 0;

	CHECK(leader_stream(leader, good, &len, &index, &term, &seg) == 0);

	/* A node that holds data takes no snapshot. */
	CHECK(rr_server_snapshot_store(srv[leader], RR_GROUP_DEFAULT_ID, index, 0, good, 100, false) ==
	      RR_ERR_CONFLICT);
	CHECK(rr_server_snapshot_store(srv[joiner], RR_GROUP_DEFAULT_ID, index, 0, good, 100, false) ==
	      RR_OK);

	/* A chunk at the wrong offset: refused, and what was received is dropped. */
	CHECK(rr_server_snapshot_store(srv[joiner], RR_GROUP_DEFAULT_ID, index, 500, good + 500, 100,
	                               false) == RR_ERR_CONFLICT);
	CHECK(staging_gone() == 0);
	CHECK(rr_server_snapshot_store(srv[joiner], RR_GROUP_DEFAULT_ID, index, 100, good + 100, 100,
	                               false) == RR_ERR_CONFLICT);

	/* A damaged head. */
	memcpy(bad, good, len);
	bad[3] ^= 0x01;
	CHECK(feed_ops(srv[joiner], bad, len) != RR_OK && staging_gone() == 0);

	/* A damaged block passes the receiver and fails the check of the whole snapshot. */
	memcpy(bad, good, len);
	bad[seg + RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + 5] ^= 0x01;
	CHECK(feed_ops(srv[joiner], bad, len) == RR_OK);
	CHECK(rr_server_snapshot_load(srv[joiner], RR_GROUP_DEFAULT_ID, index, term, members,
	                              RR_CONSENSUS_MEMBERS_MAX, &count) == RR_ERR_CORRUPT);
	CHECK(staging_gone() == 0 && rr_server_checkpoint_index(srv[joiner], RR_GROUP_DEFAULT_ID) == 0);

	/* A load for another index than the stream. */
	CHECK(feed_ops(srv[joiner], good, len) == RR_OK);
	CHECK(rr_server_snapshot_load(srv[joiner], RR_GROUP_DEFAULT_ID, index + 1, term, members,
	                              RR_CONSENSUS_MEMBERS_MAX, &count) == RR_ERR_CONFLICT);
	CHECK(staging_gone() == 0 && rr_server_checkpoint_index(srv[joiner], RR_GROUP_DEFAULT_ID) == 0);

	/* clear drops a stream in progress. */
	CHECK(rr_server_snapshot_store(srv[joiner], RR_GROUP_DEFAULT_ID, index, 0, good, 100, false) ==
	      RR_OK);

	rr_path_kind_t kind;

	rr_server_snapshot_clear(srv[joiner], 7);
	CHECK(rr_path_kind(JOIN_STAGING, &kind) == RR_OK);
	CHECK(rr_path_kind(JOIN_TOPICS_STAGING, &kind) == RR_OK && kind == RR_PATH_DIR);
	rr_server_snapshot_clear(srv[joiner], RR_GROUP_DEFAULT_ID);
	CHECK(staging_gone() == 0);
	return 0;
}

/* The log is compacted, so a new node cannot get it: it takes a snapshot, then follows the log. */
static int test_join_snapshot(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t topic_id = 0;
	size_t count = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);

	for (uint8_t k = 1; k <= 60; k++) {
		CHECK(commit_msg(leader, topic_id, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(wait_for(log_cut, leader, 0, 15000) == 0);

	CHECK(join_cut_default(true) == 0);
	CHECK(join_refusals(leader, 3) == 0);
	rr_server_test_cut_group(srv[3], RR_GROUP_DEFAULT_ID, false);

	uint64_t end = now_ms() + rrt_ms(60000);
	uint32_t id4 = 0;

	/* The joiner votes in the cluster group before its data group snapshot is installed. */
	while (now_ms() < end && (voting_of(leader, node_id_of(3), &count) != 1 ||
	                          rr_server_topic_find(srv[3], "orders", &id4) != RR_OK)) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(leader, node_id_of(3), &count) == 1);

	/* The joiner has the topic with the same id, and it follows new entries. */
	CHECK(rr_server_topic_find(srv[3], "orders", &id4) == RR_OK && id4 == topic_id);
	CHECK(first_log_index(3) > 1);
	CHECK(commit_msg(leader, topic_id, 100, 100, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	return 0;
}

static int test_cursors(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;

	/* A follower acks. Only that node knows it until the flush reaches the leader and the log. */
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 3) == RR_OK);
	rr_server_cursor_get(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, &g, &v);
	CHECK(g == 0 && v == 3);
	rr_server_cursor_get(srv[f2], RR_GROUP_DEFAULT_ID, 1, "billing", 0, &g, &v);
	CHECK(g == 0 && v == 0);
	CHECK(wait_cursor(1, "billing", 0, 3, 15000) == 0);

	/* The leader acks for itself. A lower ack of the same generation changes nothing. */
	CHECK(rr_server_cursor_ack(srv[leader], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 5) == RR_OK);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 2) == RR_OK);
	CHECK(wait_cursor(1, "billing", 0, 5, 15000) == 0);

	/* A higher generation replaces the cursor, even with a lower value. */
	CHECK(rr_server_cursor_ack(srv[f2], RR_GROUP_DEFAULT_ID, 1, "billing", 1, 1) == RR_OK);
	CHECK(wait_cursor(1, "billing", 1, 1, 15000) == 0);

	/* An ack of the old generation is refused at once, and one that is in flight is dropped. */
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 4) ==
	      RR_ERR_CONFLICT);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 1, 4) == RR_OK);
	CHECK(wait_cursor(1, "billing", 1, 4, 15000) == 0);

	/* A second subscription is its own row. */
	CHECK(rr_server_cursor_ack(srv[f2], RR_GROUP_DEFAULT_ID, 1, "audit", 0, 2) == RR_OK);
	CHECK(wait_cursor(1, "audit", 0, 2, 15000) == 0);
	CHECK(wait_cursor(1, "billing", 1, 4, 15000) == 0);

	/* A bad ack is refused on the node. */
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 9, "billing", 0, 1) ==
	      RR_ERR_NOT_FOUND);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 1, 6) == RR_ERR_INVALID);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "bad name", 1, 1) ==
	      RR_ERR_INVALID);

	/* Lose the leader: an ack on a follower reaches the new leader. */
	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;

	int nl = -1;

	CHECK(wait_leader(&nl) == 0 && nl != leader);

	int other = nl == f1 ? f2 : f1;

	CHECK(rr_server_cursor_ack(srv[other], RR_GROUP_DEFAULT_ID, 1, "billing", 1, 5) == RR_OK);
	CHECK(wait_cursor(1, "billing", 1, 5, 20000) == 0);

	/* The old leader comes back and learns the cursor from the log. */
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	CHECK(wait_cursor(1, "billing", 1, 5, 20000) == 0);
	CHECK(wait_cursor(1, "audit", 0, 2, 20000) == 0);
	return 0;
}

/* An ack that no leader has seen survives a restart of the node that took it. */
static int test_local_cursor_restart(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;

	/* No tick between the ack and the loss of the other nodes: the flush never leaves f1. */
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 3) == RR_OK);
	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	rr_server_destroy(srv[f2]);
	srv[f2] = NULL;
	rr_server_destroy(srv[f1]);
	srv[f1] = NULL;

	CHECK(rr_server_create(&cfgs[f1], &srv[f1]) == RR_OK);
	rr_server_cursor_get(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 1, &g, &v);
	CHECK(g == 0 && v == 0);
	rr_server_cursor_get(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, &g, &v);
	CHECK(g == 0 && v == 3);
	return 0;
}

/* Tick only node i for ms. The other nodes read nothing and answer nothing. */
static int tick_one(int i, long ms)
{
	uint64_t end = now_ms() + (uint64_t) ms;

	/* On a held clock the node sees exactly ms, however long the steps take. */
	for (long n = 0; clock_held ? n < ms : now_ms() < end; n++) {
		step_stall();

		if (clock_held) {
			rr_server_test_clock_advance(1000);
		}

		CHECK(rr_server_tick(srv[i]) == RR_OK);
		sleep_ms(1);
	}

	return 0;
}

/*
 * A CURSOR_UPDATE that is dropped is sent again. The leader dies, a follower acks, and its flush
 * goes to a link that is down for many intervals. No node learns the cursor then. After the
 * election the cursor reaches the log.
 */
static int test_cursor_frame_dropped(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "billing", 0, 3) == RR_OK);

	/* About ten flush intervals, with f1 still sure that the dead node leads. */
	CHECK(tick_one(f1, 200) == 0);
	rr_server_cursor_get(srv[f2], RR_GROUP_DEFAULT_ID, 1, "billing", 0, &g, &v);
	CHECK(g == 0 && v == 0);

	/* The election happens and the sender sends the cursor again. */
	int nl = -1;

	CHECK(wait_leader(&nl) == 0 && nl != leader);
	CHECK(wait_cursor(1, "billing", 0, 3, 20000) == 0);

	/* The old leader comes back and learns it from the log. */
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	CHECK(wait_cursor(1, "billing", 0, 3, 20000) == 0);
	return 0;
}

/* Tick until every running node has this owner for the subscription (node 0: no owner). */
static int wait_owner(uint32_t topic, const char *name, uint32_t node, uint64_t session, long ms)
{
	uint64_t end = guard_ms() + rrt_ms((uint64_t) ms);

	while (guard_ms() < end) {
		int all = 1;

		CHECK(step() == 0);

		for (int i = 0; i < SLOTS; i++) {
			uint32_t n = 0;
			uint64_t s = 0;

			if (srv[i] == NULL) {
				continue;
			}

			int has = rr_server_lease_owner(srv[i], RR_GROUP_DEFAULT_ID, topic, name, &n, &s);

			if (node == 0 ? has != 0 : (!has || n != node || s != session)) {
				all = 0;
			}
		}

		if (all) {
			return 0;
		}
	}

	return 1;
}

/* Tick until the leader holds this many consumers in memory. */
static int wait_standbys(size_t want, long ms)
{
	uint64_t end = guard_ms() + rrt_ms((uint64_t) ms);
	int leader = -1;

	while (guard_ms() < end) {
		CHECK(step() == 0);

		if (leader_count(&leader) == 1 &&
		    rr_server_lease_standbys(srv[leader], RR_GROUP_DEFAULT_ID) == want) {
			return 0;
		}
	}

	return 1;
}

static void tick_for(long ms)
{
	uint64_t end = now_ms() + (uint64_t) ms;

	/* On a held clock the servers see exactly ms, however long the steps take. */
	long n = 0;

	while ((clock_held ? n < ms : now_ms() < end) && step() == 0) {
		n++;
	}
}

/* 1 when node at sees a report of node of that leads the default group, with its term. */
static int report_leads(int at, int of, uint64_t *term)
{
	static rr_server_test_report_t r;

	if (rr_server_test_peer_report(srv[at], node_id_of(of), &r) != RR_OK) {
		return -1;
	}

	for (uint16_t i = 0; i < r.health.led_count; i++) {
		if (r.led[i].group_id == 1) {
			*term = r.led[i].term;
			return 1;
		}
	}

	return 0;
}

/* Every running node has a report of every other running node, and only leader's leads group 1. */
static int reports_agree(int leader, uint64_t *term)
{
	for (int at = 0; at < NODES; at++) {
		for (int of = 0; of < NODES; of++) {
			uint64_t t = 0;

			if (srv[at] == NULL || srv[of] == NULL || at == of) {
				continue;
			}

			int leads = report_leads(at, of, &t);

			if (leads < 0 || (leads == 1) != (of == leader)) {
				return 0;
			}

			if (leads == 1) {
				*term = t;
			}
		}
	}

	return 1;
}

/*
 * Each node sends its zone, tags, hosted groups and led groups. With the resend timer then set to
 * an hour, a new leader still reaches its peers: a change is sent at once. A node that leaves the
 * member list loses its report on every node.
 */
static int test_node_reports(void)
{
	static rr_server_test_report_t r;
	int leader = -1;
	int fresh = -1;
	uint64_t term = 0;
	uint64_t term2 = 0;
	uint64_t end = 0;
	rr_mem_stats_t before;
	rr_mem_stats_t after;

	rr_mem_get_stats(RR_MEM_NET, &before);
	place_labels = true;
	CHECK(start_all() == 0);
	place_labels = false;
	CHECK(wait_leader(&leader) == 0);
	end = now_ms() + rrt_ms(30000);

	while (!reports_agree(leader, &term)) {
		CHECK(now_ms() < end);
		tick_for(20);
	}

	CHECK(term > 0);

	for (int at = 0; at < NODES; at++) {
		for (int of = 0; of < NODES; of++) {
			char want[16] = "";

			if (at == of) {
				continue;
			}

			if (of > 0) {
				snprintf(want, sizeof(want), "zone-%d", of);
			}

			CHECK(rr_server_test_peer_report(srv[at], node_id_of(of), &r) == RR_OK);
			CHECK(r.stored == NODES - 1 && r.health.hosted == 1 &&
			      strcmp(r.health.zone, want) == 0);
			CHECK(r.health.tag_count == 1 && r.health.tags[0][0] == 't' &&
			      r.health.tags[0][2] == (char) ('0' + of));
		}
	}

	/* From here an unchanged report is not sent again, so only a change can carry the new leader.
	 */
	for (int i = 0; i < NODES; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(wait_leader(&fresh) == 0 && fresh != leader);
	end = now_ms() + rrt_ms(10000);

	while (!reports_agree(fresh, &term2) || term2 <= term) {
		CHECK(now_ms() < end);
		tick_for(20);
	}

	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_member_remove(srv[cl], node_id_of(leader)) == RR_OK);
	end = now_ms() + rrt_ms(30000);

	for (int at = 0; at < NODES; at++) {
		while (srv[at] != NULL &&
		       (rr_server_test_peer_report(srv[at], node_id_of(leader), &r) != RR_ERR_NOT_FOUND ||
		        r.stored != NODES - 2)) {
			CHECK(now_ms() < end);
			tick_for(20);
		}
	}

	/* Every report and link buffer is back once the nodes stop. */
	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_mem_get_stats(RR_MEM_NET, &after);
	CHECK(after.used_bytes == before.used_bytes);
	return 0;
}

/*
 * One active consumer for a subscription in the whole group. The oldest request gets the role. A
 * later one waits. When the owner leaves, its last ack reaches the log first, then the role moves
 * to the next one with the same generation and cursor. A new leader learns the consumers again from
 * the nodes.
 */
static int test_lease_handoff(void)
{
	int leader = -1;
	uint64_t last = 0;

	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t n2 = (uint32_t) node_id_of(f2);

	/* A bad request is refused on the node. */
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 9, "g", 101) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "bad name", 101) ==
	      RR_ERR_INVALID);
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0) == RR_ERR_INVALID);
	CHECK(rr_server_lease_release(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_ERR_NOT_FOUND);

	/* The first request gets the role, on every node, and the generation stays 0. */
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", n1, 101, 15000) == 0);
	CHECK(wait_cursor(1, "g", 0, 0, 15000) == 0);

	/* A second request waits: the owner stays. */
	CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_standbys(2, 15000) == 0);
	tick_for(300);
	CHECK(wait_owner(1, "g", n1, 101, 1000) == 0);

	/* The owner acks 3 and leaves. The ack reaches the log, then the role moves with the cursor. */
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0, 3) == RR_OK);
	CHECK(rr_server_lease_release(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", n2, 102, 15000) == 0);

	/* The generation does not change, so the order in the log is the only fence: the new owner's
	 * lease is applied after the ack. */
	uint32_t g = 0;
	uint64_t v = 0;

	rr_server_cursor_get(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 1, &g, &v);
	CHECK(g == 0 && v == 3);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	/* A request that comes while the role is taken waits behind it. */
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 103) == RR_OK);
	CHECK(wait_standbys(2, 15000) == 0);

	/* The leader dies. The new leader learns the consumers from the nodes, and the owner stays. */
	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;

	int nl = -1;

	CHECK(wait_leader(&nl) == 0 && nl != leader);
	CHECK(wait_standbys(2, 15000) == 0);
	CHECK(wait_owner(1, "g", n2, 102, 1000) == 0);

	/* The owner leaves: the waiting consumer gets the role, with the same generation and cursor. */
	CHECK(rr_server_lease_release(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_owner(1, "g", n1, 103, 15000) == 0);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	/* The last consumer leaves: the role is free. */
	CHECK(rr_server_lease_release(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 103) == RR_OK);
	CHECK(wait_owner(1, "g", 0, 0, 15000) == 0);
	CHECK(wait_standbys(0, 15000) == 0);
	return 0;
}

/*
 * An owner node dies. The leader drops its consumers after owner_timeout, then gives the role to
 * the next one with the fence flag: the generation goes up, so a late ack of the dead owner is
 * dropped.
 */
static int test_lease_owner_death(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	hold_clock();
	limit_owner_ms = 300;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t n2 = (uint32_t) node_id_of(f2);

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", n1, 101, 15000) == 0);
	CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_standbys(2, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0, 3) == RR_OK);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	/* The owner node dies: no release, no last flush. */
	rr_server_destroy(srv[f1]);
	srv[f1] = NULL;
	CHECK(wait_owner(1, "g", n2, 102, 15000) == 0);

	/* The forced hand-off bumped the generation and kept the cursor. */
	if (wait_cursor(1, "g", 1, 3, 15000) != 0) {
		rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g", 1, &g, &v);
		fprintf(stderr, "owner death: the leader's cursor is at gen %u, value %llu\n", (unsigned) g,
		        (unsigned long long) v);
		CHECK(0);
	}

	/* A late ack of the dead owner carries the old generation and is dropped. */
	rr_server_cursor_ack(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 0, 5);
	tick_for(300);
	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g", 1, &g, &v);
	CHECK(g == 1 && v == 3);
	rr_server_cursor_get(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 0, &g, &v);
	CHECK(g == 1 && v == 3);
	limit_owner_ms = 0;
	return 0;
}

/*
 * A cursor flush that comes due on the leader while its CURSOR entry is in flight stays due. The
 * leader's consensus frames are cut, so the entry of g1 cannot commit when the rows of g2 arrive.
 * Once it applies, g2 follows at once, not at the next periodic flush.
 */
static int test_cursor_flush_in_flight(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	hold_clock();
	flush_ms = 30000;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g1", 101) == RR_OK);
	CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g2", 102) == RR_OK);
	CHECK(wait_owner(1, "g1", (uint32_t) node_id_of(f1), 101, 15000) == 0);
	CHECK(wait_owner(1, "g2", (uint32_t) node_id_of(f2), 102, 15000) == 0);

	/* 50 ms each is far below the election timeout, so the leader keeps its role. */
	rr_server_test_cut_group(srv[leader], RR_GROUP_DEFAULT_ID, true);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g1", 0, 3) == RR_OK);
	CHECK(rr_server_lease_release(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g1", 101) == RR_OK);
	tick_for(50);
	CHECK(rr_server_cursor_ack(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g2", 0, 3) == RR_OK);
	CHECK(rr_server_lease_release(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g2", 102) == RR_OK);
	tick_for(50);
	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g1", 1, &g, &v);
	CHECK(g == 0 && v == 0);
	rr_server_test_cut_group(srv[leader], RR_GROUP_DEFAULT_ID, false);
	CHECK(wait_cursor(1, "g1", 0, 3, 15000) == 0);

	uint64_t start = guard_ms();
	int rc = wait_cursor(1, "g2", 0, 3, 60000);
	uint64_t took = guard_ms() - start;

	if (rc != 0 || took >= 5000) {
		fprintf(stderr, "in-flight flush: g2 came %llu ms after g1 (rc %d, interval %llu ms)\n",
		        (unsigned long long) took, rc, (unsigned long long) flush_ms);
		CHECK(0);
	}

	flush_ms = 0;
	return 0;
}

/*
 * The owner is the leader and it dies. A new leader is elected and starts with no memory of the
 * consumers. It learns the standby from its node, waits out the grace, then hands the role over
 * with the fence flag: the generation goes up and a late ack of the old generation is dropped.
 */
static int test_lease_leader_owner_death(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	hold_clock();
	limit_owner_ms = 300;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t nl_old = (uint32_t) node_id_of(leader);

	CHECK(rr_server_lease_request(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", nl_old, 101, 15000) == 0);
	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_standbys(2, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g", 0, 3) == RR_OK);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;

	int nl = -1;

	CHECK(wait_leader(&nl) == 0 && nl != leader);
	CHECK(wait_owner(1, "g", n1, 102, 15000) == 0);
	CHECK(wait_cursor(1, "g", 1, 3, 15000) == 0);

	/* A late ack of the dead owner carries the old generation and is dropped. */
	rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0, 5);
	tick_for(300);
	rr_server_cursor_get(srv[nl], RR_GROUP_DEFAULT_ID, 1, "g", 1, &g, &v);
	CHECK(g == 1 && v == 3);
	limit_owner_ms = 0;
	return 0;
}

/*
 * The only consumer's node dies and no standby waits. The leader clears the role with a fenced
 * RELEASE: the generation goes up, so the next consumer is not mixed up with the dead owner.
 */
static int test_lease_lone_owner_death(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	hold_clock();
	limit_owner_ms = 300;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t n2 = (uint32_t) node_id_of(f2);

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", n1, 101, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0, 3) == RR_OK);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	rr_server_destroy(srv[f1]);
	srv[f1] = NULL;
	CHECK(wait_owner(1, "g", 0, 0, 15000) == 0);
	CHECK(wait_cursor(1, "g", 1, 3, 15000) == 0);

	/* The next consumer takes a role that nobody holds: no second bump. */
	CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_owner(1, "g", n2, 102, 15000) == 0);
	tick_for(200);
	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "g", 1, &g, &v);

	if (g != 1 || v != 3) {
		fprintf(stderr, "lone owner death: the leader's cursor is at gen %u, value %llu\n",
		        (unsigned) g, (unsigned long long) v);
	}

	CHECK(g == 1 && v == 3);
	limit_owner_ms = 0;
	return 0;
}

/*
 * The owner node dies and the test thread stalls past owner_timeout, so the leader drops the dead
 * owner and the live standby in the same tick. The role is cleared and given again, and the dead
 * owner is still fenced.
 */
static int test_lease_stall_handoff(void)
{
	int leader = -1;
	uint64_t last = 0;

	hold_clock();
	limit_owner_ms = 300;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t n2 = (uint32_t) node_id_of(f2);

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", n1, 101, 15000) == 0);
	CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, "g", 102) == RR_OK);
	CHECK(wait_standbys(2, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 0, 3) == RR_OK);
	CHECK(wait_cursor(1, "g", 0, 3, 15000) == 0);

	rr_server_destroy(srv[f1]);
	srv[f1] = NULL;

	/* No node ticks: owner_timeout and its margin (340 ms) pass for the standby as well. */
	stall_for(450);
	CHECK(wait_owner(1, "g", n2, 102, 15000) == 0);
	CHECK(wait_cursor(1, "g", 1, 3, 15000) == 0);
	limit_owner_ms = 0;
	return 0;
}

#define RACE_STREAMS 5

/* Both nodes hold the same replicated cursor. Poll for it, then fill g and v. */
static int cursor_agreed(int a, int b, const char *name, uint32_t *g, uint64_t *v, long ms)
{
	uint64_t end = guard_ms() + rrt_ms((uint64_t) ms);

	while (guard_ms() < end) {
		uint32_t ga = 0;
		uint32_t gb = 0;
		uint64_t va = 0;
		uint64_t vb = 0;

		CHECK(step() == 0);
		rr_server_cursor_get(srv[a], RR_GROUP_DEFAULT_ID, 1, name, 1, &ga, &va);
		rr_server_cursor_get(srv[b], RR_GROUP_DEFAULT_ID, 1, name, 1, &gb, &vb);

		if (ga == gb && va == vb) {
			*g = ga;
			*v = va;
			return 0;
		}
	}

	return 1;
}

/*
 * A SEEK races the forced hand-off of a dead owner. Both entries expect generation 0 and only one
 * can win. Five streams get the SEEK at different times around the moment the leader drops the
 * owner, so both orders in the log happen. Either way the role ends on the standby and the cursor
 * is one of two states: the SEEK won and the retried hand-off fenced on top of it (generation 2,
 * value 1), or the hand-off won and the late SEEK was dropped (generation 1, value 3).
 */
static int test_lease_seek_race(void)
{
	char names[RACE_STREAMS][8];
	int seeked[RACE_STREAMS] = {0};
	int leader = -1;
	uint64_t last = 0;
	int seek_won = 0;

	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;
	uint32_t n1 = (uint32_t) node_id_of(f1);
	uint32_t n2 = (uint32_t) node_id_of(f2);

	for (int k = 0; k < RACE_STREAMS; k++) {
		snprintf(names[k], sizeof(names[k]), "g%d", k);
		CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, names[k], 101) == RR_OK);
		CHECK(wait_owner(1, names[k], n1, 101, 15000) == 0);
	}

	for (int k = 0; k < RACE_STREAMS; k++) {
		CHECK(rr_server_lease_request(srv[f2], RR_GROUP_DEFAULT_ID, 1, names[k], 102) == RR_OK);
	}

	CHECK(wait_standbys(2 * RACE_STREAMS, 15000) == 0);

	for (int k = 0; k < RACE_STREAMS; k++) {
		rr_status_t st = rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, 1, names[k], 0, 3);

		if (st != RR_OK) {
			fprintf(stderr, "seek race: the ack of stream %s has status %d\n", names[k], (int) st);
		}

		CHECK(st == RR_OK);
		CHECK(wait_cursor(1, names[k], 0, 3, 15000) == 0);
	}

	/* The short timeout starts here: a stall during the setup must not drop the live owner. */
	for (int i = 0; i < NODES; i++) {
		rr_server_test_owner_timeout(srv[i], 300);
	}

	/* The owner node dies. The leader drops it about owner_timeout plus the margin later. */
	rr_server_destroy(srv[f1]);
	srv[f1] = NULL;

	uint64_t end = guard_ms() + rrt_ms(15000);
	uint64_t t0 = clock_ms();
	int done = 0;

	while (!done && guard_ms() < end) {
		CHECK(step() == 0);
		done = 1;

		for (int k = 0; k < RACE_STREAMS; k++) {
			if (!seeked[k] && clock_ms() >= t0 + 200u + 40u * (uint64_t) k) {
				CHECK(rr_server_cursor_seek(srv[leader], RR_GROUP_DEFAULT_ID, 1, names[k], 0, 1) ==
				      RR_OK);
				seeked[k] = 1;
			}

			done = done && seeked[k];
		}
	}

	CHECK(done);

	for (int k = 0; k < RACE_STREAMS; k++) {
		uint32_t g = 0;
		uint64_t v = 0;

		CHECK(wait_owner(1, names[k], n2, 102, 15000) == 0);
		CHECK(cursor_agreed(leader, f2, names[k], &g, &v, 15000) == 0);

		/* Stays put: no entry is left that moves it again. */
		tick_for(200);
		CHECK(cursor_agreed(leader, f2, names[k], &g, &v, 15000) == 0);

		if (!((g == 2 && v == 1) || (g == 1 && v == 3))) {
			fprintf(stderr, "seek race: stream %s ended at gen %u, value %llu\n", names[k],
			        (unsigned) g, (unsigned long long) v);
		}

		CHECK((g == 2 && v == 1) || (g == 1 && v == 3));
		seek_won += g == 2 ? 1 : 0;
	}

	fprintf(stderr, "seek race: the SEEK won on %d of %d streams\n", seek_won, RACE_STREAMS);
	return 0;
}

/* An owner node that hears nothing from the leader for owner_timeout fences itself. */
static int test_lease_self_fence(void)
{
	int leader = -1;
	uint64_t last = 0;

	hold_clock();
	limit_owner_ms = 300;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(commit_msg(leader, 1, 1, 1, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	int f1 = (leader + 1) % NODES;

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, 1, "g", 101) == RR_OK);
	CHECK(wait_owner(1, "g", (uint32_t) node_id_of(f1), 101, 15000) == 0);
	CHECK(rr_server_lease_fenced(srv[f1], RR_GROUP_DEFAULT_ID) == 0);

	/* Only this node runs: the leader and the other follower say nothing. */
	watch_start();
	CHECK(tick_one(f1, 600) == 0);
	CHECK(rr_server_lease_fenced(srv[f1], RR_GROUP_DEFAULT_ID) == 1 &&
	      rr_server_lease_fenced(srv[f1], 7) == 0);
	CHECK(atomic_load(&watch_seen[3]) == 1);

	/* The group runs again and the node hears the leader: it is free to deliver. */
	uint64_t end = guard_ms() + rrt_ms(15000u);

	while (guard_ms() < end && rr_server_lease_fenced(srv[f1], RR_GROUP_DEFAULT_ID) != 0) {
		CHECK(step() == 0);
	}

	CHECK(rr_server_lease_fenced(srv[f1], RR_GROUP_DEFAULT_ID) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[4]) >= 1);
	limit_owner_ms = 0;
	return 0;
}

#define PREPARE_PRINCIPAL "spiffe://rr.test/client/a"

static int prepare_msg(int leader, uint32_t topic_id, uint8_t key, uint64_t seq, uint64_t *index)
{
	static const uint8_t value[1] = {9};
	uint8_t buf[256];
	rr_txn_msg_t m = {0};
	rr_txn_payload_t p = {0};
	size_t len = 0;

	m.topic_id = topic_id;
	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	p.producer_id = 1;
	p.txn_seq = seq;
	p.msgs = &m;
	p.msg_count = 1;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_server_prepare_encoded(srv[leader], RR_GROUP_DEFAULT_ID, PREPARE_PRINCIPAL, 1, seq, 1,
	                                buf + RR_TXN_PAYLOAD_FIXED_BYTES,
	                                len - RR_TXN_PAYLOAD_FIXED_BYTES, index) == RR_OK);
	return 0;
}

typedef struct count_ctx {
	const char *dir;
	uint64_t records;
	int bad;
} count_ctx_t;

static rr_status_t count_visit(const char *name, void *ctx)
{
	count_ctx_t *c = ctx;
	size_t len = strlen(name);
	char path[256];
	rr_segment_reader_t *r = NULL;
	rr_block_view_t v;
	bool got = true;

	if (len < 4 || strcmp(name + len - 4, ".prt") != 0) {
		return RR_OK;
	}

	snprintf(path, sizeof(path), "%s/%s", c->dir, name);

	if (rr_segment_reader_open(path, count_kek, &r) != RR_OK) {
		c->bad = 1;
		return RR_OK;
	}

	while (got && rr_segment_reader_next(r, &v, &got) == RR_OK) {
		if (got) {
			c->records += v.hdr.record_count;
		}
	}

	rr_segment_reader_close(r);
	return RR_OK;
}

/* The records in the segment files of every partition folder of a topic folder. */
static rr_status_t count_part_visit(const char *name, void *ctx)
{
	count_ctx_t *c = ctx;
	char pdir[256];

	snprintf(pdir, sizeof(pdir), "%s/%s", c->dir, name);

	count_ctx_t sub = {.dir = pdir};
	rr_status_t st = rr_dir_list(pdir, count_visit, &sub);

	c->records += sub.records;
	c->bad |= sub.bad;
	return st;
}

/* The records in the segment files of the topic "orders" on node i. */
static int node_records(int i, uint64_t *records)
{
	char dir[96];
	count_ctx_t c = {.dir = dir};

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/orders", i + 1);
	CHECK(rr_dir_list(dir, count_part_visit, &c) == RR_OK);
	CHECK(c.bad == 0);
	*records = c.records;
	return 0;
}

/*
 * Two prepared transactions survive the loss of the leader. The new leader decides them (commit
 * one, abort one), the old leader returns and applies both decisions from the log. Every node ends
 * with the same tables and the same one message.
 */
/* True when retention has deleted the oldest file of both partitions on this node. */
static int node_cut(int i)
{
	char dir[64];

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/orders", i + 1);

	for (uint32_t p = 0; p < 2; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		if (rr_segment_list(dir, p, &bases, &n) != RR_OK) {
			return 0;
		}

		int cut = n > 0 && bases[0] > 0;

		rr_free(bases);

		if (!cut) {
			return 0;
		}
	}

	return 1;
}

/* The leader proposes one DETACH. Every node applies it and deletes its own old files. */
static int test_retention(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	uint32_t id = 0;
	uint64_t last = 0;
	int leader = -1;

	retention_check_ms = 1000;

	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(!node_cut(i));
	}

	/* The commit time moves on, so the old files are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, id, 99, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (int round = 0; round < 150; round++) {
		int all = 1;

		tick_for(100);

		for (int i = 0; i < NODES; i++) {
			all = all && node_cut(i);
		}

		if (all) {
			retention_check_ms = 0;
			return 0;
		}
	}

	retention_check_ms = 0;
	CHECK(0);
	return 1;
}

/*
 * A node whose writers are held applies the DETACH but keeps its files: they go once its writers
 * wrote past the entry. A leader that holds its own cut proposes no other one meanwhile.
 */
static int retention_held(int hold_leader)
{
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	uint32_t id = 0;
	uint64_t last = 0;
	uint64_t records = 0;
	int leader = -1;

	retention_check_ms = 1000;

	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	/* Written and indexed before the hold: a file whose index job waits is never deleted. */
	CHECK(wait_applied(last, 15000) == 0);
	tick_for(500);

	int f = hold_leader ? leader : (leader + 1) % NODES;

	rr_server_test_writer_hold(srv[f], true);

	/* The commit time moves on, so the old files are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, id, 99, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	uint64_t cut_at = 0;

	for (int round = 0; round < 150 && cut_at == 0; round++) {
		tick_for(100);

		int others = 1;

		for (int i = 0; i < NODES; i++) {
			others = others && (i == f || node_cut(i));
		}

		uint64_t at = rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID);

		cut_at = (hold_leader ? at > last : others) ? at : 0;
	}

	CHECK(cut_at != 0);

	for (int round = 0;
	     round < 150 && rr_server_applied_index(srv[f], RR_GROUP_DEFAULT_ID) < cut_at; round++) {
		tick_for(100);
	}

	CHECK(rr_server_applied_index(srv[f], RR_GROUP_DEFAULT_ID) >= cut_at);
	CHECK(!node_cut(f));

	if (hold_leader) {
		tick_for(3000);
		CHECK(rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID) == cut_at);
	}

	rr_server_test_writer_hold(srv[f], false);

	int cut = 0;

	for (int round = 0; round < 150 && !cut; round++) {
		tick_for(100);
		cut = node_cut(f);
	}

	retention_check_ms = 0;
	CHECK(cut);
	CHECK(node_records(f, &records) == 0 && records > 0);
	return 0;
}

static int retention_follower_held(void)
{
	return retention_held(0);
}

static int retention_leader_held(void)
{
	return retention_held(1);
}

static rr_status_t nop_visit(const char *name, void *ctx)
{
	(void) name;
	(void) ctx;
	return RR_OK;
}

static int folder_gone(int i, const char *name)
{
	char dir[96];

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, name);
	return rr_dir_list(dir, nop_visit, NULL) != RR_OK;
}

/* Tick until every running node has deleted the folder of the topic. */
static int wait_folder_gone(const char *name, long ms)
{
	uint64_t end = now_ms() + rrt_ms((uint64_t) ms);

	while (now_ms() < end) {
		int all = 1;

		CHECK(tick_all() == 0);

		for (int i = 0; i < SLOTS; i++) {
			all = all && (srv[i] == NULL || folder_gone(i, name));
		}

		if (all) {
			return 0;
		}

		sleep_ms(1);
	}

	return 1;
}

static int topic_records(int i, const char *name, uint64_t *records)
{
	char dir[96];
	count_ctx_t c = {.dir = dir};

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, name);
	CHECK(rr_dir_list(dir, count_part_visit, &c) == RR_OK);
	CHECK(c.bad == 0);
	*records = c.records;
	return 0;
}

/*
 * The leader proposes one TOPIC_DROP. Every node deletes the topic, its files, its cursor rows and
 * its prepared transaction. A node that was down catches up. The id is never used again, and a
 * restart does not bring the topic back.
 */
static int test_topic_drop(void)
{
	int leader = -1;
	int down = -1;
	uint64_t last = 0;
	uint64_t prep = 0;
	uint64_t drop = 0;
	uint64_t unused = 0;
	uint32_t orders = 0;
	uint32_t keep = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(create_topic("keep", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &orders) == RR_OK && orders == 1);
	CHECK(rr_server_topic_find(srv[leader], "keep", &keep) == RR_OK && keep == 2);

	for (uint8_t k = 0; k < 3; k++) {
		CHECK(commit_msg(leader, orders, k, 100u + k, &last) == 0);
	}

	for (uint8_t k = 0; k < 2; k++) {
		CHECK(commit_msg(leader, keep, (uint8_t) (10 + k), 200u + k, &last) == 0);
	}

	CHECK(prepare_msg(leader, orders, 50, 300, &prep) == 0);
	last = prep > last ? prep : last;
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[leader], RR_GROUP_DEFAULT_ID, orders, "sub", 0, 2) == RR_OK);
	CHECK(wait_cursor(orders, "sub", 0, 2, 15000) == 0);

	/* The dry run reports the impact and changes nothing. */
	rr_server_drop_impact_t im;
	int cl = cluster_leader();

	CHECK(cl >= 0);
	down = bystander(leader, cl);

	CHECK(rr_server_topic_drop_impact(srv[leader], "orders", &im) == RR_OK);
	CHECK(im.topic_id == orders && im.partitions == 2 && im.messages == 3 && im.bytes > 0);
	CHECK(im.acl_rules == 0 && im.subscriptions == 0 && im.cursors == 1);
	CHECK(im.staged_txns == 0 && im.prepared_txns == 1);
	CHECK(rr_server_topic_drop_impact(srv[leader], "keep", &im) == RR_OK && im.messages == 2);
	CHECK(im.cursors == 0 && im.prepared_txns == 0);
	CHECK(rr_server_topic_drop_impact(srv[leader], "nothing", &im) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_topic_drop_impact(srv[leader], "bad/name", &im) == RR_ERR_INVALID);
	CHECK(rr_server_topic_drop_impact(srv[down], "orders", &im) == RR_ERR_DENIED);
	CHECK(rr_server_topic_find(srv[leader], "orders", &g) == RR_OK && g == orders);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;

	CHECK(rr_server_topic_drop(srv[cl], "orders", &drop) == RR_OK);
	CHECK(rr_server_topic_drop(srv[cl], "keep", &unused) == RR_ERR_TIMEOUT);
	CHECK(rr_server_topic_drop_impact(srv[cl], "orders", &im) == RR_ERR_TIMEOUT);
	CHECK(wait_topic(orders, &drop) == 0);
	CHECK(wait_folder_gone("orders", 15000) == 0);

	CHECK(rr_server_topic_drop(srv[cl], "orders", &unused) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_topic_drop(srv[cl], "bad/name", &unused) == RR_ERR_INVALID);
	CHECK(rr_server_topic_find(srv[leader], "orders", &g) == RR_ERR_NOT_FOUND);

	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, orders, "sub", 1, &g, &v);
	CHECK(v == 0);

	/* The other topic is untouched. */
	for (int i = 0; i < NODES; i++) {
		if (srv[i] != NULL) {
			uint64_t records = 0;

			CHECK(topic_records(i, "keep", &records) == 0 && records == 2);
		}
	}

	/* The node that was down gets the entry from the log and deletes its files too. */
	CHECK(!folder_gone(down, "orders"));
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(drop, 20000) == 0);
	CHECK(wait_folder_gone("orders", 15000) == 0);
	CHECK(!rr_server_is_leader(srv[down], RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_topic_drop(srv[down], "keep", &unused) == RR_ERR_DENIED);

	/* The id is never used again: the same name gets a new one. */
	CHECK(create_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(all_have_topic("orders", 3) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < NODES; i++) {
		char dir[96];
		rr_meta_t m;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);
		CHECK(rr_meta_load(dir, 1, &m) == RR_OK);
		CHECK(m.topic_count == 2 && m.topic_id_hwm == 3);
		CHECK(m.prepared_count == 0 && m.decided_count == 1);
		CHECK(m.decided[0].index == prep && m.decided[0].outcome == RR_TXN_OUTCOME_ABORTED);
		rr_meta_free(&m);
	}

	/* A restart keeps the topic gone. */
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(all_have_topic("keep", 2) == 0);
	CHECK(all_have_topic("orders", 3) == 0);
	return 0;
}

static int test_topic_alter(void)
{
	rr_server_topic_spec_t spec = {.name = "orders",
	                               .partition_count = 2,
	                               .segment_bytes = 256,
	                               .max_message_bytes = 4096,
	                               .retention_ms = RR_SERVER_RETENTION_FOREVER};
	rr_server_alter_spec_t al = {.name = "orders", .expected_version = 1};
	rr_server_alter_impact_t im;
	uint32_t id = 0;
	uint64_t last = 0;
	uint64_t idx = 0;
	uint64_t again = 0;
	int leader = -1;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	tick_for(2100);
	CHECK(commit_msg(leader, id, 99, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int down = bystander(leader, cl);

	/* Bad requests. */
	al.mask = RR_SERVER_ALTER_RETENTION;
	al.retention_ms = 1000;
	CHECK(rr_server_topic_alter_impact(srv[down], &al, &im) == RR_ERR_DENIED);
	CHECK(rr_server_topic_alter(srv[down], &al, &idx) == RR_ERR_DENIED);
	al.name = "nothing";
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_ERR_NOT_FOUND);
	al.name = "bad/name";
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_ERR_INVALID);
	al.name = "orders";
	al.mask = 0;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_ERR_INVALID);
	al.mask = RR_SERVER_ALTER_SEGMENT;
	al.segment_bytes = 255;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_ERR_INVALID);
	CHECK(rr_server_topic_alter(srv[cl], &al, &idx) == RR_ERR_INVALID && idx == 0);
	al.mask = RR_SERVER_ALTER_RETENTION;
	al.expected_version = 2;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_ERR_CONFLICT);
	CHECK(rr_server_topic_alter(srv[cl], &al, &idx) == RR_ERR_CONFLICT && idx == 0);
	al.expected_version = 1;

	/* A retention cut shows what the next pass would remove. Nothing changes. */
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK);
	CHECK(im.topic_id == id && im.settings_version == 1);
	CHECK(im.changed == RR_SERVER_ALTER_RETENTION && im.reductions == RR_SERVER_ALTER_RETENTION);
	CHECK(im.old_retention_ms == 0 && im.new_retention_ms == 1000);
	CHECK(im.detach_files > 0 && im.detach_bytes > 0 && im.detach_messages > 0);

	al.retention_ms = 1000000000ull;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK);
	CHECK(im.reductions == RR_SERVER_ALTER_RETENTION && im.detach_files == 0);
	CHECK(im.detach_bytes == 0 && im.detach_messages == 0);

	/* A reduction needs the confirmation. */
	CHECK(rr_server_topic_alter(srv[cl], &al, &idx) == RR_ERR_CONFIRM && idx == 0);

	/* Raising values needs none. One entry, one version. */
	al.mask = RR_SERVER_ALTER_MAX_MESSAGE | RR_SERVER_ALTER_SEGMENT;
	al.max_message_bytes = 8192;
	al.segment_bytes = 1u << 20;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK && im.reductions == 0);
	CHECK(im.changed == (RR_SERVER_ALTER_MAX_MESSAGE | RR_SERVER_ALTER_SEGMENT));
	CHECK(rr_server_topic_alter(srv[cl], &al, &idx) == RR_OK && idx > 0);
	CHECK(rr_server_topic_alter(srv[cl], &al, &again) == RR_ERR_TIMEOUT);
	CHECK(wait_topic(id, &idx) == 0);

	/* The same values again change nothing and propose nothing. */
	al.expected_version = 2;
	CHECK(rr_server_topic_alter(srv[cl], &al, &again) == RR_OK && again == 0);
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK && im.changed == 0);
	CHECK(im.settings_version == 2 && im.old_max_message_bytes == 8192);

	/* A node that is down gets the confirmed reductions from the log. */
	rr_server_destroy(srv[down]);
	srv[down] = NULL;

	al.mask = RR_SERVER_ALTER_RETENTION | RR_SERVER_ALTER_MAX_MESSAGE;
	al.retention_ms = 600000;
	al.max_message_bytes = 2048;
	al.confirm_reduction = true;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK);
	CHECK(im.reductions == (RR_SERVER_ALTER_RETENTION | RR_SERVER_ALTER_MAX_MESSAGE));
	CHECK(rr_server_topic_alter(srv[cl], &al, &idx) == RR_OK && idx > 0);
	CHECK(wait_topic(id, &idx) == 0);
	CHECK(rr_server_topic_alter(srv[cl], &al, &again) == RR_ERR_CONFLICT);

	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(idx, 20000) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < NODES; i++) {
		char dir[96];
		rr_meta_t m;
		rr_topic_def_t def;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);
		CHECK(rr_meta_load(dir, 1, &m) == RR_OK && m.topic_count == 1);
		CHECK(rr_meta_topic_def(&m.topics[0], &def));
		CHECK(def.settings_version == 3 && def.retention_ms == 600000);
		CHECK(def.max_message_bytes == 2048 && def.segment_bytes == (1u << 20));
		CHECK(def.partition_count == 2);
		rr_meta_free(&m);
	}

	/* A restart keeps the settings. */
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	cl = cluster_leader();
	CHECK(cl >= 0);
	al.mask = RR_SERVER_ALTER_SEGMENT;
	al.segment_bytes = 1u << 21;
	al.expected_version = 3;
	al.confirm_reduction = false;
	CHECK(rr_server_topic_alter_impact(srv[cl], &al, &im) == RR_OK);
	CHECK(im.old_retention_ms == 600000 && im.old_max_message_bytes == 2048);
	return 0;
}

static int test_prepare_failover(void)
{
	int leader = -1;
	int old;
	uint64_t last = 0;
	uint64_t id_a = 0;
	uint64_t id_b = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(prepare_msg(leader, 1, 1, 1, &id_a) == 0);
	CHECK(prepare_msg(leader, 1, 2, 2, &id_b) == 0);
	last = id_b;
	CHECK(wait_applied(last, 15000) == 0);

	/* Nothing is written for a prepared transaction. */
	for (int i = 0; i < NODES; i++) {
		uint64_t records = 1;

		CHECK(node_records(i, &records) == 0 && records == 0);
	}

	old = leader;
	rr_server_destroy(srv[old]);
	srv[old] = NULL;
	CHECK(wait_leader(&leader) == 0 && leader != old);
	CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, true, id_a, 2, 3, &last) == RR_OK);
	CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, false, id_b, 2, 4, &last) == RR_OK);
	CHECK(wait_applied(last, 15000) == 0);

	CHECK(rr_server_create(&cfgs[old], &srv[old]) == RR_OK);
	CHECK(commit_n(leader, 300, 1, &last) == 0);
	CHECK(wait_applied(last, 20000) == 0);
	CHECK(!rr_server_is_leader(srv[old], RR_GROUP_DEFAULT_ID));

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < NODES; i++) {
		char dir[96];
		rr_meta_t m;
		uint64_t records = 0;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);
		CHECK(rr_meta_load(dir, 1, &m) == RR_OK);
		CHECK(m.prepared_count == 0 && m.decided_count == 2);
		CHECK(m.decided[0].index == id_a && m.decided[0].outcome == RR_TXN_OUTCOME_COMMITTED);
		CHECK(m.decided[1].index == id_b && m.decided[1].outcome == RR_TXN_OUTCOME_ABORTED);
		rr_meta_free(&m);
		CHECK(node_records(i, &records) == 0 && records == 1);
	}

	return 0;
}

static int blob_exists(int node, uint32_t topic_id)
{
	char path[160];
	rr_file_t f;

	snprintf(path, sizeof(path), ROOT "/n%d/groups/1/extensions/test_leader/topics/%u/state.ext",
	         node + 1, (unsigned) topic_id);

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return 0;
	}

	rr_file_close(&f);
	return 1;
}

/* Every running node has, or lacks, the blob file of the topic. */
static int blob_on_running(uint32_t topic_id, int want)
{
	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL) {
			CHECK(blob_exists(i, topic_id) == want);
		}
	}

	return 0;
}

typedef int (*count_fn)(int);

/* Counters of the test extension: 34 calls of on_topic_ext_changed, 35 flags, 37 versions. */
static int ext_counter(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) != RR_OK) {
		return -1000;
	}

	return ((count_fn) fn)(which);
}

/* An extension change goes through the log: every node agrees, also one that was down. */
static int test_topic_ext(void)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 2};
	rr_server_ext_spec_t es = {.name = "orders", .expected_version = 1};
	rr_server_ext_impact_t im;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs;
	uint32_t id = 0;
	uint64_t last = 0;
	uint64_t idx = 0;
	int leader = -1;
	int down;

	rr_dl_t dl;

	xs.path = EXT_LEADER;
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);

	const int calls = ext_counter(&dl, 34);

	/* Create with the extension is one entry. It writes no blob file: only TOPIC_EXT does. */
	spec.extensions[0] = "test_leader";
	spec.extension_count = 1;
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(blob_on_running(id, 0) == 0);

	/* Every node tells the extension once: enabled, no blob, versions 0 to 1. */
	CHECK(ext_counter(&dl, 34) == calls + NODES);
	CHECK(ext_counter(&dl, 35) == 2 && ext_counter(&dl, 37) == 1);

	/* Only the leader proposes. */
	es.disable[0] = "test_leader";
	es.disable_count = 1;

	int cl = cluster_leader();

	CHECK(cl >= 0);
	down = bystander(leader, cl);
	CHECK(rr_server_topic_ext(srv[down], &es, &idx) == RR_ERR_DENIED);

	/* Disable (version 2) while a node is down: it gets the entry from the log. */
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(rr_server_topic_ext_impact(srv[cl], &es, &im) == RR_OK && im.removed == 1);
	CHECK(change_ext(&es, id, &idx) == 0);

	/* The two nodes that run tell the extension that it left: was enabled, versions 1 to 2. */
	CHECK(ext_counter(&dl, 34) == calls + NODES + (NODES - 1));
	CHECK(ext_counter(&dl, 35) == 1 && ext_counter(&dl, 37) == 102);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(idx, 20000) == 0);
	CHECK(blob_on_running(id, 0) == 0);

	/* Enable (version 3) while the node is down: the node writes its blob file when it returns. */
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	es.expected_version = 2;
	es.disable_count = 0;
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	es.force = true;
	CHECK(change_ext(&es, id, &idx) == 0);
	es.force = false;
	CHECK(blob_on_running(id, 1) == 0);
	CHECK(blob_exists(down, id) == 0);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(idx, 20000) == 0);
	CHECK(blob_on_running(id, 1) == 0);

	/* Disable (version 4) while the node is down: its blob file goes when it returns. */
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	es.expected_version = 3;
	es.enable_count = 0;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	CHECK(change_ext(&es, id, &idx) == 0);
	CHECK(blob_on_running(id, 0) == 0);
	CHECK(blob_exists(down, id) == 1);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(idx, 20000) == 0);
	CHECK(blob_on_running(id, 0) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < NODES; i++) {
		char dir[96];
		rr_meta_t m;
		rr_topic_def_t def;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);
		CHECK(rr_meta_load(dir, 1, &m) == RR_OK && m.topic_count == 1);
		CHECK(rr_meta_topic_def(&m.topics[0], &def));
		CHECK(def.ext_version == 4 && def.ext_count == 0);
		rr_meta_free(&m);
	}

	rr_ext_unload(ext);
	rr_dl_close(&dl);
	return 0;
}

static int transfer_group(uint32_t id, const char *name, int to);
static int group_info(int i, const char *name, rr_net_group_info_t *out);
static int member_flags(const rr_net_group_info_t *g, int x);
static int transfer_default(int to);
static int wait_ext_known(int at, const char *name);

/* Nodes report their loaded extensions to the cluster leader. A silent node ages out. */
static int test_ext_loaded(void)
{
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs;
	int leader = -1;
	int cl = -1;

	xs.path = EXT_LEADER;
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0 && wait_cluster_leader(&cl) == 0);

	for (int t = 0; t < 200; t++) {
		int known = 0;

		for (int i = 0; i < NODES; i++) {
			known += rr_server_ext_node_state(srv[cl], node_id_of(i), "test_leader") == 1;
		}

		if (known == NODES) {
			break;
		}

		tick_for(50);
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_ext_node_state(srv[cl], node_id_of(i), "test_leader") == 1);
		CHECK(rr_server_ext_node_state(srv[cl], node_id_of(i), "nosuch") == 0);
	}

	/* Only the cluster leader holds reports: the leader of the default group gets none. */
	int other = (cl + 1) % NODES;
	int down = bystander(cl, other);

	CHECK(transfer_default(other) == 0);
	tick_for(2500);
	CHECK(cluster_leader() == cl);
	CHECK(rr_server_ext_node_state(srv[other], node_id_of(down), "test_leader") == -1);
	CHECK(rr_server_ext_node_state(srv[down], node_id_of(other), "test_leader") == -1);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	tick_for(3500);
	CHECK(rr_server_ext_node_state(srv[cl], node_id_of(down), "test_leader") == -1);
	CHECK(rr_server_ext_node_state(srv[cl], node_id_of(other), "test_leader") == 1);

	/* A report in a data group is dropped. The same report in group 0 is kept. */
	rr_net_peers_t *rogue = NULL;
	rr_net_ext_names_t names = {.count = 1};
	uint8_t body[RR_NET_EXT_LOADED_MAX_BYTES];
	size_t len = 0;

	snprintf(names.name[0], sizeof(names.name[0]), "test_leader");
	CHECK(rr_net_ext_loaded_encode(&names, body, &len) == RR_OK);
	CHECK(stand_in(down, &rogue) == 0);

	for (uint32_t group = 1; group <= 1; group--) {
		for (int t = 0; t < 75; t++) {
			CHECK(rr_net_peers_send_aux(rogue, group, node_id_of(cl), RR_NET_FRAME_EXT_LOADED, body,
			                            len) == RR_OK);
			tick_for(20);
		}

		CHECK(cluster_leader() == cl);
		CHECK(rr_server_ext_node_state(srv[cl], node_id_of(down), "test_leader") ==
		      (group == 0 ? 1 : -1));
	}

	rr_net_peers_stop(rogue);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	return 0;
}

/* Every node reports its health to every peer. A silent node ages out. */
static int test_node_health(void)
{
	int leader = -1;
	int other;
	int down;
	uint8_t state = 9;
	uint32_t reasons = 9;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);

	for (int t = 0; t < 400; t++) {
		int known = 0;

		for (int n = 0; n < NODES; n++) {
			for (int i = 0; i < NODES; i++) {
				known += rr_server_node_health(srv[n], node_id_of(i), &state, &reasons) == 1;
			}
		}

		if (known == NODES * NODES) {
			break;
		}

		tick_for(50);
	}

	for (int n = 0; n < NODES; n++) {
		for (int i = 0; i < NODES; i++) {
			state = 9;
			reasons = 9;
			CHECK(rr_server_node_health(srv[n], node_id_of(i), &state, &reasons) == 1);
			CHECK(state == RR_NET_HEALTH_STATE_OK && reasons == 0);
		}
	}

	down = (leader + 1) % NODES;
	other = (leader + 2) % NODES;
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	tick_for(15500);

	/* The leader and the other follower both lose the report of the stopped node. */
	CHECK(rr_server_node_health(srv[leader], node_id_of(down), &state, &reasons) == 0);
	CHECK(rr_server_node_health(srv[other], node_id_of(down), &state, &reasons) == 0);
	CHECK(rr_server_node_health(srv[other], node_id_of(leader), &state, &reasons) == 1);
	CHECK(rr_server_node_health(srv[leader], node_id_of(other), &state, &reasons) == 1);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	return 0;
}

/* A member that is not known blocks an enable and a create with an extension, unless forced. */
static int test_ext_precheck(void)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 2};
	rr_server_ext_spec_t es = {.name = "orders", .expected_version = 1};
	rr_server_ext_impact_t im;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs;
	uint32_t id = 0;
	uint32_t bills = 0;
	uint64_t idx = 0;
	int leader = -1;
	int down;

	xs.path = EXT_LEADER;
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	for (int t = 0; t < 200; t++) {
		int known = 0;

		for (int i = 0; i < NODES; i++) {
			known += rr_server_ext_node_state(srv[cl], node_id_of(i), "test_leader") == 1;
		}

		if (known == NODES) {
			break;
		}

		tick_for(50);
	}

	/* Every member reports the extension: the enable is allowed. */
	CHECK(new_topic(&spec, &id, &idx) == 0);
	CHECK(wait_applied(idx, 15000) == 0);
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	CHECK(change_ext(&es, id, &idx) == 0);

	/* One member is silent for 3 s and becomes unknown. */
	down = bystander(leader, cl);
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	tick_for(3500);

	/* A name that is already enabled needs no check. */
	es.expected_version = 2;
	CHECK(rr_server_topic_ext(srv[cl], &es, &idx) == RR_OK && idx == 0);

	spec.name = "bills";
	spec.extensions[0] = "test_leader";
	spec.extension_count = 1;
	CHECK(rr_server_topic_create(srv[cluster_leader()], &spec, &bills, &idx) == RR_ERR_EXT_MISSING);
	CHECK(rr_server_topic_find(srv[leader], "bills", &bills) == RR_ERR_NOT_FOUND);
	spec.force = true;
	CHECK(new_topic(&spec, &bills, &idx) == 0);
	CHECK(wait_applied(idx, 15000) == 0);

	/* Disable needs no check. Enable again is refused, and forced it goes through. */
	es.enable_count = 0;
	es.disable[0] = "test_leader";
	es.disable_count = 1;
	CHECK(change_ext(&es, id, &idx) == 0);
	es.expected_version = 3;
	es.disable_count = 0;
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	CHECK(rr_server_topic_ext_impact(srv[cl], &es, &im) == RR_ERR_EXT_MISSING);
	CHECK(rr_server_topic_ext(srv[cl], &es, &idx) == RR_ERR_EXT_MISSING && idx == 0);
	es.force = true;
	CHECK(change_ext(&es, id, &idx) == 0);

	/* The member that was silent catches up from the log. */
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	CHECK(wait_applied(idx, 20000) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	return 0;
}

/* As the stopped node v, report the names to cluster leader at until it holds the report. */
static int report_as(int v, int at, const char *name, int want)
{
	rr_net_peers_t *rogue = NULL;
	rr_net_ext_names_t names = {.count = name != NULL};
	uint8_t body[RR_NET_EXT_LOADED_MAX_BYTES];
	size_t len = 0;
	uint64_t end = now_ms() + rrt_ms(20000);

	if (name != NULL) {
		snprintf(names.name[0], sizeof(names.name[0]), "%s", name);
	}

	CHECK(rr_net_ext_loaded_encode(&names, body, &len) == RR_OK);
	CHECK(stand_in(v, &rogue) == 0);

	while (rr_server_ext_node_state(srv[at], node_id_of(v), "test_leader") != want) {
		CHECK(now_ms() < end);
		CHECK(rr_net_peers_send_aux(rogue, RR_GROUP_CLUSTER_ID, node_id_of(at),
		                            RR_NET_FRAME_EXT_LOADED, body, len) == RR_OK);
		tick_for(20);
	}

	rr_net_peers_stop(rogue);
	return 0;
}

/* A new cluster leader answers busy for a node that has not reported yet, for 3 s. */
static int test_ext_new_leader(void)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_ext_spec_t es = {.name = "orders", .expected_version = 1};
	rr_server_ext_impact_t im;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs;
	uint32_t id = 0;
	uint64_t idx = 0;
	uint64_t led = 0;
	uint64_t now = 0;
	int leader = -1;

	xs.path = EXT_LEADER;
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0 && wait_ext_known(cl, "test_leader") == 0);
	CHECK(new_topic(&spec, &id, &idx) == 0);

	int to = (cl + 1) % NODES;
	int down = bystander(cl, to);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, to) == 0);
	CHECK(rr_server_test_clock_us(&led) == RR_OK);

	/* The stopped node has not reported to the new leader: an enable or a create is busy. */
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	CHECK(rr_server_topic_ext_impact(srv[to], &es, &im) == RR_ERR_TIMEOUT);
	CHECK(rr_server_topic_ext(srv[to], &es, &idx) == RR_ERR_TIMEOUT && idx == 0);
	spec.name = "bills";
	spec.extensions[0] = "test_leader";
	spec.extension_count = 1;
	CHECK(rr_server_topic_create(srv[to], &spec, &id, &idx) == RR_ERR_TIMEOUT);

	/* A node known to lack it is missing at once, inside the 3 s. */
	CHECK(report_as(down, to, NULL, 0) == 0);
	CHECK(rr_server_test_clock_us(&now) == RR_OK);
	CHECK(!clock_held || now - led < 2500000);
	CHECK(rr_server_topic_ext(srv[to], &es, &idx) == RR_ERR_EXT_MISSING);

	/* Past 3 s a node with no report may be down: missing. */
	tick_for(3500);
	CHECK(cluster_leader() == to);
	CHECK(rr_server_ext_node_state(srv[to], node_id_of(down), "test_leader") == -1);
	CHECK(rr_server_topic_ext(srv[to], &es, &idx) == RR_ERR_EXT_MISSING);
	CHECK(rr_server_topic_create(srv[to], &spec, &id, &idx) == RR_ERR_EXT_MISSING);

	/* A report that has it lets the enable through. */
	CHECK(report_as(down, to, "test_leader", 1) == 0);
	CHECK(rr_server_topic_find(srv[to], "orders", &id) == RR_OK);
	CHECK(change_ext(&es, id, &idx) == 0);

	/* A node that leads again starts a new window. */
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, cl) == 0);
	CHECK(rr_server_topic_create(srv[cl], &spec, &id, &idx) == RR_ERR_TIMEOUT);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	return 0;
}

/* ---- J5: failures and state checks of the joiner snapshot ---- */

#define BIG_MAX (1u << 20)

static int read_all(const char *path, uint8_t *buf, size_t cap, size_t *len)
{
	rr_file_t f;
	uint64_t size = 0;
	size_t got = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK && size <= cap);
	CHECK(size == 0 || rr_file_pread(&f, buf, (size_t) size, 0, &got) == RR_OK);
	rr_file_close(&f);
	CHECK(got == size);
	*len = got;
	return 0;
}

/* The two files hold the same bytes. */
static int same_file(const char *a, const char *b)
{
	static uint8_t x[BIG_MAX];
	static uint8_t y[BIG_MAX];
	size_t lx = 0;
	size_t ly = 0;

	CHECK(read_all(a, x, sizeof(x), &lx) == 0);
	CHECK(read_all(b, y, sizeof(y), &ly) == 0);
	CHECK(lx == ly && memcmp(x, y, lx) == 0);
	return 0;
}

typedef struct cmp_ctx {
	const char *a;
	const char *b;
	int files;
	int bad;
} cmp_ctx_t;

static rr_status_t cmp_visit(const char *name, void *ctx)
{
	cmp_ctx_t *c = ctx;
	size_t len = strlen(name);
	char pa[256];
	char pb[256];

	if (len < 4 || strcmp(name + len - 4, ".prt") != 0) {
		return RR_OK;
	}

	snprintf(pa, sizeof(pa), "%s/%s", c->a, name);
	snprintf(pb, sizeof(pb), "%s/%s", c->b, name);
	c->files++;

	if (same_file(pa, pb) != 0) {
		c->bad = 1;
	}

	return RR_OK;
}

static rr_status_t file_count_visit(const char *name, void *ctx)
{
	size_t len = strlen(name);

	if (len >= 4 && strcmp(name + len - 4, ".prt") == 0) {
		(*(int *) ctx)++;
	}

	return RR_OK;
}

/* Every segment file of the topic is on both nodes with the same bytes, and nothing else is. */
static int same_topic_files(int a, int b, const char *topic)
{
	int total = 0;
	bool same = true;

	for (uint32_t p = 0; p < 2; p++) {
		char da[128];
		char db[128];
		cmp_ctx_t c = {.a = da, .b = db};
		int na = 0;
		int nb = 0;

		snprintf(da, sizeof(da), ROOT "/n%d/topics/1/%s/%05u", a + 1, topic, (unsigned) p);
		snprintf(db, sizeof(db), ROOT "/n%d/topics/1/%s/%05u", b + 1, topic, (unsigned) p);
		same = same && rr_dir_list(da, cmp_visit, &c) == RR_OK && c.bad == 0;
		same = same && rr_dir_list(da, file_count_visit, &na) == RR_OK;
		same = same && rr_dir_list(db, file_count_visit, &nb) == RR_OK && na == nb;
		total += c.files;
	}

	if (same && total > 2) {
		return 0;
	}

	/* Show where the copies part: each node's files and the saved checkpoint they replay from. */
	for (int k = 0; k < 2; k++) {
		int n = k == 0 ? a : b;
		char dir[128];
		rr_meta_t m;
		uint32_t id = 0;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", n + 1);
		fprintf(stderr, "node %d: applied %llu, checkpoint %llu, snapshot %llu\n", n + 1,
		        (unsigned long long) rr_server_applied_index(srv[n], RR_GROUP_DEFAULT_ID),
		        (unsigned long long) rr_server_checkpoint_index(srv[n], RR_GROUP_DEFAULT_ID),
		        (unsigned long long) rr_server_snapshot_index(srv[n], RR_GROUP_DEFAULT_ID));

		if (rr_meta_load(dir, RR_GROUP_DEFAULT_ID, &m) == RR_OK &&
		    rr_server_topic_find(srv[n], topic, &id) == RR_OK) {
			const rr_meta_topic_t *t = rr_meta_find_topic(&m, id);

			fprintf(stderr, "  meta.mta applied %llu\n", (unsigned long long) m.applied_index);

			for (uint32_t p = 0; t != NULL && p < t->partition_count; p++) {
				fprintf(stderr, "  partition %u: next offset %llu, recorded bytes %llu\n",
				        (unsigned) p, (unsigned long long) t->next_offsets[p],
				        (unsigned long long) t->active_bytes[p]);
			}
		}

		rr_meta_free(&m);

		for (uint32_t p = 0; p < 2; p++) {
			char pdir[128];
			uint64_t *bases = NULL;
			size_t count = 0;

			snprintf(pdir, sizeof(pdir), ROOT "/n%d/topics/1/%s", n + 1, topic);

			if (rr_segment_list(pdir, p, &bases, &count) != RR_OK) {
				continue;
			}

			for (size_t i = 0; i < count; i++) {
				char path[256];
				rr_file_t f;
				uint64_t size = 0;

				if (rr_segment_file_path(pdir, p, bases[i], path, sizeof(path)) == RR_OK &&
				    rr_file_open(path, RR_FILE_READ, &f) == RR_OK) {
					if (rr_file_size(&f, &size) != RR_OK) {
						size = 0;
					}

					rr_file_close(&f);
				}

				fprintf(stderr, "  partition %u file %llu: %llu bytes\n", (unsigned) p,
				        (unsigned long long) bases[i], (unsigned long long) size);
			}

			rr_free(bases);
		}
	}

	CHECK(same && total > 2);
	return 1;
}

static int same_blob(int a, int b, uint32_t topic_id)
{
	char pa[160];
	char pb[160];

	snprintf(pa, sizeof(pa), ROOT "/n%d/groups/1/extensions/test_leader/topics/%u/state.ext", a + 1,
	         (unsigned) topic_id);
	snprintf(pb, sizeof(pb), ROOT "/n%d/groups/1/extensions/test_leader/topics/%u/state.ext", b + 1,
	         (unsigned) topic_id);
	return same_file(pa, pb);
}

/* Tick until the three founders have applied the index; a node that is not yet a member waits. */
static int wait_founders(uint64_t index, long timeout_ms)
{
	uint64_t end = now_ms() + rrt_ms((uint64_t) timeout_ms);

	while (now_ms() < end) {
		int all = 1;

		CHECK(tick_all() == 0);

		for (int i = 0; i < NODES; i++) {
			if (rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID) < index) {
				all = 0;
			}
		}

		if (all) {
			return 0;
		}

		sleep_ms(1);
	}

	return 1;
}

static int new_ports(void)
{
	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	return 0;
}

/* Retention has deleted the oldest file of the partition on node i. */
static bool part_cut(int i, const char *topic, uint32_t part)
{
	char dir[64];
	uint64_t *bases = NULL;
	size_t n = 0;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, topic);

	bool cut = rr_segment_list(dir, part, &bases, &n) == RR_OK && n > 0 && bases[0] > 0;

	rr_free(bases);
	return cut;
}

/* The file with this base offset is among the files of the partition on node i. */
static bool part_has(int i, const char *topic, uint32_t part, uint64_t base)
{
	char dir[64];
	uint64_t *bases = NULL;
	size_t n = 0;
	bool has = false;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, topic);

	if (rr_segment_list(dir, part, &bases, &n) == RR_OK) {
		for (size_t k = 0; k < n; k++) {
			has = has || bases[k] == base;
		}
	}

	rr_free(bases);
	return has;
}

/*
 * Overwrite the first block header of file nth, counted from the oldest, of partition 0 of the
 * topic on node i. The file is sealed. *base is its base offset.
 */
static int damage_first_block(int i, const char *topic, size_t nth, uint64_t *base)
{
	uint8_t bad[RR_BLOCK_HEADER_BYTES];
	char dir[64];
	char path[RR_PATH_MAX];
	uint64_t *bases = NULL;
	uint64_t seq = 0;
	uint64_t ts = 0;
	size_t n = 0;
	bool has = false;
	rr_file_t f;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, topic);
	CHECK(rr_segment_list(dir, 0, &bases, &n) == RR_OK);

	bool sealed = n > nth + 1;

	*base = sealed ? bases[nth] : 0;
	rr_free(bases);
	CHECK(sealed && rr_segment_file_path(dir, 0, *base, path, sizeof(path)) == RR_OK);
	CHECK(rr_segment_first_block(path, &seq, &ts, &has) == RR_OK && has);
	memset(bad, 0xA5, sizeof(bad));
	CHECK(rr_file_open(path, RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, bad, sizeof(bad), RR_FILE_HEADER_BYTES) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_segment_first_block(path, &seq, &ts, &has) == RR_ERR_CORRUPT);
	return 0;
}

/* 1 when the node says that it is healthy. */
static int node_ok(int i)
{
	uint32_t reasons = 0;
	uint8_t state = 9;

	CHECK(rr_server_node_health(srv[i], node_id_of(i), &state, &reasons) == 1);

	if (state != RR_NET_HEALTH_STATE_OK) {
		fprintf(stderr, "node %d: health state %u, reasons %u\n", i + 1, (unsigned) state,
		        (unsigned) reasons);
	}

	return state == RR_NET_HEALTH_STATE_OK;
}

/*
 * A sealed file of partition 0 with a damaged first block does not stop the retention of its
 * topic: both partitions are cut, the damaged file goes once the file after it proves its age, and
 * the dry run of a shorter retention still answers.
 */
static int test_retention_damaged_file(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	rr_server_alter_spec_t al = {.name = "ledger",
	                             .expected_version = 1,
	                             .mask = RR_SERVER_ALTER_RETENTION,
	                             .retention_ms = 1000};
	rr_server_alter_impact_t im;
	uint32_t orders = 0;
	uint32_t audit = 0;
	uint32_t ledger = 0;
	uint64_t last = 0;
	uint64_t seq = 100;
	uint64_t bad = 0;
	uint64_t kept = 0;
	int leader = -1;

	retention_check_ms = 1000;
	CHECK(new_ports() == 0 && start_all() == 0);
	retention_check_ms = 0;
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &orders, &last) == 0);
	spec.name = "audit";
	CHECK(new_topic(&spec, &audit, &last) == 0);
	spec.name = "ledger";
	spec.retention_ms = RR_SERVER_RETENTION_FOREVER;
	CHECK(new_topic(&spec, &ledger, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, orders, k, seq++, &last) == 0);
		CHECK(commit_msg(leader, audit, k, seq++, &last) == 0);
		CHECK(commit_msg(leader, ledger, k, seq++, &last) == 0);
	}

	/* Written and indexed before the damage: only the retention reads the file after it. */
	CHECK(wait_applied(last, 15000) == 0);
	tick_for(500);
	CHECK(!part_cut(leader, "orders", 0) && !part_cut(leader, "orders", 1));
	CHECK(!part_cut(leader, "audit", 0) && !part_cut(leader, "audit", 1));
	CHECK(damage_first_block(leader, "orders", 1, &bad) == 0);
	CHECK(damage_first_block(leader, "ledger", 1, &kept) == 0);
	CHECK(node_ok(leader));

	/* The commit time moves on, so the old files of every topic are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, orders, 99, seq++, &last) == 0);
	CHECK(commit_msg(leader, audit, 99, seq++, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* The dry run of a shorter retention goes past the damaged file as the retention does. */
	CHECK(rr_server_topic_alter_impact(srv[leader], &al, &im) == RR_OK);
	CHECK(im.topic_id == ledger && im.detach_files > 1 && im.detach_messages > 0);

	/* The undamaged topic of the same age is cut, so the retention of this leader runs. */
	for (uint64_t end = now_ms() + rrt_ms(15000);
	     !part_cut(leader, "audit", 0) || !part_cut(leader, "audit", 1); tick_for(100)) {
		CHECK(now_ms() < end);
	}

	/* Several more retention checks. */
	bool cut = false;

	for (int round = 0; round < 50 && !cut; round++) {
		tick_for(100);
		CHECK(node_ok(leader));
		cut = part_cut(leader, "orders", 0) && part_cut(leader, "orders", 1) &&
		      !part_has(leader, "orders", 0, bad);
	}

	if (!cut) {
		fprintf(stderr, "orders: partition 0 cut %d, partition 1 cut %d, the damaged file %s\n",
		        (int) part_cut(leader, "orders", 0), (int) part_cut(leader, "orders", 1),
		        part_has(leader, "orders", 0, bad) ? "is still there" : "is gone");
	}

	CHECK(rr_server_is_leader(srv[leader], RR_GROUP_DEFAULT_ID));
	CHECK(cut);
	CHECK(part_has(leader, "ledger", 0, kept) && !part_cut(leader, "ledger", 0));
	return 0;
}

/* The count of files of the partition on node i. File nth: its base offset, has a first block. */
static int part_files(int i, const char *topic, uint32_t part, size_t nth, size_t *count,
                      uint64_t *base, bool *has)
{
	char dir[64];
	char path[RR_PATH_MAX];
	uint64_t *bases = NULL;
	uint64_t seq = 0;
	uint64_t ts = 0;

	*has = false;
	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/%s", i + 1, topic);
	CHECK(rr_segment_list(dir, part, &bases, count) == RR_OK);

	*base = nth < *count ? bases[nth] : 0;
	rr_free(bases);

	if (nth < *count) {
		CHECK(rr_segment_file_path(dir, part, *base, path, sizeof(path)) == RR_OK);
		CHECK(rr_segment_first_block(path, &seq, &ts, has) == RR_OK);
	}

	return 0;
}

/* The next key after key whose message goes to partition part of count. */
static uint8_t next_key_in(uint8_t key, uint32_t part, uint32_t count)
{
	uint8_t id[RR_IDEM_KEY_BYTES];

	do {
		key++;
		memset(id, key, sizeof(id));
	} while (rr_partition_for(id, count) != part);

	return key;
}

#define EDGE_RETENTION_MS 5000u
#define EDGE_GAP_MS 2500

/*
 * A damaged file that is the oldest of its partition goes with the next cut. A damaged file whose
 * next file is inside the retention stays, and the older files before it still go.
 */
static int test_retention_damaged_edges(void)
{
	rr_server_topic_spec_t spec = {.name = "orders",
	                               .partition_count = 2,
	                               .segment_bytes = 256,
	                               .retention_ms = EDGE_RETENTION_MS};
	uint32_t orders = 0;
	uint32_t audit = 0;
	uint64_t last = 0;
	uint64_t seq = 100;
	uint64_t old_end = 0;
	uint64_t new_start = 0;
	uint64_t now = 0;
	uint64_t first = 0;
	uint64_t stays = 0;
	uint64_t before = 0;
	uint64_t base = 0;
	size_t count = 0;
	uint8_t key = 99;
	bool has = false;
	int leader = -1;

	retention_check_ms = 500;
	CHECK(new_ports() == 0 && start_all() == 0);
	retention_check_ms = 0;
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &orders, &last) == 0);
	spec.name = "audit";
	CHECK(new_topic(&spec, &audit, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, orders, k, seq++, &last) == 0);
		CHECK(commit_msg(leader, audit, k, seq++, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(rr_clock_realtime_us(&old_end) == RR_OK);
	tick_for(EDGE_GAP_MS);

	/* The edge is the last file of partition 0 of audit that starts with an old message. */
	CHECK(part_files(leader, "audit", 0, 0, &count, &base, &has) == 0 && count > 3);
	CHECK(part_files(leader, "audit", 0, count - 1u, &count, &base, &has) == 0);

	size_t edge = has ? count - 1u : count - 2u;

	CHECK(part_files(leader, "audit", 0, edge - 1u, &count, &before, &has) == 0 && has);
	has = false;
	CHECK(rr_clock_realtime_us(&new_start) == RR_OK);

	/* New messages seal the edge file and start the file after it. */
	for (int i = 0; i < 16 && (count < edge + 2u || !has); i++) {
		key = next_key_in(key, 0, 2);
		CHECK(commit_msg(leader, audit, key, seq++, &last) == 0);
		CHECK(wait_applied(last, 15000) == 0);
		tick_for(50);
		CHECK(part_files(leader, "audit", 0, edge + 1u, &count, &base, &has) == 0);
	}

	CHECK(count >= edge + 2u && has);

	/* Written and indexed before the damage: only the retention reads the files after it. */
	tick_for(500);
	CHECK(!part_cut(leader, "orders", 0) && !part_cut(leader, "orders", 1));
	CHECK(!part_cut(leader, "audit", 0) && !part_cut(leader, "audit", 1));
	CHECK(damage_first_block(leader, "orders", 0, &first) == 0);
	CHECK(damage_first_block(leader, "audit", edge, &stays) == 0);

	/* The next commit puts the cutoff after every old message and before the new ones. */
	do {
		tick_for(50);
		CHECK(rr_clock_realtime_us(&now) == RR_OK);
	} while (now < old_end + (EDGE_RETENTION_MS + 200u) * 1000u);

	CHECK(commit_msg(leader, orders, 99, seq++, &last) == 0);
	CHECK(rr_clock_realtime_us(&now) == RR_OK);
	CHECK(now < new_start + EDGE_RETENTION_MS * 1000u);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint64_t end = now_ms() + rrt_ms(15000);
	     !part_cut(leader, "orders", 0) || !part_cut(leader, "orders", 1) ||
	     !part_cut(leader, "audit", 0) || !part_cut(leader, "audit", 1);
	     tick_for(100)) {
		CHECK(now_ms() < end);
		CHECK(node_ok(leader));
	}

	CHECK(!part_has(leader, "orders", 0, first));

	/* More retention checks: the damaged file stays, and the file before it is the oldest now. */
	tick_for(1500);
	CHECK(node_ok(leader));
	CHECK(part_has(leader, "audit", 0, stays));
	CHECK(part_files(leader, "audit", 0, 0, &count, &base, &has) == 0 && base == before);
	return 0;
}

/*
 * The files of a topic are held by index jobs that wait. Its cut is proposed once, for the first
 * sequence, and not again while it would delete nothing: the log does not grow at each check, and
 * the next topic of the group is cut.
 */
static int test_retention_pinned_file(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	uint32_t orders = 0;
	uint32_t audit = 0;
	uint64_t last = 0;
	uint64_t seq = 100;
	uint64_t bad = 0;
	int leader = -1;

	retention_check_ms = 1000;
	CHECK(new_ports() == 0 && start_all() == 0);
	retention_check_ms = 0;
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &orders, &last) == 0);
	spec.name = "audit";
	CHECK(new_topic(&spec, &audit, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, audit, k, seq++, &last) == 0);
	}

	/* The files of audit get their indexes. The index jobs of orders wait from here on. */
	CHECK(wait_applied(last, 15000) == 0);
	tick_for(300);
	rr_server_test_index_hold(srv[leader], true);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, orders, k, seq++, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	tick_for(200);
	CHECK(!part_cut(leader, "orders", 0) && !part_cut(leader, "orders", 1));
	CHECK(!part_cut(leader, "audit", 0) && !part_cut(leader, "audit", 1));
	CHECK(damage_first_block(leader, "orders", 1, &bad) == 0);

	/* The commit time moves on, so the old files of both topics are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, orders, 99, seq++, &last) == 0);
	CHECK(commit_msg(leader, audit, 99, seq++, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* orders is planned first at each check and does not keep audit from its cut. */
	for (uint64_t end = now_ms() + rrt_ms(15000);
	     !part_cut(leader, "audit", 0) || !part_cut(leader, "audit", 1); tick_for(100)) {
		CHECK(now_ms() < end);
	}

	CHECK(!part_cut(leader, "orders", 0) && !part_cut(leader, "orders", 1));

	/* Three more checks propose nothing. */
	uint64_t at = rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID);

	tick_for(3000);
	CHECK(rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID) == at);
	CHECK(!part_cut(leader, "orders", 0) && !part_cut(leader, "orders", 1));

	/* The index jobs end: the files of orders go, the damaged one too. */
	rr_server_test_index_hold(srv[leader], false);

	for (uint64_t end = now_ms() + rrt_ms(15000);
	     !part_cut(leader, "orders", 0) || !part_cut(leader, "orders", 1); tick_for(100)) {
		CHECK(now_ms() < end);
	}

	CHECK(!part_has(leader, "orders", 0, bad));
	return 0;
}

/*
 * One partition folder of a topic is lost and another cannot be listed: the retention skips both
 * and still cuts the partition that is whole.
 */
static int test_retention_lost_partition(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "spare", .partition_count = 3, .segment_bytes = 256, .retention_ms = 1000};
	char dir[64];
	char pdir[RR_SEGMENT_DIR_BYTES];
	char away[64];
	uint32_t id = 0;
	uint64_t last = 0;
	uint64_t seq = 100;
	int leader = -1;

	retention_check_ms = 1000;
	CHECK(new_ports() == 0 && start_all() == 0);
	retention_check_ms = 0;
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 36; k++) {
		CHECK(commit_msg(leader, id, k, seq++, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	tick_for(500);
	CHECK(!part_cut(leader, "spare", 0));
	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/spare", leader + 1);

	/* Partition 1 has no folder any more. A plain file stands where the folder of 2 was. */
	for (uint32_t p = 1; p < 3; p++) {
		snprintf(away, sizeof(away), ROOT "/n%d/away-%u", leader + 1, (unsigned) p);
		CHECK(rr_segment_part_dir(dir, p, pdir, sizeof(pdir)) == RR_OK);
		CHECK(rename(pdir, away) == 0);
	}

	FILE *f = fopen(pdir, "w");

	CHECK(f != NULL && fclose(f) == 0);

	/* The commit time moves on, so the old files are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, id, next_key_in(99, 0, 3), seq++, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint64_t end = now_ms() + rrt_ms(15000); !part_cut(leader, "spare", 0); tick_for(100)) {
		CHECK(now_ms() < end);
	}

	CHECK(rr_server_is_leader(srv[leader], RR_GROUP_DEFAULT_ID));
	return 0;
}

/* Small segments, so that a few messages make several files. */
static int create_small_topic(const char *name, uint64_t *index)
{
	rr_server_topic_spec_t spec = {.name = name, .partition_count = 2, .segment_bytes = 256};
	uint32_t id = 0;

	return new_topic(&spec, &id, index);
}

/* Add node 4 and tick until the leader has promoted it. */
static int join_and_promote(int leader)
{
	size_t count = 0;
	uint64_t end;

	CHECK(join_forming(3) == 0);
	end = now_ms() + rrt_ms(60000);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);

	while (now_ms() < end && voting_of(leader, node_id_of(3), &count) != 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(voting_of(leader, node_id_of(3), &count) == 1);
	return 0;
}

/* Three nodes with the topic "orders" and 60 messages, and a log that was compacted. */
static int compacted_cluster(int *leader, uint32_t *topic_id)
{
	uint64_t last = 0;
	uint64_t index = 0;

	CHECK(new_ports() == 0);
	CHECK(start_all() == 0);
	CHECK(wait_leader(leader) == 0);
	CHECK(create_small_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[*leader], "orders", topic_id) == RR_OK);

	for (uint8_t k = 1; k <= 60; k++) {
		CHECK(commit_msg(*leader, *topic_id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(wait_for(log_cut, *leader, 0, 15000) == 0);
	return 0;
}

static void stop_joiner(void)
{
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
}

/* The joiner holds nothing: no checkpoint, no topic. */
static int joiner_empty(void)
{
	uint32_t id = 0;

	CHECK(rr_server_checkpoint_index(srv[3], RR_GROUP_DEFAULT_ID) == 0);
	CHECK(rr_server_topic_find(srv[3], "orders", &id) == RR_ERR_NOT_FOUND);
	return 0;
}

/* 0 when node 4 has the default group open, so the snapshot calls made by hand reach it. */
static int joiner_default_open(void)
{
	static rr_server_test_group_t t;

	CHECK(rr_server_test_group(srv[3], RR_GROUP_DEFAULT_ID, &t) == RR_OK);
	return 0;
}

/*
 * Node 4, with a KEK or none, joins with the default group's frames cut on it: its copy opens
 * empty and stays empty, for snapshot calls made by hand.
 */
static int join_cut_default(bool kek)
{
	static rr_server_test_group_t t;

	ports[3] = rrt_port_reserve();
	CHECK(ports[3] != 0 && rr_dir_create(ROOT "/n4") == RR_OK);
	make_config(3);

	if (!kek) {
		cfgs[3].global.encryption_enabled = false;
		cfgs[3].global.kek_path[0] = '\0';
	}

	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK && join_forming(3) == 0);
	rr_server_test_cut_group(srv[3], RR_GROUP_DEFAULT_ID, true);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     rr_server_test_group(srv[3], RR_GROUP_DEFAULT_ID, &t) != RR_OK; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(t.applied == 0 && t.topics == 0);
	return 0;
}

/*
 * A node joins by snapshot and holds the same state as the leader: segment files byte for byte,
 * the extension blob, the replicated files with their versions, and the decided table.
 * After a restart with a compacted log, the joiner opens its state.
 */
static int test_join_state(void)
{
	rr_server_ext_spec_t es = {.name = "orders", .expected_version = 1};
	rr_server_extfile_spec_t fs = {.ext = "alpha", .name = "schemas"};
	static const uint8_t one[] = {1, 2, 3};
	static const uint8_t two[] = {4, 5, 6, 7};
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs;
	uint64_t id_a = 0;
	uint64_t id_b = 0;
	uint64_t id_c = 0;
	uint64_t last = 0;
	uint64_t idx = 0;
	uint32_t topic_id = 0;
	uint32_t version = 0;
	uint8_t *got = NULL;
	size_t len = 0;
	int leader = -1;

	xs.path = EXT_LEADER;
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(new_ports() == 0);
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_small_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);

	/* Messages first, so that the log has files before the prepared transactions. */
	for (uint8_t k = 1; k <= 60; k++) {
		CHECK(commit_msg(leader, topic_id, k, 100u + k, &last) == 0);
	}

	/* Three prepared transactions, all decided before the snapshot. */
	CHECK(prepare_msg(leader, topic_id, 201, 201, &id_a) == 0);
	CHECK(prepare_msg(leader, topic_id, 202, 202, &id_b) == 0);
	CHECK(prepare_msg(leader, topic_id, 203, 203, &id_c) == 0);
	CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, true, id_a, 2, 3, &last) == RR_OK);
	CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, false, id_b, 2, 4, &last) == RR_OK);
	CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, true, id_c, 2, 5, &last) == RR_OK);

	for (uint8_t k = 61; k <= 120; k++) {
		CHECK(commit_msg(leader, topic_id, k, 200u + k, &last) == 0);
	}

	/* The extension blob of the topic and a replicated file at version 2. */
	es.enable[0] = "test_leader";
	es.enable_count = 1;
	es.force = true;
	CHECK(change_ext(&es, topic_id, &idx) == 0);
	fs.data = one;
	fs.len = sizeof(one);
	CHECK(put_file(&fs) == 0);
	fs.expected_version = 1;
	fs.data = two;
	fs.len = sizeof(two);
	CHECK(put_file(&fs) == 0);
	CHECK(blob_exists(leader, topic_id));
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(wait_for(log_cut, leader, 0, 15000) == 0);

	CHECK(make_joiner() == 0);
	CHECK(join_and_promote(leader) == 0);

	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, topic_id, 140, 400, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(first_log_index(3) > 1);

	CHECK(same_topic_files(leader, 3, "orders") == 0);
	CHECK(blob_exists(3, topic_id) && same_blob(leader, 3, topic_id) == 0);

	CHECK(rr_server_ext_file_get(srv[3], "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 2 && len == sizeof(two) && memcmp(got, two, len) == 0);
	rr_free(got);

	/* Roll and compact the log of the joiner, then restart it: it opens what is left. */
	uint64_t first = first_log_index(3);

	for (uint64_t n = 0; n < 6 && first_log_index(3) == first; n++) {
		CHECK(commit_n(leader, 10000u + n * 1000u, 300, &last) == 0);

		CHECK(wait_applied(last, 30000) == 0);
		CHECK(tick_ms(300) == 0);
	}

	CHECK(first_log_index(3) > first);
	CHECK(same_topic_files(leader, 3, "orders") == 0);
	uint64_t before = rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID);

	stop_joiner();
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >=
	      rr_server_checkpoint_index(srv[3], RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_checkpoint_index(srv[3], RR_GROUP_DEFAULT_ID) > 0 &&
	      rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) <= before);
	CHECK(same_topic_files(leader, 3, "orders") == 0);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	/* The decided table and the prepared table are the same on the leader and the joiner. */
	rr_meta_t ml;
	rr_meta_t mj;
	char dl[96];
	char dj[96];

	snprintf(dl, sizeof(dl), ROOT "/n%d/txlog/1", leader + 1);
	snprintf(dj, sizeof(dj), ROOT "/n4/txlog/1");
	CHECK(rr_meta_load(dl, 1, &ml) == RR_OK);
	CHECK(rr_meta_load(dj, 1, &mj) == RR_OK);
	CHECK(ml.prepared_count == 0 && mj.prepared_count == 0);
	CHECK(ml.decided_count == 3 && mj.decided_count == 3);

	for (size_t i = 0; i < 3; i++) {
		CHECK(ml.decided[i].index == mj.decided[i].index);
		CHECK(ml.decided[i].outcome == mj.decided[i].outcome);
	}

	CHECK(mj.decided[0].index == id_a && mj.decided[0].outcome == RR_TXN_OUTCOME_COMMITTED);
	CHECK(mj.decided[1].index == id_b && mj.decided[1].outcome == RR_TXN_OUTCOME_ABORTED);
	CHECK(mj.decided[2].index == id_c && mj.decided[2].outcome == RR_TXN_OUTCOME_COMMITTED);
	rr_meta_free(&ml);
	rr_meta_free(&mj);
	rr_ext_unload(ext);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Commit messages first to end - 1 on the leader and wait until every node applied them. */
static int commit_range(int leader, uint32_t topic_id, uint8_t first, uint8_t end, uint64_t *last)
{
	for (uint8_t k = first; k < end; k++) {
		CHECK(commit_msg(leader, topic_id, k, k, last) == 0);
	}

	return wait_applied(*last, 15000);
}

/*
 * A checkpoint waits for the leader's held writers while commits go on. Once they write it is
 * saved, and the snapshot index is the checkpoint index, not the later applied index.
 */
static int test_checkpoint_writers_held(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t topic_id = 0;

	writer_threads = 3;
	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);
	CHECK(commit_range(leader, topic_id, 1, 61, &last) == 0);

	/* Saved up to the last commit, so no checkpoint is pending when the writers are held. */
	CHECK(tick_ms(300) == 0);

	uint64_t saved = rr_server_checkpoint_index(srv[leader], RR_GROUP_DEFAULT_ID);

	CHECK(saved == rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID));
	rr_server_test_writer_hold(srv[leader], true);
	CHECK(commit_range(leader, topic_id, 61, 81, &last) == 0);
	CHECK(tick_ms(300) == 0);
	CHECK(commit_range(leader, topic_id, 81, 91, &last) == 0);
	CHECK(rr_server_checkpoint_index(srv[leader], RR_GROUP_DEFAULT_ID) == saved);
	CHECK(rr_server_snapshot_index(srv[leader], RR_GROUP_DEFAULT_ID) <= saved);
	rr_server_test_writer_hold(srv[leader], false);

	for (uint64_t end = now_ms() + rrt_ms(15000);
	     rr_server_checkpoint_index(srv[leader], RR_GROUP_DEFAULT_ID) == saved;) {
		CHECK(now_ms() < end && step() == 0);
	}

	uint64_t at = rr_server_checkpoint_index(srv[leader], RR_GROUP_DEFAULT_ID);

	CHECK(at > saved && at < last);
	CHECK(rr_server_snapshot_index(srv[leader], RR_GROUP_DEFAULT_ID) == at);
	writer_threads = 0;
	return 0;
}

/* A term saved while a follower's checkpoint waits for its writers stays in the saved file. */
static int test_checkpoint_keeps_new_term(void)
{
	int leader = -1;
	int next = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t topic_id = 0;
	rr_meta_t m;
	char dir[96];

	writer_threads = 3;
	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);
	CHECK(commit_range(leader, topic_id, 1, 11, &last) == 0);
	CHECK(tick_ms(300) == 0);

	int f = (leader + 1) % NODES;
	uint64_t saved = rr_server_checkpoint_index(srv[f], RR_GROUP_DEFAULT_ID);
	uint64_t term = rr_server_term(srv[f], RR_GROUP_DEFAULT_ID);

	rr_server_test_writer_hold(srv[f], true);
	CHECK(commit_range(leader, topic_id, 11, 21, &last) == 0);
	CHECK(tick_ms(300) == 0);
	CHECK(rr_server_checkpoint_index(srv[f], RR_GROUP_DEFAULT_ID) == saved);
	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(wait_leader(&next) == 0 && next != leader);
	CHECK(rr_server_term(srv[f], RR_GROUP_DEFAULT_ID) > term);
	rr_server_test_writer_hold(srv[f], false);

	for (uint64_t end = now_ms() + rrt_ms(15000);
	     rr_server_checkpoint_index(srv[f], RR_GROUP_DEFAULT_ID) == saved; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_vote_t vote;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", f + 1);
	CHECK(rr_meta_load(dir, RR_GROUP_DEFAULT_ID, &m) == RR_OK);
	rr_vote_init(&vote, RR_GROUP_DEFAULT_ID);
	CHECK(rr_vote_load(dir, &vote) == RR_OK);
	CHECK(m.applied_index > saved && vote.term == rr_server_term(srv[f], RR_GROUP_DEFAULT_ID));
	rr_meta_free(&m);
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	writer_threads = 0;
	return 0;
}

/*
 * A vote is on disk when it is given, not at the next checkpoint: a follower whose checkpoint waits
 * for its writers keeps the new term and vote over a crash.
 */
static int test_vote_kept_over_a_crash(void)
{
	int leader = -1;
	int next = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t topic_id = 0;
	char dir[96];
	rr_vote_t vote;
	rr_vote_t back;

	writer_threads = 3;
	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);
	CHECK(commit_range(leader, topic_id, 1, 11, &last) == 0);
	CHECK(tick_ms(300) == 0);

	int f = (leader + 1) % NODES;
	uint64_t saved = rr_server_checkpoint_index(srv[f], RR_GROUP_DEFAULT_ID);
	uint64_t term = rr_server_term(srv[f], RR_GROUP_DEFAULT_ID);

	rr_server_test_writer_hold(srv[f], true);
	CHECK(commit_range(leader, topic_id, 11, 21, &last) == 0);
	CHECK(tick_ms(300) == 0);
	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(wait_leader(&next) == 0 && next != leader);
	CHECK(rr_server_checkpoint_index(srv[f], RR_GROUP_DEFAULT_ID) == saved);

	CHECK(rr_server_term(srv[f], RR_GROUP_DEFAULT_ID) > term);
	term = rr_server_term(srv[f], RR_GROUP_DEFAULT_ID);
	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", f + 1);
	rr_vote_init(&vote, RR_GROUP_DEFAULT_ID);
	CHECK(rr_vote_load(dir, &vote) == RR_OK && vote.term == term && vote.voted_for != 0);

	rr_server_test_crash_close(srv[f]);
	srv[f] = NULL;
	rr_vote_init(&back, RR_GROUP_DEFAULT_ID);
	CHECK(rr_vote_load(dir, &back) == RR_OK && back.term == vote.term);
	CHECK(back.voted_for == vote.voted_for && back.join_floor == vote.join_floor);
	CHECK(rr_server_create(&cfgs[f], &srv[f]) == RR_OK);
	CHECK(rr_server_term(srv[f], RR_GROUP_DEFAULT_ID) >= term);
	CHECK(rr_vote_load(dir, &back) == RR_OK && back.term >= term);
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	CHECK(wait_leader(&next) == 0);
	CHECK(commit_range(next, topic_id, 21, 31, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	writer_threads = 0;
	return 0;
}

/* A node joins by snapshot while the leader's writers are held, and ends with its files. */
static int test_join_snapshot_writers_held(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t topic_id = 0;
	size_t count = 0;

	writer_threads = 3;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_small_topic("orders", &index) == 0);
	CHECK(wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &topic_id) == RR_OK);
	CHECK(commit_range(leader, topic_id, 1, 61, &last) == 0);
	CHECK(wait_for(log_cut, leader, 0, 15000) == 0);
	rr_server_test_writer_hold(srv[leader], true);
	CHECK(commit_range(leader, topic_id, 61, 81, &last) == 0);
	CHECK(join_cut_default(true) == 0);
	rr_server_test_cut_group(srv[3], RR_GROUP_DEFAULT_ID, false);

	uint64_t end = now_ms() + rrt_ms(60000);
	uint32_t id4 = 0;

	while (now_ms() < end && (voting_of(leader, node_id_of(3), &count) != 1 ||
	                          rr_server_topic_find(srv[3], "orders", &id4) != RR_OK)) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(id4 == topic_id && first_log_index(3) > 1);
	rr_server_test_writer_hold(srv[leader], false);
	CHECK(commit_range(leader, topic_id, 120, 121, &last) == 0);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	CHECK(same_topic_files(leader, 3, "orders") == 0);
	writer_threads = 0;
	return 0;
}

static bool tomb_there(int i, uint32_t topic_id)
{
	char dir[96];
	rr_path_kind_t kind = RR_PATH_OTHER;

	snprintf(dir, sizeof(dir), ROOT "/n%d/topics/1/.dropped-%u", i + 1, (unsigned) topic_id);
	return rr_path_kind(dir, &kind) == RR_OK;
}

/*
 * A node joins by a snapshot below a drop whose folder the leader moved aside: the leader takes no
 * checkpoint while the drop is held, so only a send from the tombstone folder can succeed.
 */
static int test_join_snapshot_after_drop(void)
{
	int leader = -1;
	uint64_t last = 0;
	uint64_t index = 0;
	uint64_t drop = 0;
	uint32_t orders = 0;
	uint32_t keep = 0;
	uint32_t id4 = 0;
	size_t count = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_small_topic("orders", &index) == 0 && wait_applied(index, 15000) == 0);
	CHECK(create_small_topic("keep", &index) == 0 && wait_applied(index, 15000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "orders", &orders) == RR_OK);
	CHECK(rr_server_topic_find(srv[leader], "keep", &keep) == RR_OK);
	CHECK(commit_range(leader, orders, 1, 41, &last) == 0);
	CHECK(commit_range(leader, keep, 1, 41, &last) == 0);
	CHECK(wait_for(log_cut, leader, 0, 15000) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_test_drop_halt(srv[i], 2);
	}

	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_drop(srv[cl], "orders", &drop) == RR_OK);
	CHECK(wait_topic(orders, &drop) == 0 && tick_ms(200) == 0);
	CHECK(wait_leader(&leader) == 0 && tomb_there(leader, orders));

	uint64_t below = rr_server_snapshot_index(srv[leader], RR_GROUP_DEFAULT_ID);

	CHECK(below > 0 && below < drop);
	CHECK(join_cut_default(true) == 0);
	rr_server_test_cut_group(srv[3], RR_GROUP_DEFAULT_ID, false);

	for (uint64_t end = now_ms() + rrt_ms(60000);
	     voting_of(leader, node_id_of(3), &count) != 1 ||
	     rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) < drop;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(rr_server_snapshot_index(srv[leader], RR_GROUP_DEFAULT_ID) == below);
	CHECK(first_log_index(3) > 1);
	CHECK(rr_server_topic_find(srv[3], "orders", &id4) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_topic_find(srv[3], "keep", &id4) == RR_OK && id4 == keep);
	CHECK(same_topic_files(leader, 3, "keep") == 0);

	/* Once the drops go on, each node's checkpoint deletes its tombstone. */
	for (int i = 0; i < NODES; i++) {
		rr_server_test_drop_halt(srv[i], 0);
	}

	uint64_t end = now_ms() + rrt_ms(15000);
	bool any = true;

	while (any) {
		CHECK(now_ms() < end && tick_all() == 0);
		any = false;

		for (int i = 0; i < SLOTS; i++) {
			any = any || (srv[i] != NULL && tomb_there(i, orders));
		}

		sleep_ms(1);
	}

	return 0;
}
#endif

/* A snapshot joiner restarts on its port and catches up from the leader, which it must reach. */
static int test_join_restart(void)
{
	uint32_t topic_id = 0;
	uint64_t last = 0;
	int leader = -1;

	CHECK(compacted_cluster(&leader, &topic_id) == 0);
	CHECK(make_joiner() == 0);
	CHECK(join_and_promote(leader) == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, topic_id, 140, 400, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(first_log_index(3) > 1);

	stop_joiner();
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);

	for (uint8_t k = 141; k <= 150; k++) {
		CHECK(wait_leader(&leader) == 0);
		CHECK(commit_msg(leader, topic_id, k, 300u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 30000) == 0);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	CHECK(same_topic_files(leader, 3, "orders") == 0);
	return 0;
}

static int reset_nodes(void);

/*
 * A node joins by a snapshot that covers a prepared transaction. decided: the transaction is
 * decided before the node joins, else it is open for the first 10 s of the join. commit: how it is
 * decided.
 */
static int join_over_prepared(bool decided, bool commit)
{
	uint32_t topic_id = 0;
	uint64_t prepared = 0;
	uint64_t last = 0;
	int leader = -1;

	CHECK(compacted_cluster(&leader, &topic_id) == 0);
	CHECK(prepare_msg(leader, topic_id, 201, 201, &prepared) == 0);

	if (decided) {
		CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, commit, prepared, 2, 3, &last) ==
		      RR_OK);
	}

	CHECK(commit_msg(leader, topic_id, 100, 300, &last) == 0 && last > prepared);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(wait_for(snapshot_to, leader, last, 15000) == 0);

	CHECK(make_joiner() == 0 && join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);
	atomic_store(&snap_held, 0);
	rr_log_set_level(RR_LOG_WARN);

	for (uint64_t end = now_ms() + rrt_ms(10000);
	     now_ms() < end && rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) < last;
	     sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	rr_log_set_level(RR_LOG_ERROR);

	int held = atomic_load(&snap_held);

	CHECK(wait_leader(&leader) == 0);

	if (!decided) {
		CHECK(rr_server_decide(srv[leader], RR_GROUP_DEFAULT_ID, commit, prepared, 2, 3, &last) ==
		      RR_OK);
	}

	CHECK(commit_msg(leader, topic_id, 140, 400, &last) == 0);
	CHECK(wait_founders(last, 15000) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     now_ms() < end && rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) < last;
	     sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	/* The joiner has the state, the message of a committed transaction with it. */
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	CHECK(first_log_index(3) > 1);
	CHECK(same_topic_files(leader, 3, "orders") == 0);
	/* The leader held the snapshot back while the transaction was open, and only then. */
	CHECK(decided ? held == 0 : held >= 1);
	return 0;
}

/* A snapshot taken while a transaction is prepared does not break the copy of the joiner. */
static int test_join_open_prepared(void)
{
	CHECK(join_over_prepared(true, true) == 0);
	CHECK(reset_nodes() == 0);
	return join_over_prepared(false, true);
}

/* The same when the transaction is rolled back, before the join or during it. */
static int test_join_open_prepared_abort(void)
{
	CHECK(join_over_prepared(true, false) == 0);
	CHECK(reset_nodes() == 0);
	return join_over_prepared(false, false);
}

/* Put a marker where a cut-short install of a group leaves it. */
static int plant_marker(unsigned group)
{
	char path[64];
	rr_file_t f;

	snprintf(path, sizeof(path), ROOT "/n4/txlog/%u/installing", group);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 0) == RR_OK && rr_file_sync(&f) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/*
 * The saved state of one group of node 4 lists node 4, and its vote is not the one of a leader. An
 * install keeps vote.mta: it still holds the term of the node.
 */
static int joiner_saved_itself(uint32_t group)
{
	char dir[64];
	bool listed = false;
	rr_meta_t m;

	snprintf(dir, sizeof(dir), ROOT "/n4/txlog/%u", (unsigned) group);
	CHECK(rr_meta_load(dir, group, &m) == RR_OK);

	for (size_t i = 0; i < m.member_count; i++) {
		listed = listed || m.members[i].id == (uint32_t) node_id_of(3);
	}

	uint64_t applied = m.applied_index;
	rr_vote_t vote;

	rr_meta_free(&m);
	rr_vote_init(&vote, group);
	CHECK(rr_vote_load(dir, &vote) == RR_OK);
	CHECK(applied > 0);
	CHECK(listed);
	CHECK(vote.voted_for == 0 && vote.term == rr_server_term(srv[3], group));
	return 0;
}

/* Node i's saved list of a group kept its n rows after a wipe, with no join floor yet. */
static int kept_list(int i, uint32_t group, size_t n)
{
	char dir[64];
	bool own = false;
	rr_meta_t m;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/%u", i + 1, (unsigned) group);
	CHECK(rr_meta_load(dir, group, &m) == RR_OK);

	for (size_t k = 0; k < m.member_count; k++) {
		own = own || m.members[k].id == (uint32_t) node_id_of(i);
	}

	size_t count = m.member_count;
	uint64_t applied = m.applied_index;
	rr_vote_t vote;

	rr_meta_free(&m);
	rr_vote_init(&vote, group);
	CHECK(rr_vote_load(dir, &vote) == RR_OK);
	CHECK(count == n && own && vote.join_floor == UINT64_MAX && applied == 0);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Tick until every running founder has the topic in its data group. */
static int wait_find(const char *name)
{
	uint64_t end = now_ms() + rrt_ms(20000);
	int all = 0;

	while (!all) {
		uint32_t id = 0;

		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
		all = 1;

		for (int i = 0; i < NODES; i++) {
			if (srv[i] != NULL && rr_server_topic_find(srv[i], name, &id) != RR_OK) {
				all = 0;
			}
		}

		sleep_ms(1);
	}

	return 0;
}

/* Make a node the data leader: the others restart, so its election timer ends first. */
static int make_leader(int node)
{
	for (int round = 0; round < 15 && !rr_server_is_leader(srv[node], RR_GROUP_DEFAULT_ID);
	     round++) {
		bool up[NODES];

		for (int i = 0; i < NODES; i++) {
			up[i] = i != node && srv[i] != NULL;

			if (up[i]) {
				rr_server_destroy(srv[i]);
				srv[i] = NULL;
			}
		}

		tick_for(1500);

		for (int i = 0; i < NODES; i++) {
			CHECK(!up[i] || rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		}

		tick_for(1500);
	}

	CHECK(rr_server_is_leader(srv[node], RR_GROUP_DEFAULT_ID));
	return 0;
}

/*
 * A node that the cluster group cannot reach becomes the data leader. It does not know the newest
 * topic, and must not take it for a dropped one. It does not bring back a dropped one either.
 */
static int test_stale_topic_table(void)
{
	static const rr_acl_change_t acl = {
	    .count = 1,
	    .rows = {
	        {.op = RR_ACL_OP_ADD,
			 .rule = {.principal = "spiffe://a/b", .topic = "orders", .actions = RR_ACL_PUBLISH}}}};
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 2};
	uint32_t id = 0;
	uint64_t index = 0;
	uint32_t old = 0;
	int leader = -1;

	CHECK(start_all() == 0);

	/* A leader that has not applied an entry of its term refuses topic changes: try again. */
	int fresh = -1;
	uint64_t end = now_ms() + rrt_ms(30000);

	while (fresh < 0 && now_ms() < end) {
		CHECK(tick_all() == 0);

		for (int i = 0; i < NODES; i++) {
			fresh = srv[i] != NULL && rr_server_is_leader(srv[i], RR_GROUP_CLUSTER_ID) ? i : fresh;
		}
	}

	CHECK(fresh >= 0);
	CHECK(rr_server_topic_create(srv[fresh], &spec, &id, &index) == RR_ERR_TIMEOUT);
	CHECK(rr_server_topic_drop(srv[fresh], "orders", &index) == RR_ERR_TIMEOUT);
	CHECK(rr_server_acl_change(srv[fresh], &acl, &index) == RR_ERR_TIMEOUT);
	CHECK(wait_leader(&leader) == 0);

	CHECK(create_topic("old", &index) == 0);
	CHECK(wait_applied(index, 20000) == 0);
	CHECK(rr_server_topic_find(srv[leader], "old", &old) == RR_OK);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int cut = bystander(leader, cl);

	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);
	CHECK(rr_server_topic_create(srv[cl], &spec, &id, &index) == RR_OK);
	CHECK(wait_find("orders") == 0);
	CHECK(rr_server_topic_drop(srv[cl], "old", &index) == RR_OK);
	CHECK(wait_folder_gone("old", 20000) == 0);
	CHECK(rr_server_applied_index(srv[cut], RR_GROUP_CLUSTER_ID) < index);

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(make_leader(cut) == 0);
	tick_for(1000);

	/* It still lists the dropped topic, and must not propose it again and again. */
	uint64_t applied = rr_server_applied_index(srv[cut], RR_GROUP_DEFAULT_ID);

	tick_for(1000);
	CHECK(rr_server_applied_index(srv[cut], RR_GROUP_DEFAULT_ID) == applied);
	CHECK(rr_server_topic_find(srv[cut], "old", &old) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_is_leader(srv[cut], RR_GROUP_DEFAULT_ID) &&
	      rr_server_applied_index(srv[cut], RR_GROUP_CLUSTER_ID) < index);
	CHECK(all_have_topic("orders", id) == 0);

	/* The node hears from the cluster group again: new topics reach the data group. */
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, false);
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	CHECK(create_topic("bills", &index) == 0);
	CHECK(wait_applied(index, 20000) == 0);
	CHECK(all_have_topic("orders", id) == 0 && all_have_topic("bills", id + 1) == 0);
	return 0;
}

/* Wait until node i lists n members in the cluster group. */
static int wait_cluster_members(int i, size_t n)
{
	static rr_server_test_group_t t;
	uint64_t end = now_ms() + rrt_ms(30000);

	while (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) != RR_OK || t.member_count != n) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	return 0;
}

/* Run rrc_found_joiner through node via for the node in slot. */
static int join_result(int via, int slot, int *status, int *server_error)
{
	rrt_found_t *f = NULL;
	uint64_t end = now_ms() + rrt_ms(30000);
	int done = 0;
	int rc = 1;

	CHECK(rrt_join_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports[via],
	                     ports[slot], &f) == 0);

	while (now_ms() < end && !done) {
		CHECK(tick_all() == 0);
		done = rrt_found_poll(f, &rc);
		sleep_ms(1);
	}

	rrt_join_result(f, status, server_error);
	rrt_found_free(f);
	CHECK(done);
	return 0;
}

/* A member that still lists a dropped address sends no list to that node while it is forming. */
static int test_join_after_pending_drop(void)
{
	char dir[64];
	int leader = -1;
	int st = 0;
	int err = 0;

	CHECK(start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(make_joiner() == 0 && join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);

	int via = bystander(cl, cl);
	int other = bystander(cl, via);

	CHECK(wait_cluster_members(cl, NODES + 1) == 0 && wait_cluster_members(via, NODES + 1) == 0);

	/* via hears nothing of the cluster group, so it keeps listing the dropped node. */
	rr_server_test_cut_group(srv[via], RR_GROUP_CLUSTER_ID, true);
	CHECK(rr_server_member_remove(srv[cl], node_id_of(3)) == RR_OK);
	CHECK(wait_cluster_members(cl, NODES) == 0);
	rr_server_destroy(srv[3]);
	srv[3] = NULL;

	/* Listed and down: the call cannot ask it, and says so. */
	CHECK(join_result(via, 3, &st, &err) == 0);
	CHECK(st != RRC_OK && st != RRC_ERR_SERVER);

	/* Listed and forming again: BUSY, and the node gets no list. */
	snprintf(dir, sizeof(dir), ROOT "/n4");
	rm_tree(dir);
	CHECK(rr_dir_create(dir) == RR_OK);
	make_config(3);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(join_result(via, 3, &st, &err) == 0);
	CHECK(st == RRC_ERR_SERVER && err == RRC_SRV_BUSY);

	/* A listed member answers: nothing to do. */
	CHECK(join_result(via, other, &st, &err) == 0 && st == RRC_OK);

	/* Once via applied the removal, the node gets the list and joins. */
	rr_server_test_cut_group(srv[via], RR_GROUP_CLUSTER_ID, false);
	CHECK(wait_cluster_members(via, NODES) == 0);
	CHECK(join_result(via, 3, &st, &err) == 0 && st == RRC_OK);
	cl = cluster_leader();
	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);
	return wait_cluster_members(3, NODES + 1);
}

/* Node 4 forms for a while and stops: it leaves no member list and no held mark behind. */
static int stop_forming_joiner(void)
{
	rr_path_kind_t kind = RR_PATH_OTHER;
	int leader = -1;

	CHECK(start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(make_joiner() == 0);

	for (int t = 0; t < 20; t++) {
		CHECK(tick_all() == 0);
		sleep_ms(20);
	}

	stop_joiner();
	CHECK(rr_path_kind(ROOT "/n4/txlog/0/meta.mta", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_path_kind(ROOT "/n4/txlog/0.held", &kind) == RR_ERR_NOT_FOUND);
	return 0;
}

/* A forming node that restarts on its address is still forming and can be given a list. */
static int test_forming_restart(void)
{
	CHECK(stop_forming_joiner() == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(join_forming(3) == 0);
	return 0;
}

/* A forming node that restarts on a new address is still forming and can be given a list. */
static int test_forming_moved(void)
{
	CHECK(stop_forming_joiner() == 0);
	ports[3] = rrt_port_reserve();
	CHECK(ports[3] != 0);
	make_config(3);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(join_forming(3) == 0);
	return 0;
}

static int wait_group(size_t topics, size_t members, int *leader);

/* Tick until the first n slots applied a FOUNDING_LIST; *index is the one of the first. */
static int wait_founded(int n, uint64_t *index)
{
	static rr_server_test_group_t t;
	uint64_t end = now_ms() + rrt_ms(30000);

	for (int i = 0; i < n; i++) {
		while (srv[i] != NULL &&
		       (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) != RR_OK || t.founded == 0)) {
			CHECK(now_ms() < end);
			CHECK(tick_all() == 0);
			sleep_ms(1);
		}

		*index = i == 0 ? t.founded : *index;
		CHECK(srv[i] == NULL || t.founded == *index);
	}

	return 0;
}

static int same_members(const rr_group_members_t *a, const rr_group_members_t *b)
{
	return a->count == b->count && a->voters == b->voters &&
	       memcmp(a->ids, b->ids, sizeof(a->ids)) == 0;
}

/*
 * The first cluster leader commits the founding list once, at one index on every node. A joiner
 * applies the same entry and ends with the list the founders have.
 */
static int test_founding_list(void)
{
	static rr_server_test_group_t t;
	static rr_server_test_group_t lead;
	uint64_t founded = 0;
	uint64_t again = 0;

	CHECK(start_all() == 0 && wait_founded(NODES, &founded) == 0);
	/* No second list follows: an idle cluster log gains at most a new leader's NOOP. */
	for (uint64_t end = now_ms() + 500; now_ms() < end; sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK &&
		      t.applied < founded + 2u);
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK);
		CHECK(t.cluster_members.count == NODES && t.cluster_members.voters == 7u);
		CHECK(rr_group_members_find(&t.cluster_members, (uint32_t) node_id_of(i)) >= 0);
	}

	CHECK(make_joiner() == 0 && join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);
	CHECK(wait_cluster_members(3, NODES + 1) == 0 && wait_founded(NODES + 1, &again) == 0);
	CHECK(again == founded);

	uint64_t end = now_ms() + rrt_ms(30000);

	for (;; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		CHECK(rr_server_test_group(srv[cl], RR_GROUP_CLUSTER_ID, &lead) == RR_OK);
		CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) == RR_OK);

		if (t.applied >= lead.applied && same_members(&t.cluster_members, &lead.cluster_members)) {
			break;
		}
	}

	CHECK(t.cluster_members.count == NODES + 1);
	CHECK(rr_group_members_voter_count(&t.cluster_members) == NODES);
	CHECK(!rr_group_members_votes(&t.cluster_members, (uint32_t) node_id_of(3)));
	return 0;
}

/* rrc_found_wait on the founding nodes, ticked here: 0 when it ended as status with founded. */
static int found_wait_is(uint32_t wait_ms, int status, int founded)
{
	rrt_found_t *f = NULL;
	int rc = 1;
	int st = 0;
	int view = 0;
	int seen = 0;

	CHECK(rrt_found_wait_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports, NODES,
	                           wait_ms, &f) == 0);

	for (uint64_t end = now_ms() + wait_ms + rrt_ms(30000); !rrt_found_poll(f, &rc); sleep_ms(1)) {
		if (now_ms() >= end || tick_all() != 0) {
			rrt_found_free(f);
			return 1;
		}
	}

	rrt_found_wait_result(f, &st, &view, &seen);
	rrt_found_free(f);
	CHECK(st == status && view == 1 && seen == founded);
	return 0;
}

/*
 * Until the founding list is applied, MEMBER_ADD answers BUSY, no data group opens (the default one
 * included), and rrc_found_wait does not finish. Released, the list applies, the groups open and
 * the wait finishes.
 */
static int test_founding_held(void)
{
	static rr_server_test_group_t t;
	static rr_net_group_info_t info;
	rr_server_topic_spec_t spec = {
	    .name = "held", .partition_count = 1, .group = "billing", .create_group = true};
	rrt_found_t *f = NULL;
	uint32_t id = 0;
	uint64_t index = 0;
	int st = 0;
	int err = 0;
	int rc = 1;

	rr_server_test_hold_founding(true);
	CHECK(start_all() == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0 && make_joiner() == 0 && join_forming(3) == 0);
	CHECK(rr_server_topic_create(srv[cl], &spec, &id, &index) == RR_OK);
	CHECK(rrt_add_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports[cl], ports[3],
	                    &f) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000); !rrt_found_poll(f, &rc); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rrt_join_result(f, &st, &err);
	rrt_found_free(f);
	CHECK(st == RRC_ERR_SERVER && err == RRC_SRV_BUSY);
	rr_server_destroy(srv[3]);
	srv[3] = NULL;

	CHECK(found_wait_is(1500, RRC_ERR_TIMEOUT, 0) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.founded == 0);
		CHECK(t.applied >= index && t.member_count == NODES);
		CHECK(rr_server_test_group(srv[i], 2, &t) == RR_ERR_NOT_FOUND);
		CHECK(rr_server_test_group(srv[i], RR_GROUP_DEFAULT_ID, &t) == RR_ERR_NOT_FOUND);

		/* A group that waits for the list is not a group the node fails to open. */
		uint8_t state = 9;
		uint32_t reasons = 9;

		CHECK(rr_server_node_health(srv[i], node_id_of(i), &state, &reasons) == 1);
		CHECK(state == RR_NET_HEALTH_STATE_OK && reasons == 0);
		CHECK(group_info(i, "billing", &info) == 0 && info.flags == 0 && info.member_count == 0);
	}

	uint64_t released = now_ms();
	uint64_t founded = 0;
	int g2 = -1;
	int g1 = -1;

	rr_server_test_hold_founding(false);
	CHECK(wait_founded(NODES, &founded) == 0);
	printf("founding_held: list applied on every node %llu ms after the release\n",
	       (unsigned long long) (now_ms() - released));
	CHECK(wait_group(1, NODES, &g2) == 0 && wait_leader(&g1) == 0);
	CHECK(found_wait_is((uint32_t) rrt_ms(10000), RRC_OK, 1) == 0);
	return 0;
}

/*
 * A node that the cluster group cannot reach becomes the data leader. Its member list lacks the
 * newest node, and it must not remove that node from the data group.
 */
static int test_stale_member_table(void)
{
	int leader = -1;
	uint64_t last = 0;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 20, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(make_joiner() == 0);
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int cut = bystander(leader, cl);

	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);

	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && table_size(cut, 0) != 4) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(table_size(cut, 0) == 4 && table_size(cut, 1) == 3);

	/* A restart keeps what the data group follows. */
	rr_server_destroy(srv[cut]);
	srv[cut] = NULL;
	CHECK(rr_server_create(&cfgs[cut], &srv[cut]) == RR_OK);
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);

	rr_server_destroy(srv[leader]);
	srv[leader] = NULL;
	CHECK(make_leader(cut) == 0);
	tick_for(2000);
	CHECK(rr_server_is_leader(srv[cut], RR_GROUP_DEFAULT_ID) && table_size(cut, 1) == 3);
	CHECK(table_size(cut, 0) == 4);

	/* The node hears from the cluster group again: the data group follows its changes. */
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, false);
	CHECK(rr_server_create(&cfgs[leader], &srv[leader]) == RR_OK);
	end = now_ms() + rrt_ms(30000);

	rr_status_t st = RR_ERR_INVALID;

	while (now_ms() < end && st != RR_OK) {
		cl = cluster_leader();
		CHECK(cl >= 0);
		st = rr_server_member_promote(srv[cl], node_id_of(3));
		sleep_ms(1);
	}

	CHECK(st == RR_OK);
	CHECK(wait_both_groups(node_id_of(3)) == 0);
	return 0;
}

/*
 * Set a stopped node back to an old checkpoint of the data group, as after a crash, and put a node
 * that is in no other list into its cluster member list.
 */
static int forge_backlog(int node, rr_meta_t *old)
{
	char data[64];
	char cluster[64];
	rr_meta_t m;
	int32_t id = 0;

	snprintf(data, sizeof(data), ROOT "/n%d/txlog/1", node + 1);
	snprintf(cluster, sizeof(cluster), ROOT "/n%d/txlog/0", node + 1);
	CHECK(rr_meta_save(data, old) == RR_OK);

	CHECK(rr_meta_load(cluster, 0, &m) == RR_OK);

	if (m.member_count == NODES) {
		rr_meta_member_t *ghost = &m.members[m.member_count++];

		CHECK(rr_crypto_node_id("127.0.0.1", 1, &id) == RR_OK);
		memset(ghost, 0, sizeof(*ghost));
		ghost->id = (uint32_t) id;
		ghost->read_only = 1;
		ghost->port = 1;
		snprintf(ghost->host, sizeof(ghost->host), "127.0.0.1");
		CHECK(rr_meta_save(cluster, &m) == RR_OK);
	}

	rr_meta_free(&m);
	return 0;
}

/*
 * A new data leader has a newer member change in its log that it has not applied. Its cluster list
 * is older than that change, and it must not follow the list before it knows.
 */
static int test_stale_member_backlog(void)
{
	int leader = -1;
	uint64_t last = 0;
	char dir[64];
	rr_meta_t old;

	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_n(leader, 1, 5, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int cut = bystander(leader, cl);

	rr_server_destroy(srv[cut]);
	srv[cut] = NULL;
	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", cut + 1);
	CHECK(rr_meta_load(dir, 1, &old) == RR_OK && old.member_count == NODES);
	CHECK(rr_server_create(&cfgs[cut], &srv[cut]) == RR_OK);
	rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);

	/* The new node never runs: only the entry matters. */
	ports[3] = rrt_port_reserve();
	CHECK(ports[3] != 0);
	cl = cluster_leader();
	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);

	uint64_t end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && table_size(cut, 0) != NODES + 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(table_size(cut, 0) == NODES + 1 && table_size(cut, 1) == NODES);

	/* Until the node wins an election with the entry not applied. */
	for (int round = 0; round < 15; round++) {
		for (int i = 0; i < NODES; i++) {
			rr_server_destroy(srv[i]);
			srv[i] = NULL;
		}

		CHECK(forge_backlog(cut, &old) == 0);
		CHECK(rr_server_create(&cfgs[cut], &srv[cut]) == RR_OK);
		rr_server_test_cut_group(srv[cut], RR_GROUP_CLUSTER_ID, true);
		CHECK(table_size(cut, 0) == NODES && table_size(cut, 1) == NODES + 1);
		tick_for(1500);
		CHECK(table_size(cut, 0) == NODES);

		for (int i = 0; i < NODES; i++) {
			CHECK(i == cut || rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		}

		CHECK(wait_leader(&leader) == 0);

		if (leader == cut) {
			break;
		}

		tick_for(500);
	}

	rr_meta_free(&old);
	CHECK(leader == cut);
	tick_for(1500);
	CHECK(rr_server_is_leader(srv[cut], RR_GROUP_DEFAULT_ID) && table_size(cut, 1) == NODES + 1);

	/* The new node is still there, and not replaced by the one that only the old list has. */
	rr_consensus_member_t tab[RR_CONSENSUS_MEMBERS_MAX];
	size_t n =
	    rr_server_group_members(srv[cut], RR_GROUP_DEFAULT_ID, tab, RR_CONSENSUS_MEMBERS_MAX);
	int found = 0;

	for (size_t i = 0; i < n; i++) {
		found += tab[i].id == node_id_of(3);
	}

	CHECK(n == NODES + 1 && found == 1);
	return 0;
}

/* Tick for ms while the leader keeps sending entries that travel as fragments. */
static int stream_large(int leader, uint32_t topic_id, long ms)
{
	static const uint8_t big[2u * RR_NET_MAX_FRAME_BYTES_DEFAULT];
	uint64_t end = guard_ms() + (uint64_t) ms;
	uint64_t index = 0;
	uint64_t seq = 0;

	while (guard_ms() < end) {
		/* One entry at a time: no backlog builds up. */
		if (index == 0 || rr_server_applied_index(srv[leader], RR_GROUP_DEFAULT_ID) >= index) {
			rr_txn_msg_t m = {.topic_id = topic_id};
			rr_txn_payload_t p = {.producer_id = 1, .msgs = &m, .msg_count = 1};

			p.txn_seq = ++seq;
			memcpy(m.rec.idem_key, &seq, sizeof(seq));
			m.rec.value = big;
			m.rec.value_len = sizeof(big);
			CHECK(rr_server_commit(srv[leader], RR_GROUP_DEFAULT_ID, &p, &index) == RR_OK);
		}

		CHECK(step() == 0);
	}

	return 0;
}

/*
 * The followers hear the leader only through pieces of large messages of the data group. That is a
 * sign of life for the cluster group too. When the pieces stop, they elect a new cluster leader.
 */
static int test_fragments_hold_election(void)
{
	int leader = -1;
	int cl = -1;
	uint32_t id = 0;
	uint64_t index = 0;

	hold_clock();
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_topic("large", &index) == 0);
	CHECK(rr_server_topic_find(srv[leader], "large", &id) == RR_OK);

	for (int round = 0; round < 10 && cl != leader; round++) {
		cl = cluster_leader();
		CHECK(cl >= 0);
		CHECK(make_leader(cl) == 0);
		CHECK(wait_leader(&leader) == 0);
		cl = cluster_leader();
	}

	CHECK(cl >= 0 && cl == leader);

	int other = (cl + 1) % NODES;
	uint64_t term = rr_server_term(srv[other], RR_GROUP_CLUSTER_ID);

	rr_server_test_cut_group(srv[cl], RR_GROUP_CLUSTER_ID, true);
	CHECK(stream_large(leader, id, 5000) == 0);
	CHECK(rr_server_term(srv[other], RR_GROUP_CLUSTER_ID) == term);

	uint64_t end = guard_ms() + rrt_ms(15000);

	while (guard_ms() < end && rr_server_term(srv[other], RR_GROUP_CLUSTER_ID) == term) {
		CHECK(step() == 0);
	}

	CHECK(rr_server_term(srv[other], RR_GROUP_CLUSTER_ID) > term);
	rr_server_test_cut_group(srv[cl], RR_GROUP_CLUSTER_ID, false);
	return 0;
}

/*
 * Change max_inflight_appends n times in the cluster group; the last value is last. Each change
 * goes to the current cluster leader, and *cl is the leader once it applied the last one.
 */
static int set_inflight(int *cl, uint64_t n, uint64_t last)
{
	uint64_t index = 0;

	for (uint64_t i = 0; i < n; i++) {
		rr_setting_change_t c = {.key = RR_NET_SETTING_MAX_INFLIGHT_APPENDS,
		                         .value = last + n - 1 - i};
		uint8_t buf[RR_SETTING_PAYLOAD_BYTES];
		rr_status_t st = RR_OK;

		CHECK(rr_setting_encode(&c, buf) == RR_OK);

		do {
			int leaders = 0;

			for (int k = 0; k < SLOTS; k++) {
				if (srv[k] != NULL && rr_server_is_leader(srv[k], RR_GROUP_CLUSTER_ID)) {
					leaders++;
					*cl = k;
				}
			}

			/* cluster_leader() ticks: an extra tick per change would speed up apply. */
			*cl = leaders == 1 ? *cl : cluster_leader();
			CHECK(*cl >= 0);
			st = rr_server_test_propose(srv[*cl], RR_GROUP_CLUSTER_ID, RR_TXLOG_SETTING, buf,
			                            sizeof(buf), &index);
		} while (st != RR_OK && cluster_leader() != *cl);

		CHECK(st == RR_OK);
		CHECK(tick_all() == 0);
	}

	/* A slow disk makes apply slow, so only a stall of every node fails. */
	uint64_t seen[SLOTS] = {0};
	uint64_t moved = now_ms();

	while (now_ms() - moved < rrt_ms(15000)) {
		for (int i = 0; i < SLOTS; i++) {
			uint64_t applied =
			    srv[i] != NULL ? rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID) : 0;

			*cl = srv[i] != NULL && rr_server_is_leader(srv[i], RR_GROUP_CLUSTER_ID) ? i : *cl;

			if (applied != seen[i]) {
				seen[i] = applied;
				moved = now_ms();
			}
		}

		if (rr_server_applied_index(srv[*cl], RR_GROUP_CLUSTER_ID) >= index) {
			return 0;
		}

		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL) {
			fprintf(stderr, "node %d cluster applied %llu of %llu%s\n", i + 1,
			        (unsigned long long) rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID),
			        (unsigned long long) index,
			        rr_server_is_leader(srv[i], RR_GROUP_CLUSTER_ID) ? ", leader" : "");
		}
	}

	return 1;
}

static int held(int i, unsigned group);

/*
 * A failed cluster snapshot install stops the group on the joiner, but its old log is still there,
 * so the start after it reads the old join floor, not "not known". Then the joiner joins.
 */
static int test_cluster_install_failure_keeps_floor(void)
{
	static uint8_t big[4u << 20];
	static rr_server_test_group_t t;
	rr_server_extfile_spec_t fs = {
	    .ext = "alpha", .name = "schemas", .data = big, .len = sizeof(big)};
	uint64_t last = 0;
	int leader = -1;

	CHECK(new_ports() == 0);
	checkpoint_ms = 3000;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_small_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	checkpoint_ms = 3600000;
	CHECK(make_joiner() == 0);
	checkpoint_ms = 0;
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	memset(big, 7, sizeof(big));
	CHECK(put_file(&fs) == 0);
	CHECK(set_inflight(&cl, 200, 20) == 0);

	uint64_t end = now_ms() + rrt_ms(20000);

	while (now_ms() < end && first_group_index(cl, 0) <= 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(first_group_index(cl, 0) > 1);
	CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) == RR_OK);

	uint64_t floor = t.join_floor;

	CHECK(floor != UINT64_MAX);
	rr_server_test_install_fail(srv[3], RR_ERR_IO);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);
	end = now_ms() + rrt_ms(30000);

	bool failed = false;

	while (now_ms() < end && !failed) {
		for (int i = 0; i < SLOTS; i++) {
			if (srv[i] != NULL && rr_server_tick(srv[i]) != RR_OK) {
				CHECK(i == 3);
				failed = true;
			}
		}

		sleep_ms(1);
	}

	CHECK(failed && rr_server_applied_index(srv[3], RR_GROUP_CLUSTER_ID) == 0);
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) == RR_OK);
	CHECK(t.join_floor == floor);
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) == 0) {
		CHECK(tick_all() == 0);
	}

	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) > 0);
	return 0;
}

/*
 * A node joins after the cluster group deleted its old log: it gets the state by snapshot. What it
 * saved before its first own checkpoint is enough to start again after a crash.
 */
static int test_join_cluster_snapshot(void)
{
	static uint8_t big[4u << 20];
	rr_server_extfile_spec_t fs = {
	    .ext = "alpha", .name = "schemas", .data = big, .len = sizeof(big)};
	uint32_t version = 0;
	uint8_t *got = NULL;
	size_t len = 0;
	uint64_t last = 0;
	size_t count = 0;
	int leader = -1;

	CHECK(new_ports() == 0);
	checkpoint_ms = 3000;
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(create_small_topic("orders", &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 1; k <= 60; k++) {
		CHECK(commit_msg(leader, 1, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	checkpoint_ms = 3600000;
	CHECK(make_joiner() == 0);
	checkpoint_ms = 0;
	CHECK(join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	/* One entry that is larger than a log file. */
	memset(big, 7, sizeof(big));
	CHECK(put_file(&fs) == 0);
	CHECK(set_inflight(&cl, 200, 20) == 0);

	uint64_t end = now_ms() + rrt_ms(20000);

	while (now_ms() < end && first_group_index(cl, 0) <= 1) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	/* The checkpoint is fresh, so the snapshot is older than the entry that adds node 4. */
	CHECK(first_group_index(cl, 0) > 1);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && (rr_server_applied_index(srv[3], RR_GROUP_CLUSTER_ID) == 0 ||
	                          rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) == 0)) {
		CHECK(tick_all() == 0);
	}

	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) > 0);

	CHECK(first_group_index(3, 0) > 1);
	CHECK(joiner_saved_itself(RR_GROUP_CLUSTER_ID) == 0);
	CHECK(rr_server_ext_file_get(srv[3], "alpha", "schemas", &version, &got, &len) == RR_OK);
	CHECK(version == 1 && len == sizeof(big) && memcmp(got, big, len) == 0);
	rr_free(got);

	/* It follows the log after the snapshot, and keeps the state after a restart of every node. */
	CHECK(set_inflight(&cl, 1, 33) == 0);
	last = rr_server_applied_index(srv[cl], RR_GROUP_CLUSTER_ID);
	end = now_ms() + rrt_ms(30000);

	for (int i = 0; i < SLOTS; i++) {
		while (now_ms() < end && rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID) < last) {
			CHECK(tick_all() == 0);
			sleep_ms(1);
		}

		CHECK(rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID) >= last);
	}

	CHECK(voting_of(3, node_id_of(3), &count) == 0 && count == 4);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < SLOTS; i++) {
		char dir[64];
		uint64_t value = 0;
		rr_meta_t m;

		snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/0", i + 1);
		CHECK(rr_meta_load(dir, 0, &m) == RR_OK);

		for (size_t k = 0; k < m.setting_count; k++) {
			value = m.settings[k].key == RR_NET_SETTING_MAX_INFLIGHT_APPENDS ? m.settings[k].value
			                                                                 : value;
		}

		CHECK(m.applied_index >= last);
		CHECK(m.member_count == 4);
		CHECK(value == 33);
		rr_meta_free(&m);
	}

	/* A cut-short install of the cluster group wipes that group only: the topics stay. */
	CHECK(held(3, 0) && plant_marker(0) == 0);

	for (int i = 0; i < SLOTS; i++) {
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	/* It keeps the member list, its own row without a vote, so it is a member with its mark. */
	CHECK(held(3, 0) && kept_list(3, RR_GROUP_CLUSTER_ID, SLOTS) == 0);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_CLUSTER_ID) == 0);
	CHECK(same_topic_files(0, 3, "orders") == 0);
	end = now_ms() + rrt_ms(30000);

	while (now_ms() < end && rr_server_applied_index(srv[3], RR_GROUP_CLUSTER_ID) < last) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(rr_server_applied_index(srv[3], RR_GROUP_CLUSTER_ID) >= last);
	uint32_t id4 = 0;

	for (end = now_ms() + rrt_ms(30000); rr_server_topic_find(srv[3], "orders", &id4) != RR_OK;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(all_have_topic("orders", 1) == 0);
	return 0;
}

/* 1 when node i's own row in its cluster member table votes, 0 when it does not, -1 if absent. */
static int own_cluster_vote(int i)
{
	size_t count = 0;

	return voting_of(i, node_id_of(i), &count);
}

/*
 * A voter stopped in the middle of an install of the cluster group is wiped at the next start. It
 * keeps the member list, and its own row has no vote: the wipe may have taken entries it
 * acknowledged. It takes the log again by itself, and the others still count it as a voter.
 */
static int test_wiped_cluster_voter(void)
{
	char path[64];
	uint64_t last = 0;
	uint32_t id = 0;
	size_t count = 0;
	int leader = -1;
	rr_file_t f;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0 && wait_applied(last, 15000) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int v = (cl + 1) % NODES;

	rr_server_destroy(srv[v]);
	srv[v] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/0/installing", v + 1);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, "x", 1, 0) == RR_OK && rr_file_sync(&f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_server_create(&cfgs[v], &srv[v]) == RR_OK);
	CHECK(kept_list(v, RR_GROUP_CLUSTER_ID, NODES) == 0 && own_cluster_vote(v) == 0);
	CHECK(rr_server_applied_index(srv[v], RR_GROUP_CLUSTER_ID) == 0);

	/* The others still count it as a voter. */
	CHECK(voting_of(cl, node_id_of(v), &count) == 1);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     rr_server_applied_index(srv[v], RR_GROUP_CLUSTER_ID) < last ||
	     rr_server_topic_find(srv[v], "orders", &id) != RR_OK;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(all_have_topic("orders", 1) == 0 && voting_of(cl, node_id_of(v), &count) == 1);
	return 0;
}
#endif

/*
 * The transfer is cut or replaced and the joiner stays clean: a node stopped in the middle of a
 * stream is empty after the restart; a newer snapshot replaces a stream in progress and the old
 * stream is refused; a node that stopped after the install but before the marker was removed is
 * wiped at the start and then joins in the normal way.
 */
static int test_join_interrupted(void)
{
	static uint8_t a[JOIN_STREAM_MAX];
	static uint8_t b[JOIN_STREAM_MAX];
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	uint64_t index_a = 0;
	uint64_t index_b = 0;
	uint64_t term_a = 0;
	uint64_t term_b = 0;
	uint64_t last = 0;
	uint64_t records = 0;
	uint64_t expect = 0;
	uint32_t topic_id = 0;
	size_t len_a = 0;
	size_t len_b = 0;
	size_t seg = 0;
	size_t count = 0;
	rr_path_kind_t kind;
	int leader = -1;

	CHECK(compacted_cluster(&leader, &topic_id) == 0);
	CHECK(join_cut_default(true) == 0);
	CHECK(leader_stream(leader, a, &len_a, &index_a, &term_a, &seg) == 0);
	CHECK(len_a > 8192);

	/* The joiner is stopped in the middle of a stream. */
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 0, a, 4096, false) ==
	      RR_OK);
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 4096, a + 4096, 4096,
	                               false) == RR_OK);
	stop_joiner();
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	rr_server_test_cut_group(srv[3], RR_GROUP_DEFAULT_ID, true);
	CHECK(joiner_default_open() == 0 && joiner_empty() == 0);

	/* A stream that goes on after the restart is refused. */
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 8192, a + 8192, 4096,
	                               false) == RR_ERR_CONFLICT);

	/* A chunk that skips bytes is refused, and the refusal drops the stream. */
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 0, a, 4096, false) ==
	      RR_OK);
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 8192, a + 8192, 4096,
	                               false) == RR_ERR_CONFLICT);
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 4096, a + 4096, 4096,
	                               false) == RR_ERR_CONFLICT);
	CHECK(staging_gone() == 0);

	/* Half of stream A arrives, then the leader checkpoints newer state: stream B replaces it. */
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 0, a, 4096, false) ==
	      RR_OK);
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 4096, a + 4096, 4096,
	                               false) == RR_OK);

	for (uint8_t k = 1; k <= 20; k++) {
		CHECK(commit_msg(leader, topic_id, 100u + k, 500u + k, &last) == 0);
	}

	CHECK(wait_founders(last, 15000) == 0);
	CHECK(wait_for(snapshot_to, leader, last, 15000) == 0);
	CHECK(leader_stream(leader, b, &len_b, &index_b, &term_b, &seg) == 0);
	CHECK(index_b > index_a);

	/* The joiner stops ticking here: from now on it is changed behind the back of consensus. */
	CHECK(feed_ops(srv[3], b, len_b) == RR_OK);

	/* The next chunk of stream A cannot be added to stream B, and the refusal drops B. */
	CHECK(rr_server_snapshot_store(srv[3], RR_GROUP_DEFAULT_ID, index_a, 8192, a + 8192, 4096,
	                               false) != RR_OK);

	/* A load that names another snapshot than the stream is refused. */
	CHECK(feed_ops(srv[3], b, len_b) == RR_OK);
	CHECK(rr_server_snapshot_load(srv[3], RR_GROUP_DEFAULT_ID, index_a, term_a, members,
	                              RR_CONSENSUS_MEMBERS_MAX, &count) == RR_ERR_CONFLICT);
	CHECK(staging_gone() == 0 && rr_server_checkpoint_index(srv[3], RR_GROUP_DEFAULT_ID) == 0);

	CHECK(feed_ops(srv[3], b, len_b) == RR_OK);
	CHECK(rr_server_snapshot_load(srv[3], RR_GROUP_DEFAULT_ID, index_b, term_b, members,
	                              RR_CONSENSUS_MEMBERS_MAX, &count) == RR_OK);

	/* The three founders of the snapshot, and the row of this node. */
	CHECK(count == NODES + 1 && rr_server_checkpoint_index(srv[3], RR_GROUP_DEFAULT_ID) == index_b);
	CHECK(joiner_saved_itself(1) == 0);
	CHECK(node_records(3, &records) == 0 && node_records(leader, &expect) == 0);
	CHECK(records == expect && records == 80);
	CHECK(same_topic_files(leader, 3, "orders") == 0);

	/* The node stopped after the install, before the marker was deleted: wiped at the start. */
	stop_joiner();
	CHECK(plant_marker(1) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(joiner_default_open() == 0 && joiner_empty() == 0);
	CHECK(rr_path_kind(ROOT "/n4/topics/1/orders", &kind) == RR_ERR_NOT_FOUND);

	/* The wiped copy is still a member's: it joins the group again in the normal way. */
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, topic_id, 250, 900, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(same_topic_files(leader, 3, "orders") == 0);
	return 0;
}

static int reset_nodes(void);

/* 1 when a file cannot be renamed from the test folder into dir, but can within the test folder. */
static int other_filesystem(const char *dir)
{
	char to[128];
	rr_file_t f;

	snprintf(to, sizeof(to), "%s/probe", dir);
	CHECK(rr_file_open(ROOT "/probe", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);

	bool within = rr_file_rename(ROOT "/probe", ROOT "/probe2") == RR_OK;
	bool across = rr_file_rename(ROOT "/probe2", to) == RR_OK;

	rr_file_unlink(across ? to : ROOT "/probe2");
	return within && !across;
}

/* Node 4 joins by snapshot with its topics in data_dir, which is not under its datadir. */
static int join_on_data_dir(const char *data_dir)
{
	uint32_t topic_id = 0;
	uint32_t id4 = 0;
	uint64_t last = 0;
	int leader = -1;

	CHECK(compacted_cluster(&leader, &topic_id) == 0);
	ports[3] = rrt_port_reserve();
	CHECK(ports[3] != 0 && rr_dir_create(ROOT "/n4") == RR_OK);
	make_config(3);
	snprintf(cfgs[3].global.data_dir, sizeof(cfgs[3].global.data_dir), "%s", data_dir);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK && join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, topic_id, 140, 400, &last) == 0);
	CHECK(wait_founders(last, 15000) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     now_ms() < end && rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) < last;
	     sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	CHECK(first_log_index(3) > 1);
	CHECK(rr_server_topic_find(srv[3], "orders", &id4) == RR_OK && id4 == topic_id);
	return 0;
}

/* A node whose data_dir and datadir are on different filesystems joins by snapshot. */
static int test_join_other_filesystem(void)
{
	char dir[64];
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (rr_path_kind("/dev/shm", &kind) != RR_OK || kind != RR_PATH_DIR) {
		fprintf(stderr, "join_other_filesystem: skipped, there is no /dev/shm\n");
		return 0;
	}

	/* The same folder layout on one filesystem works. */
	CHECK(rr_dir_create(ROOT "/topics4") == RR_OK);
	CHECK(join_on_data_dir(ROOT "/topics4") == 0);
	CHECK(reset_nodes() == 0);

	/* The port is held by this process, so no other test uses this folder. */
	snprintf(dir, sizeof(dir), "/dev/shm/rr-test-join-%u", (unsigned) ports[0]);
	rm_tree(dir);
	CHECK(rr_dir_create(dir) == RR_OK);

	int other = other_filesystem(dir);
	int rc = other ? join_on_data_dir(dir) : 0;

	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	rm_tree(dir);

	if (!other) {
		fprintf(stderr, "join_other_filesystem: skipped, /dev/shm is on the filesystem of the "
		                "test folder\n");
	}

	return rc;
}

/*
 * Retention passes while a snapshot is held for a transfer. The followers cut their old files; the
 * leader keeps the files of the snapshot, the whole stream can be read, and the leader cuts them
 * after the transfer.
 */
static int test_join_retention(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	static uint8_t buf[JOIN_STREAM_MAX];
	const rr_snapshot_t *s = NULL;
	uint64_t off = 0;
	uint64_t last = 0;
	uint32_t id = 0;
	bool done = false;
	int leader = -1;

	retention_check_ms = 1000;
	CHECK(new_ports() == 0);
	CHECK(start_all() == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(wait_for(snapshot_to, leader, last, 15000) == 0);
	CHECK(rr_snapshot_acquire(srv[leader], RR_GROUP_DEFAULT_ID, &s) == RR_OK);
	CHECK(s->stream_len <= JOIN_STREAM_MAX);

	/* The commit time moves on, so the old files are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, id, 99, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (int round = 0; round < 150; round++) {
		int followers = 1;

		tick_for(100);

		for (int i = 0; i < NODES; i++) {
			if (i != leader) {
				followers = followers && node_cut(i);
			}
		}

		if (followers) {
			break;
		}
	}

	for (int i = 0; i < NODES; i++) {
		if (i != leader) {
			CHECK(node_cut(i));
		}
	}

	/* Two more passes of retention on the leader: the held files stay. */
	tick_for(2500);
	CHECK(!node_cut(leader));

	while (!done) {
		size_t n = 0;

		CHECK(rr_snapshot_read(srv[leader], s, off, buf + off, 4096, &n, &done) == RR_OK);
		off += n;
	}

	CHECK(off == s->stream_len);
	rr_snapshot_release(srv[leader], RR_GROUP_DEFAULT_ID);

	for (int round = 0; round < 150 && !node_cut(leader); round++) {
		tick_for(100);
	}

	CHECK(node_cut(leader));
	retention_check_ms = 0;
	return 0;
}

static int make_keks(void)
{
	rr_file_unlink(ROOT "/kek.bin");
	rr_file_unlink(ROOT "/kek4.bin");
	CHECK(rr_crypto_create_kek(ROOT "/kek.bin") == RR_OK);
	CHECK(rr_crypto_create_kek(ROOT "/kek4.bin") == RR_OK);
	return 0;
}

/*
 * The cluster encrypts with one KEK and the joiner has another: the snapshot carries the keys of
 * the files, the joiner wraps them under its own KEK and reads the data. A joiner with no KEK
 * refuses the stream of an encrypted topic and stays empty.
 */
static int test_join_keys(void)
{
	static uint8_t stream[JOIN_STREAM_MAX];
	uint8_t kek4[RR_KEY_BYTES];
	uint64_t index = 0;
	uint64_t term = 0;
	uint64_t last = 0;
	uint64_t records = 0;
	uint32_t topic_id = 0;
	size_t len = 0;
	size_t seg = 0;
	rr_status_t st;
	size_t count = 0;
	int leader = -1;

	use_kek = true;
	CHECK(make_keks() == 0);
	CHECK(compacted_cluster(&leader, &topic_id) == 0);

	/* A node with no KEK refuses the encrypted topic of the stream. */
	CHECK(join_cut_default(false) == 0);
	CHECK(leader_stream(leader, stream, &len, &index, &term, &seg) == 0);
	st = feed_ops(srv[3], stream, len);
	CHECK(st == RR_ERR_INVALID);
	CHECK(staging_gone() == 0 && joiner_empty() == 0);

	int32_t gone = node_id_of(3);
	int cl = -1;

	stop_joiner();
	rm_tree(ROOT "/n4");

	/* The add may still be in progress: the remove is taken once it is done. */
	for (uint64_t end = now_ms() + rrt_ms(30000);
	     (cl = cluster_leader()) < 0 || rr_server_member_remove(srv[cl], gone) != RR_OK;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	for (uint64_t end = now_ms() + rrt_ms(30000); voting_of(cl, gone, &count) >= 0; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	/* A node with its own KEK joins and reads the data. */
	CHECK(make_joiner() == 0);
	CHECK(join_and_promote(leader) == 0);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, topic_id, 250, 900, &last) == 0);
	CHECK(wait_applied(last, 30000) == 0);
	CHECK(rr_crypto_load_kek(ROOT "/kek4.bin", kek4) == RR_OK);
	count_kek = kek4;
	CHECK(node_records(3, &records) == 0 && records == 61);
	count_kek = NULL;
	use_kek = false;
	return 0;
}

#ifdef RR_TEST_HOOKS
/* What each running node holds of group 2, for a wait that ran out. */
static void print_group(size_t topics, size_t members)
{
	fprintf(stderr, "group 2: waited for %zu topics, %zu members and one leader\n", topics,
	        members);

	for (int i = 0; i < SLOTS; i++) {
		static rr_server_test_group_t t;

		if (srv[i] == NULL) {
			continue;
		}

		rr_status_t st = rr_server_test_group(srv[i], 2, &t);

		if (st != RR_OK) {
			fprintf(stderr, "  node %d (id %d): no group 2, status %d\n", i + 1,
			        (int) node_id_of(i), (int) st);
			continue;
		}

		fprintf(stderr,
		        "  node %d (id %d): leader %d, term %llu, applied %llu, topics %zu, members", i + 1,
		        (int) node_id_of(i), (int) t.leader, (unsigned long long) t.term,
		        (unsigned long long) t.applied, t.topics);

		for (size_t j = 0; j < t.member_count; j++) {
			fprintf(stderr, " %d%s", (int) t.members[j].id, t.members[j].voting ? "v" : "n");
		}

		fprintf(stderr, "\n");
	}
}

/* Tick until every running node has group 2 with these topics, and one leader of it. */
static int wait_group(size_t topics, size_t members, int *leader)
{
	uint64_t end = now_ms() + rrt_ms(30000);
	int all = 0;

	while (!all) {
		bool late = now_ms() >= end;

		if (late) {
			print_group(topics, members);
		}

		CHECK(!late);
		CHECK(tick_all() == 0);
		all = 1;
		*leader = -1;

		for (int i = 0; i < SLOTS; i++) {
			static rr_server_test_group_t t;

			if (srv[i] == NULL) {
				continue;
			}

			if (rr_server_test_group(srv[i], 2, &t) != RR_OK || t.topics != topics ||
			    t.member_count != members) {
				all = 0;
			} else if (t.leader) {
				*leader = i;
			}
		}

		all = all && *leader >= 0;
		sleep_ms(1);
	}

	return 0;
}

/* Commit one message in a data group and wait until every running node but skip has applied it. */
static int commit_except(int leader, uint32_t group, uint32_t topic_id, uint8_t key, int skip,
                         uint64_t *at)
{
	static const uint8_t value[1] = {7};
	uint8_t buf[256];
	rr_txn_msg_t m = {.topic_id = topic_id};
	rr_txn_payload_t p = {1, key, 1000u * key, &m, 1};
	uint64_t end = guard_ms() + rrt_ms(20000);
	uint64_t index = 0;
	size_t len = 0;
	int all = 0;

	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_server_test_propose(srv[leader], group, RR_TXLOG_COMMIT, buf, len, &index) == RR_OK);

	while (!all) {
		CHECK(guard_ms() < end);
		CHECK(step() == 0);
		all = 1;

		for (int i = 0; i < SLOTS; i++) {
			static rr_server_test_group_t t;

			if (srv[i] != NULL && i != skip &&
			    (rr_server_test_group(srv[i], group, &t) != RR_OK || t.applied < index)) {
				all = 0;
			}
		}
	}

	*at = index;
	return 0;
}

/* Commit one message in a data group and wait until every running node has applied it. */
static int commit_in(int leader, uint32_t group, uint32_t topic_id, uint8_t key, uint64_t *at)
{
	return commit_except(leader, group, topic_id, key, -1, at);
}

/* Commit one message in group 2 and wait until every running node has applied it. */
static int commit_group(int leader, uint32_t topic_id, uint8_t key)
{
	uint64_t at = 0;

	return commit_in(leader, 2, topic_id, key, &at);
}

/*
 * A founder of a cluster of four is dropped, loses its disk and is added again. The old cluster
 * entry that made group 2 lists it as a voter, but it must join the group, not found it. With
 * stop, its cluster apply halts there for a while first: group 2 must not open on it then.
 */
static int readd_node(int gone, size_t topics, uint32_t topic_id, uint64_t stop)
{
	static rr_server_test_group_t t;
	char dir[64];
	int cl = -1;
	int leader = -1;
	int g2 = -1;

	rr_server_destroy(srv[gone]);
	srv[gone] = NULL;
	CHECK(wait_leader(&leader) == 0 && wait_group(topics, NODES + 1, &g2) == 0);
	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_member_remove(srv[cl], node_id_of(gone)) == RR_OK);
	CHECK(wait_group(topics, NODES, &g2) == 0);
	CHECK(wait_member_count(leader, NODES, 30000) == 0);

	/* The joiner takes its member list from one of these nodes: none may still list it. */
	for (int i = 0; i < SLOTS; i++) {
		uint64_t limit = now_ms() + rrt_ms(30000);

		while (srv[i] != NULL && (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) != RR_OK ||
		                          t.member_count != NODES)) {
			CHECK(now_ms() < limit);
			CHECK(tick_all() == 0);
		}
	}

	snprintf(dir, sizeof(dir), ROOT "/n%d", gone + 1);
	rm_tree(dir);
	CHECK(rr_dir_create(dir) == RR_OK);
	make_config(gone);
	CHECK(rr_server_create(&cfgs[gone], &srv[gone]) == RR_OK);
	CHECK(join_forming(gone) == 0);
	rr_server_test_cluster_apply_stop(srv[gone], stop);
	cl = cluster_leader();
	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(gone), "127.0.0.1", ports[gone], false) ==
	      RR_OK);

	uint64_t end = now_ms() + rrt_ms(30000);

	if (stop != 0) {
		/* Below the join floor the cluster state lacks the joined node, so the copy would too. */
		while (rr_server_test_group(srv[gone], RR_GROUP_CLUSTER_ID, &t) != RR_OK ||
		       t.applied < stop) {
			CHECK(now_ms() < end);
			CHECK(tick_all() == 0);
		}

		CHECK(t.applied == stop);
		tick_for(1000);
		CHECK(rr_server_test_group(srv[gone], 2, &t) != RR_OK);
		rr_server_test_cluster_apply_stop(srv[gone], 0);
		end = now_ms() + rrt_ms(30000);
	}

	while (rr_server_test_group(srv[gone], 2, &t) != RR_OK) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
	}

	for (size_t j = 0; j < t.member_count; j++) {
		CHECK(t.members[j].id != node_id_of(gone) || !t.members[j].voting);
	}

	/* A floor is saved, so it gives no vote before it has caught up. A founder has none. */
	rr_vote_t vote;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/2", gone + 1);
	rr_vote_init(&vote, 2);
	CHECK(rr_vote_load(dir, &vote) == RR_OK && vote.join_floor != 0);

	CHECK(wait_group(topics, NODES + 1, &g2) == 0);
	return commit_group(g2, topic_id, 5);
}

static int readd_founder(uint32_t topic_id, uint64_t stop)
{
	int cl = cluster_leader();

	CHECK(cl >= 0);
	return readd_node(bystander(cl, cl), 2, topic_id, stop);
}

/* A second data group starts on every node, survives a restart, and reaches a node that joins. */
static int test_second_group(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t more = {.name = "refunds", .partition_count = 1, .group = "billing"};
	uint64_t index = 0;
	uint64_t made = 0;
	uint32_t bills = 0;
	uint32_t id = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(rr_server_test_group(srv[g2], 2, &t) == RR_OK && t.row_changed != 0);
	made = t.row_changed;
	CHECK(commit_group(g2, bills, 1) == 0);

	for (int i = 0; i < NODES; i++) {
		/* The topic is in its own group only, and every founder votes there. */
		CHECK(rr_server_test_group(srv[i], 1, &t) == RR_OK && t.topics == 0);
		CHECK(rr_server_topic_find(srv[i], "bills", &id) == RR_OK && id == bills);
		CHECK(rr_server_test_group(srv[i], 2, &t) == RR_OK);

		for (size_t j = 0; j < t.member_count; j++) {
			CHECK(t.members[j].voting);
		}
	}

	int cl = cluster_leader();

	CHECK(cl >= 0);
	spec.name = "again";
	CHECK(rr_server_topic_create(srv[cl], &spec, &id, &index) == RR_ERR_EXISTS);
	spec.group = "none";
	spec.create_group = false;
	CHECK(rr_server_topic_create(srv[cl], &spec, &id, &index) == RR_ERR_NOT_FOUND);
	CHECK(new_topic(&more, &id, &index) == 0);
	CHECK(wait_group(2, NODES, &g2) == 0);

	/* A restart brings the group back. */
	rr_server_destroy(srv[g2]);
	srv[g2] = NULL;
	CHECK(rr_server_create(&cfgs[g2], &srv[g2]) == RR_OK);
	CHECK(wait_group(2, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 2) == 0);

	/* A node that joins gets the group too. */
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(2, NODES + 1, &g2) == 0);
	CHECK(commit_group(g2, bills, 4) == 0);
	return readd_founder(bills, made);
}

static int copy_file(const char *from, const char *to);

/*
 * Node 4 joins after group 2 was made and gets a copy of it, then crashes before a cluster
 * checkpoint passes its join floor. Its cluster apply stops below the floor: the copy opens anyway.
 */
static int copy_behind_floor(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t more = {.name = "refunds", .partition_count = 1, .group = "billing"};
	uint64_t index = 0;
	uint64_t made = 0;
	uint32_t bills = 0;
	uint32_t id = 0;
	int leader = -1;
	int g2 = -1;
	rr_meta_t m;
	rr_path_kind_t kind = RR_PATH_OTHER;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(rr_server_test_group(srv[g2], 2, &t) == RR_OK && t.row_changed != 0);
	made = t.row_changed;
	CHECK(new_topic(&more, &id, &index) == 0);
	CHECK(make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(2, NODES + 1, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);

	/* A crash: the saved states stay as they were, with no final checkpoint. */
	CHECK(rr_path_kind(ROOT "/n4/txlog/2.held", &kind) == RR_ERR_NOT_FOUND);
	CHECK(copy_file(ROOT "/n4/txlog/0/meta.mta", ROOT "/n4/cluster.mta") == 0);
	CHECK(copy_file(ROOT "/n4/txlog/2/meta.mta", ROOT "/n4/g2.mta") == 0);
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(copy_file(ROOT "/n4/cluster.mta", ROOT "/n4/txlog/0/meta.mta") == 0);
	CHECK(copy_file(ROOT "/n4/g2.mta", ROOT "/n4/txlog/2/meta.mta") == 0);
	CHECK(rr_file_unlink(ROOT "/n4/txlog/2.held") == RR_OK);
	CHECK(rr_meta_load(ROOT "/n4/txlog/0", RR_GROUP_CLUSTER_ID, &m) == RR_OK);

	uint64_t saved = m.applied_index;
	rr_vote_t vote;

	rr_meta_free(&m);
	rr_vote_init(&vote, RR_GROUP_CLUSTER_ID);
	CHECK(rr_vote_load(ROOT "/n4/txlog/0", &vote) == RR_OK);
	CHECK(vote.join_floor > made && vote.join_floor != UINT64_MAX && saved <= made);
	CHECK(rr_path_kind(ROOT "/n4/txlog/2", &kind) == RR_OK);
	CHECK(rr_path_kind(ROOT "/n4/txlog/2.deleting", &kind) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	rr_server_test_cluster_apply_stop(srv[3], made);

	uint64_t end = now_ms() + rrt_ms(30000);

	while (rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) != RR_OK || t.applied < made) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
	}

	CHECK(t.applied == made);

	/* Below its join floor a node still opens a group it holds a copy of. */
	while (rr_server_test_group(srv[3], 2, &t) != RR_OK) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
	}

	CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.applied == made);
	rr_server_test_cluster_apply_stop(srv[3], 0);
	CHECK(wait_group(2, NODES + 1, &g2) == 0);
	return commit_group(g2, bills, 2);
}

static int test_group_copy_behind_floor(void)
{
	checkpoint_ms = 3600000;

	int rc = copy_behind_floor();

	checkpoint_ms = 0;
	return rc;
}

/* How node i lists itself in group 2: 1 voting, 0 not, -1 no row. */
static int own_vote(int i)
{
	static rr_server_test_group_t t;

	if (rr_server_test_group(srv[i], 2, &t) != RR_OK) {
		return -1;
	}

	for (size_t j = 0; j < t.member_count; j++) {
		if (t.members[j].id == node_id_of(i)) {
			return t.members[j].voting ? 1 : 0;
		}
	}

	return -1;
}

/*
 * A voter of group 2 restarts and catches up. Then it is the only node with the whole log: with one
 * other voter up, it must be elected.
 */
static int test_kept_group_vote(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t bills = 0;
	int leader = -1;
	int y = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &y) == 0);
	CHECK(commit_group(y, bills, 1) == 0);

	int l = bystander(y, y);

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(wait_group(1, NODES, &y) == 0);

	if (y == l) {
		y = bystander(l, l);
		CHECK(transfer_group(2, "billing", y) == 0);
	}

	int x = bystander(y, l);

	CHECK(commit_group(y, bills, 2) == 0);
	CHECK(own_vote(l) == 1);

	/* x misses entries that the leader and the restarted node commit: two of three voters. */
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(commit_group(y, bills, 3) == 0);
	CHECK(commit_group(y, bills, 4) == 0);

	/* The leader goes, x returns: x and the restarted node are a majority. */
	rr_server_destroy(srv[y]);
	srv[y] = NULL;
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);

	uint64_t end = now_ms() + rrt_ms(30000);
	int led = 0;

	while (!led && now_ms() < end) {
		CHECK(tick_all() == 0);
		led = rr_server_test_group(srv[l], 2, &t) == RR_OK && t.leader;
		sleep_ms(1);
	}

	CHECK(led);
	return commit_group(l, bills, 5);
}

static int group_files(int i)
{
	rr_path_kind_t kind;
	char path[96];

	snprintf(path, sizeof(path), ROOT "/n%d/txlog/2", i + 1);
	return rr_path_kind(path, &kind) == RR_OK;
}

/* 1 when node i has the held mark of the group. */
static int held(int i, unsigned group)
{
	rr_path_kind_t kind;
	char path[96];

	snprintf(path, sizeof(path), ROOT "/n%d/txlog/%u.held", i + 1, group);
	return rr_path_kind(path, &kind) == RR_OK;
}

/* 1 when every running node has group 3 open. */
static int has_group3(void)
{
	static rr_server_test_group_t t;

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] != NULL && rr_server_test_group(srv[i], 3, &t) != RR_OK) {
			return 0;
		}
	}

	return 1;
}

/* 1 when node i has its mark of group 2, and neither the group open nor its log folder. */
static int refused(int i)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], 2, &t) == RR_ERR_NOT_FOUND && held(i, 2) && !group_files(i);
}

/* Keep node i's saved cluster state of this moment aside. */
static int keep_cluster_state(int i)
{
	char from[96];
	char to[96];

	snprintf(from, sizeof(from), ROOT "/n%d/txlog/0/meta.mta", i + 1);
	snprintf(to, sizeof(to), ROOT "/c%d", i + 1);
	CHECK(rr_dir_create(to) == RR_OK);
	snprintf(to, sizeof(to), ROOT "/c%d/meta.mta", i + 1);
	return copy_file(from, to);
}

/* Put it back, as a crash before the next checkpoint leaves it. vote.mta keeps the newest vote. */
static int old_cluster_state(int i)
{
	char now[96];
	char file[96];

	snprintf(now, sizeof(now), ROOT "/n%d/txlog/0/meta.mta", i + 1);
	snprintf(file, sizeof(file), ROOT "/c%d/meta.mta", i + 1);
	return copy_file(file, now);
}

/* 1 when node i keeps the mark of the default group and does not open it: the copy is lost. */
static int held_out(int i)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], RR_GROUP_DEFAULT_ID, &t) == RR_ERR_NOT_FOUND && held(i, 1);
}

/* 1 when node i's saved state of the default group still reads as a lost copy. */
static int default_lost(int i)
{
	char dir[96];
	rr_meta_t m;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);

	rr_status_t st = rr_meta_load(dir, 1, &m);
	int lost = st == RR_ERR_NOT_FOUND || (st == RR_OK && m.member_count == 0);

	rr_meta_free(&m);
	return lost && held(i, 1);
}

/*
 * A voter that lost the default group's folders stays up and holds the group out: it is not
 * forming, takes no founding and nothing of the group from the others, and says how to repair it.
 * Its other group and its cluster vote go on. Dropped, wiped and added again, it is a member.
 */
/*
 * Tick until node x reports itself and every other running node keeps a report of it with exactly
 * these data groups as not open: degraded with that reason alone, or ok with none.
 */
static int wait_not_open(int x, const uint32_t *ids, uint16_t count)
{
	static rr_server_test_report_t r;
	uint8_t want = count != 0 ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK;
	uint32_t why = count != 0 ? RR_NET_HEALTH_GROUP_NOT_OPEN : 0u;

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		uint8_t state = 9;
		uint32_t reasons = 9;
		bool same = rr_server_node_health(srv[x], node_id_of(x), &state, &reasons) == 1 &&
		            state == want && reasons == why;

		CHECK(now_ms() < end);

		for (int i = 0; i < SLOTS && same; i++) {
			if (i == x || srv[i] == NULL) {
				continue;
			}

			same = rr_server_test_peer_report(srv[i], node_id_of(x), &r) == RR_OK &&
			       r.health.state == want && r.health.reasons == why &&
			       r.health.affected_count == count &&
			       memcmp(r.health.affected, ids, count * sizeof(ids[0])) == 0 &&
			       rr_server_node_health(srv[i], node_id_of(x), &state, &reasons) == 1 &&
			       state == want && reasons == why;
		}

		if (same) {
			return 0;
		}
	}
}

static int test_lost_default_group(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t audit = {.name = "audit", .partition_count = 2};
	uint64_t index = 0;
	uint64_t last = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t audit_id = 0;
	size_t count = 0;
	int leader = -1;
	int y = -1;
	char path[96];

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(commit_msg(leader, 1, 1, 1, &last) == 0 && wait_applied(last, 15000) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &y) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(1, NODES + 1, &y) == 0);
	CHECK(commit_group(y, bills, 1) == 0);
	CHECK(wait_leader(&leader) == 0);

	int l = bystander(leader, y);

	for (uint64_t end = now_ms() + rrt_ms(20000); !held(l, 1); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/1", l + 1);
	rm_tree(path);
	snprintf(path, sizeof(path), ROOT "/n%d/topics/1", l + 1);
	rm_tree(path);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(held_out(l) && atomic_load(&watch_seen[8]) == 1);

	/* A later try says it again. The node is not forming and the others keep its link. */
	tick_for(6000);
	CHECK(held_out(l) && atomic_load(&watch_seen[8]) >= 2 && atomic_load(&watch_seen[8]) <= 4);
	CHECK(atomic_load(&watch_seen[9]) == 0 && atomic_load(&watch_seen[10]) == 0);
	CHECK(atomic_load(&watch_seen[11]) == 0);

	/* The messages of the lost group close no link: the other groups of the node use it. */
	CHECK(atomic_load(&watch_seen[15]) == 0);

	/* A founding that names it is refused: it holds no list. */
	rrt_found_t *f = NULL;
	uint16_t list[NODES] = {ports[l], ports[(l + 1) % NODES], ports[(l + 2) % NODES]};
	int rc = 0;
	int done = 0;

	CHECK(rrt_found_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", list, NODES, 3,
	                      &f) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !done; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		done = rrt_found_poll(f, &rc);
	}

	rrt_found_free(f);
	watch_stop();
	CHECK(rc != 0 && atomic_load(&watch_seen[12]) == 0);

	/* It takes no snapshot of the group either. */
	static const uint8_t chunk[100];

	CHECK(rr_server_snapshot_store(srv[l], RR_GROUP_DEFAULT_ID, 1, 0, chunk, sizeof(chunk),
	                               false) == RR_ERR_NOT_FOUND);

	/* The others still count it as a voter of the default group, and commit without it. */
	CHECK(wait_leader(&leader) == 0 && leader != l);
	CHECK(rr_server_test_group(srv[leader], 1, &t) == RR_OK && t.member_count == NODES + 1);

	for (size_t j = 0; j < t.member_count; j++) {
		CHECK(t.members[j].id != node_id_of(l) || t.members[j].voting);
	}

	CHECK(commit_msg(leader, 1, 2, 2, &at) == 0);

	for (int i = 0; i < SLOTS; i++) {
		for (uint64_t end = now_ms() + rrt_ms(20000);
		     i != l && rr_server_applied_index(srv[i], RR_GROUP_DEFAULT_ID) < at; sleep_ms(1)) {
			CHECK(now_ms() < end && tick_all() == 0);
		}
	}

	CHECK(held_out(l));

	/* The lost group is reported as not open; the node stays a target for its other group. */
	static rr_net_group_info_t info;
	const uint32_t lost[1] = {RR_GROUP_DEFAULT_ID};

	CHECK(wait_not_open(l, lost, 1) == 0);
	CHECK(group_info(leader, "default", &info) == 0);
	CHECK(member_flags(&info, l) >= 0 &&
	      ((uint32_t) member_flags(&info, l) & RR_NET_NODE_GROUP_NOT_OPEN) != 0);

	/* Its cluster group follows, and its other group follows, votes and can lead. */
	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_create(srv[cl], &audit, &audit_id, &index) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_applied_index(srv[l], RR_GROUP_CLUSTER_ID) < index; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(voting_of(l, node_id_of(l), &count) == 1);
	CHECK(commit_group(y, bills, 2) == 0);
	CHECK(own_vote(l) == 1 && transfer_group(2, "billing", l) == 0);
	CHECK(commit_group(l, bills, 3) == 0);
	CHECK(transfer_group(2, "billing", y) == 0);

	/* A clean stop leaves the copy lost: the next start holds it out again. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(default_lost(l));
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(held_out(l));
	tick_for(1000);
	CHECK(held_out(l));

	/*
	 * With its cluster copy gone too, and group 2's folder, the marks of its data groups alone
	 * still keep it from forming.
	 */
	rr_path_kind_t kind;
	char mark[96];
	char g2[96];

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/0", l + 1);
	snprintf(mark, sizeof(mark), ROOT "/n%d/txlog/0.held", l + 1);
	snprintf(g2, sizeof(g2), ROOT "/n%d/txlog/2", l + 1);
	CHECK(held(l, 2));
	CHECK(rr_file_rename(path, ROOT "/away-0") == RR_OK);
	CHECK(rr_file_rename(mark, ROOT "/away-0.held") == RR_OK);
	CHECK(rr_file_rename(g2, ROOT "/away-2") == RR_OK);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	watch_stop();
	CHECK(held_out(l) && atomic_load(&watch_seen[9]) == 0 && atomic_load(&watch_seen[14]) == 1);
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	rm_tree(path);
	rm_tree(g2);
	CHECK(rr_path_kind(mark, &kind) == RR_ERR_NOT_FOUND || rr_file_unlink(mark) == RR_OK);
	CHECK(rr_file_rename(ROOT "/away-0", path) == RR_OK);
	CHECK(rr_file_rename(ROOT "/away-0.held", mark) == RR_OK);
	CHECK(rr_file_rename(ROOT "/away-2", g2) == RR_OK);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(held_out(l));

	/* The repair. */
	CHECK(readd_node(l, 1, bills, 0) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     rr_server_test_group(srv[l], 1, &t) != RR_OK || t.member_count != NODES + 1 ||
	     t.applied < at || !held(l, 1);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

/*
 * A member that lost the default group's folders together with the held mark takes the group for a
 * new copy: it is not forming, takes no founding, and joins the group again from the others.
 */
static int test_lost_default_no_mark(void)
{
	uint64_t last = 0;
	int leader = -1;
	char path[96];

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(commit_msg(leader, 1, 1, 1, &last) == 0 && wait_applied(last, 15000) == 0);

	int l = bystander(leader, leader);

	for (uint64_t end = now_ms() + rrt_ms(20000); !held(l, 1); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/1", l + 1);
	rm_tree(path);
	snprintf(path, sizeof(path), ROOT "/n%d/topics/1", l + 1);
	rm_tree(path);
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/1.held", l + 1);
	CHECK(rr_file_unlink(path) == RR_OK);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	tick_for(2000);
	CHECK(wait_for(seen, 13, 1, 15000) == 0);
	CHECK(atomic_load(&watch_seen[13]) == 1 && atomic_load(&watch_seen[8]) == 0);
	CHECK(atomic_load(&watch_seen[9]) == 0 && atomic_load(&watch_seen[10]) == 0);
	CHECK(atomic_load(&watch_seen[11]) == 0);

	/* A founding that names it is refused: it holds no list. */
	rrt_found_t *f = NULL;
	uint16_t list[NODES] = {ports[l], ports[(l + 1) % NODES], ports[(l + 2) % NODES]};
	int rc = 0;
	int done = 0;

	CHECK(rrt_found_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", list, NODES, 3,
	                      &f) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !done; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		done = rrt_found_poll(f, &rc);
	}

	rrt_found_free(f);
	watch_stop();
	CHECK(rc != 0 && atomic_load(&watch_seen[12]) == 0);

	/* It has the group's log again, and the mark of its new copy. */
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, 1, 2, 2, &last) == 0 && wait_applied(last, 30000) == 0);
	CHECK(rr_server_applied_index(srv[l], RR_GROUP_DEFAULT_ID) >= last);

	for (uint64_t end = now_ms() + rrt_ms(20000); !held(l, 1); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

/*
 * A founding commit saves the cluster member list and nothing else: a node that stops before its
 * restart is a member at the next start, not forming, and add-node brings it in.
 */
static int test_found_commit_cut(void)
{
	rr_meta_t m;
	uint64_t last = 0;
	int leader = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(make_joiner() == 0);
	stop_joiner();

	rr_meta_init(&m, 0);
	m.member_count = NODES + 1;

	for (int i = 0; i <= NODES; i++) {
		m.members[i].id = (uint32_t) node_id_of(i);
		m.members[i].voting = i < NODES ? 1 : 0;
		m.members[i].read_only = i < NODES ? 0 : 1;
		m.members[i].port = ports[i];
		snprintf(m.members[i].host, sizeof(m.members[i].host), "127.0.0.1");
	}

	rr_status_t st = rr_meta_save(ROOT "/n4/txlog/0", &m);

	rr_meta_free(&m);
	CHECK(st == RR_OK);
	watch_start();
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	tick_for(1000);
	watch_stop();
	CHECK(atomic_load(&watch_seen[9]) == 0 && atomic_load(&watch_seen[10]) == 0);

	int cl = cluster_leader();
	size_t count = 0;

	CHECK(cl >= 0);
	CHECK(rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], false) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(60000);
	     voting_of(cl, node_id_of(3), &count) != 1 && (cl = cluster_leader()) >= 0; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, 1, 1, 1, &last) == 0 && wait_applied(last, 30000) == 0);
	CHECK(rr_server_applied_index(srv[3], RR_GROUP_DEFAULT_ID) >= last);
	return 0;
}

/* 1 when node i runs the cluster group as an empty copy that takes no part. */
static int cluster_held_out(int i)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.member_count == 1 &&
	       !t.members[0].voting && t.applied == 0 && !t.leader && held(i, 0);
}

/* The number of topics in node i's cluster table. */
static size_t cluster_topics(int i)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK ? t.topics : 0;
}

/*
 * A cluster voter that lost the cluster group's folder holds the group out and gives no vote. Voter
 * x is down while the leader y and voter l commit the topic "audit". Then l loses the folder, y
 * goes and x returns: x lacks the entry and must not be elected with l's vote. When y is back, the
 * entry is still there. With the held mark lost too, the node is not held out: it joins the group
 * again without a vote, and gives none before it has the log.
 */
static int held_out_answers(int l);

static int lost_cluster(bool mark)
{
	rr_server_topic_spec_t audit = {.name = "audit", .partition_count = 2};
	rr_server_topic_spec_t third = {.name = "third", .partition_count = 1};
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t id = 0;
	uint32_t third_id = 0;
	size_t count = 0;
	int leader = -1;
	char path[96];

	/* No checkpoint runs: the mark of the cluster group is there from the start as a member. */
	checkpoint_ms = 3600000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(held(i, 0));
	}

	/* A start from a saved member list writes the mark, with no checkpoint. */
	rr_server_destroy(srv[0]);
	srv[0] = NULL;
	CHECK(rr_file_unlink(ROOT "/n1/txlog/0.held") == RR_OK);
	CHECK(rr_server_create(&cfgs[0], &srv[0]) == RR_OK && held(0, 0));
	CHECK(wait_leader(&leader) == 0);
	checkpoint_ms = 0;
	CHECK(create_topic("orders", &last) == 0);

	int y = cluster_leader();

	CHECK(y >= 0);

	int x = bystander(y, y);
	int l = bystander(y, x);

	/* The node with the lower id dials: x dials l, which refuses its links once it is held out. */
	if (node_id_of(x) > node_id_of(l)) {
		int t = x;

		x = l;
		l = t;
	}

	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(new_topic(&audit, &id, &index) == 0 && id == 2);
	CHECK(cluster_topics(y) == 2 && cluster_topics(l) == 2);
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/0", l + 1);
	rm_tree(path);

	if (!mark) {
		snprintf(path, sizeof(path), ROOT "/n%d/txlog/0.held", l + 1);
		CHECK(rr_file_unlink(path) == RR_OK);
	}

	rr_server_destroy(srv[y]);
	srv[y] = NULL;

	watch_start();
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	if (mark) {
		CHECK(cluster_held_out(l) && atomic_load(&watch_seen[8]) == 1);
	} else {
		CHECK(voting_of(l, node_id_of(l), &count) == 0 && count == NODES);
		CHECK(atomic_load(&watch_seen[14]) == 1 && atomic_load(&watch_seen[8]) == 0);
	}

	/* Two of three voters are up, and no leader comes: the only copy with the entry is down. */
	for (uint64_t end = now_ms() + rrt_ms(8000); now_ms() < end; sleep_ms(1)) {
		CHECK(tick_all() == 0);
		CHECK(!rr_server_is_leader(srv[x], RR_GROUP_CLUSTER_ID) &&
		      !rr_server_is_leader(srv[l], RR_GROUP_CLUSTER_ID));
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[9]) == 0 && cluster_topics(x) == 1);

	if (mark) {
		CHECK(cluster_held_out(l) && atomic_load(&watch_seen[8]) >= 2);

		/* x doubles its rest before each new dial: a flat 500 ms gives two links a second. */
		CHECK(atomic_load(&watch_seen[16]) >= 1);
		CHECK((uint64_t) atomic_load(&watch_seen[16]) <= rrt_ms(8000) / 1000);

		/* A clean stop leaves the copy lost: the next start holds it out again. */
		rr_server_destroy(srv[l]);
		srv[l] = NULL;
		CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
		CHECK(cluster_held_out(l));
	} else {
		CHECK(atomic_load(&watch_seen[15]) == 0);
	}

	/* y is back: the entry is kept, and the next topic takes the next id. */
	CHECK(rr_server_create(&cfgs[y], &srv[y]) == RR_OK);

	int cl = cluster_leader();

	CHECK(cl >= 0 && cl != l);

	/* With no topic or ACL table, the held-out node answers what a client retries elsewhere. */
	if (mark) {
		CHECK(held_out_answers(l) == 0);
	}

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     cluster_topics(x) != 2 || cluster_topics(y) != 2 || (!mark && cluster_topics(l) != 2);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_status_t st = RR_ERR_TIMEOUT;

	for (uint64_t end = now_ms() + rrt_ms(10000); st == RR_ERR_TIMEOUT || st == RR_ERR_EXT_MISSING;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		cl = cluster_leader();
		CHECK(cl >= 0);
		st = rr_server_topic_create(srv[cl], &third, &third_id, &index);
	}

	CHECK(st == RR_OK && third_id == 3);
	CHECK(mark ? cluster_held_out(l) : voting_of(l, node_id_of(l), &count) == 0);
	return 0;
}

typedef struct {
	const char *from;
	const char *to;
} copy_dir_t;

static rr_status_t copy_visit(const char *name, void *ctx)
{
	const copy_dir_t *d = ctx;
	char from[256];
	char to[256];

	snprintf(from, sizeof(from), "%s/%s", d->from, name);
	snprintf(to, sizeof(to), "%s/%s", d->to, name);
	return copy_file(from, to) == 0 ? RR_OK : RR_ERR_IO;
}

/* Copy the files of a folder that holds no folder; to is made empty first. */
static int copy_flat_dir(const char *from, const char *to)
{
	copy_dir_t d = {.from = from, .to = to};

	rm_tree(to);
	CHECK(rr_dir_create_all(to) == RR_OK);
	CHECK(rr_dir_list(from, copy_visit, &d) == RR_OK);
	return 0;
}

typedef enum conflict_mode { CONFLICT_RESTART, CONFLICT_LIVE, CONFLICT_CRASH } conflict_mode_t;

/*
 * A copy that disagrees with the cluster on a committed entry stops with an ERROR that says why.
 * The unsupported restore makes one: voter x gets an old copy of its cluster group back after it
 * acked "audit" with the leader y alone. x and l then commit another entry in its place, and y
 * holds "audit" as committed: restarted from its checkpoint, live behind a cut, or restarted after
 * a crash with "audit" past its checkpoint, where only its synced mark knows it was committed.
 */
static int committed_conflict(conflict_mode_t mode)
{
	bool live = mode == CONFLICT_LIVE;

	rr_server_topic_spec_t audit = {.name = "audit", .partition_count = 2};
	rr_server_topic_spec_t third = {.name = "third", .partition_count = 1};
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t id = 0;
	uint32_t third_id = 0;
	int leader = -1;
	char dir[96];

	/* Live or crashed, y keeps "audit" in its log: no checkpoint moves the log floor past it. */
	checkpoint_ms = mode != CONFLICT_RESTART ? 3600000 : 0;
	mark_every_sync = mode == CONFLICT_CRASH;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	checkpoint_ms = 0;
	mark_every_sync = false;
	CHECK(create_topic("orders", &last) == 0);

	int y = cluster_leader();

	CHECK(y >= 0);

	int x = bystander(y, y);
	int l = bystander(y, x);

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/0", x + 1);
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_flat_dir(dir, ROOT "/copy0") == 0);
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(new_topic(&audit, &id, &index) == 0 && id == 2 && cluster_topics(x) == 2);

	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_flat_dir(ROOT "/copy0", dir) == 0);
	rm_tree(ROOT "/copy0");

	if (live) {
		rr_server_test_cut_group(srv[y], RR_GROUP_CLUSTER_ID, true);
	} else if (mode == CONFLICT_CRASH) {
		CHECK(rr_server_checkpoint_index(srv[y], RR_GROUP_CLUSTER_ID) < index);
		rr_server_test_crash_close(srv[y]);
		srv[y] = NULL;
	} else {
		rr_server_destroy(srv[y]);
		srv[y] = NULL;
	}

	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK && cluster_topics(x) == 1);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	rr_status_t st = RR_ERR_TIMEOUT;

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     st == RR_ERR_TIMEOUT || st == RR_ERR_EXT_MISSING || st == RR_ERR_DENIED; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);

		int cl = rr_server_is_leader(srv[x], RR_GROUP_CLUSTER_ID)   ? x
		         : rr_server_is_leader(srv[l], RR_GROUP_CLUSTER_ID) ? l
		                                                            : -1;

		if (cl >= 0) {
			st = rr_server_topic_create(srv[cl], &third, &third_id, &index);
		}
	}

	CHECK(st == RR_OK && third_id == 2);

	watch_start();

	if (live) {
		rr_server_test_cut_group(srv[y], RR_GROUP_CLUSTER_ID, false);
	} else {
		CHECK(rr_server_create(&cfgs[y], &srv[y]) == RR_OK);
	}

	/* After a crash y applies "audit" only when a leader says it is committed. */
	CHECK(mode == CONFLICT_CRASH ? cluster_topics(y) < 2 : cluster_topics(y) == 2);
	st = RR_OK;

	for (uint64_t end = now_ms() + rrt_ms(20000); st == RR_OK; sleep_ms(1)) {
		CHECK(now_ms() < end);
		CHECK(rr_server_tick(srv[x]) == RR_OK && rr_server_tick(srv[l]) == RR_OK);
		st = rr_server_tick(srv[y]);
	}

	watch_stop();
	CHECK(st == RR_ERR_CORRUPT && atomic_load(&watch_seen[24]) == 1);
	CHECK(rr_server_tick(srv[y]) == RR_ERR_IO);
	rr_server_destroy(srv[y]);
	srv[y] = NULL;
	return 0;
}

static int test_committed_conflict(void)
{
	return committed_conflict(CONFLICT_RESTART);
}

static int test_committed_conflict_live(void)
{
	return committed_conflict(CONFLICT_LIVE);
}

static int test_committed_conflict_crash(void)
{
	return committed_conflict(CONFLICT_CRASH);
}

typedef struct {
	const char *from;
	const char *to;
	int failed;
} copy_tree_t;

static int copy_tree(const char *from, const char *to);

static rr_status_t copy_tree_visit(const char *name, void *ctx)
{
	copy_tree_t *d = ctx;
	char from[256];
	char to[256];
	rr_path_kind_t kind = RR_PATH_OTHER;

	snprintf(from, sizeof(from), "%s/%s", d->from, name);
	snprintf(to, sizeof(to), "%s/%s", d->to, name);

	if (rr_path_kind(from, &kind) != RR_OK) {
		return RR_ERR_IO;
	}

	return (kind == RR_PATH_DIR ? copy_tree(from, to) : copy_file(from, to)) == 0 ? RR_OK
	                                                                              : RR_ERR_IO;
}

/* Copy a folder with its subfolders; to is made empty first. */
static int copy_tree(const char *from, const char *to)
{
	copy_tree_t d = {.from = from, .to = to};

	rm_tree(to);
	CHECK(rr_dir_create_all(to) == RR_OK);
	CHECK(rr_dir_list(from, copy_tree_visit, &d) == RR_OK);
	return 0;
}

/* Tick until node a or b leads group 2; returns its slot. */
static int wait_data_leader(int a, int b, int *out)
{
	static rr_server_test_group_t t;

	for (uint64_t end = now_ms() + rrt_ms(20000);; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);

		if (rr_server_test_group(srv[a], 2, &t) == RR_OK && t.leader) {
			*out = a;
			return 0;
		}

		if (rr_server_test_group(srv[b], 2, &t) == RR_OK && t.leader) {
			*out = b;
			return 0;
		}
	}
}

/* Tick until node n has held group out with a log line of needle; group stays closed after. */
static int wait_held(int n, uint32_t group, size_t needle)
{
	static rr_server_test_group_t t;
	uint64_t end = now_ms() + rrt_ms(20000);

	while (atomic_load(&watch_seen[needle]) == 0 ||
	       rr_server_test_group(srv[n], group, &t) == RR_OK) {
		CHECK(now_ms() < end && tick_all() == 0);
		sleep_ms(1);
	}

	for (int i = 0; i < 200; i++) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	CHECK(rr_server_test_group(srv[n], group, &t) != RR_OK);
	return 0;
}

/*
 * The committed_conflict scenario in data group 2: node y holds an entry that the other copies
 * replaced. y stays up with group 2 held out, and so after a restart; its other groups go on.
 */
static int test_data_committed_conflict(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t plain_id = 0;
	int leader = -1;
	int y = -1;
	char txlog[96];
	char topics[96];

	checkpoint_ms = 3600000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	checkpoint_ms = 0;
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &y) == 0);
	CHECK(commit_group(y, bills, 1) == 0);

	int x = bystander(y, y);
	int l = bystander(y, x);

	snprintf(txlog, sizeof(txlog), ROOT "/n%d/txlog/2", x + 1);
	snprintf(topics, sizeof(topics), ROOT "/n%d/topics/2", x + 1);
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_tree(txlog, ROOT "/copy_txlog") == 0 && copy_tree(topics, ROOT "/copy_topics") == 0);
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);

	int g2 = -1;

	CHECK(wait_group(1, NODES, &g2) == 0);

	if (g2 != y) {
		CHECK(transfer_group(2, "billing", y) == 0 && wait_group(1, NODES, &g2) == 0 && g2 == y);
	}

	/* y and x commit key 2 while l is down. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(commit_in(y, 2, bills, 2, &at) == 0);

	/* x gets its old copy back; y is cut from group 2 while x and l commit key 3 in its place. */
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_tree(ROOT "/copy_txlog", txlog) == 0 && copy_tree(ROOT "/copy_topics", topics) == 0);
	rm_tree(ROOT "/copy_txlog");
	rm_tree(ROOT "/copy_topics");
	rr_server_test_cut_group(srv[y], 2, true);
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	int nl = -1;

	CHECK(wait_data_leader(x, l, &nl) == 0);
	CHECK(commit_except(nl, 2, bills, 3, y, &at) == 0);

	watch_start();
	rr_server_test_cut_group(srv[y], 2, false);
	CHECK(wait_held(y, 2, 26) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[24]) == 1 && atomic_load(&watch_seen[26]) == 1);
	CHECK(atomic_load(&watch_seen[27]) == 0);

	/* The cluster group and group 1 go on at y. */
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(wait_leader(&leader) == 0 && commit_in(leader, 1, plain_id, 4, &at) == 0);

	/* A restart holds the group out again: the copy opens, then the leader sends the same append.
	 */
	rr_server_destroy(srv[y]);
	srv[y] = NULL;
	CHECK(rr_server_create(&cfgs[y], &srv[y]) == RR_OK);
	watch_start();
	CHECK(wait_data_leader(x, l, &nl) == 0 && commit_except(nl, 2, bills, 6, y, &at) == 0);
	CHECK(wait_held(y, 2, 26) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[24]) == 1 && atomic_load(&watch_seen[26]) == 1);
	CHECK(wait_leader(&leader) == 0 && commit_in(leader, 1, plain_id, 5, &at) == 0);
	return 0;
}

/*
 * data_committed_conflict with a crash: y applied key 2 past its last checkpoint of group 2, so
 * only its synced mark knows that the entry was committed. After the restart the conflicting
 * append still holds group 2 out with the ERROR, and y does not replace the entry.
 */
static int test_data_committed_conflict_crash(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t plain_id = 0;
	int leader = -1;
	int y = -1;
	char txlog[96];
	char topics[96];

	checkpoint_ms = 3600000;
	mark_every_sync = true;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	checkpoint_ms = 0;
	mark_every_sync = false;
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(wait_group(1, NODES, &y) == 0);
	CHECK(commit_group(y, bills, 1) == 0);

	int x = bystander(y, y);
	int l = bystander(y, x);

	snprintf(txlog, sizeof(txlog), ROOT "/n%d/txlog/2", x + 1);
	snprintf(topics, sizeof(topics), ROOT "/n%d/topics/2", x + 1);
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_tree(txlog, ROOT "/copy_txlog") == 0 && copy_tree(topics, ROOT "/copy_topics") == 0);
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);

	int g2 = -1;

	CHECK(wait_group(1, NODES, &g2) == 0);

	if (g2 != y) {
		CHECK(transfer_group(2, "billing", y) == 0 && wait_group(1, NODES, &g2) == 0 && g2 == y);
	}

	/* y and x commit key 2 while l is down; y saves no checkpoint of it. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(commit_in(y, 2, bills, 2, &at) == 0);
	CHECK(rr_server_checkpoint_index(srv[y], 2) < at);

	/* x gets its old copy back; y is cut from group 2 while x and l commit key 3 in its place. */
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	CHECK(copy_tree(ROOT "/copy_txlog", txlog) == 0 && copy_tree(ROOT "/copy_topics", topics) == 0);
	rm_tree(ROOT "/copy_txlog");
	rm_tree(ROOT "/copy_topics");
	rr_server_test_cut_group(srv[y], 2, true);
	CHECK(rr_server_create(&cfgs[x], &srv[x]) == RR_OK);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	int nl = -1;
	uint64_t at3 = 0;

	CHECK(wait_data_leader(x, l, &nl) == 0);
	CHECK(commit_except(nl, 2, bills, 3, y, &at3) == 0);

	/* y crashes and starts again: group 2 replays from before key 2. */
	rr_server_test_crash_close(srv[y]);
	srv[y] = NULL;
	watch_start();
	CHECK(rr_server_create(&cfgs[y], &srv[y]) == RR_OK);
	CHECK(wait_held(y, 2, 26) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[24]) == 1 && atomic_load(&watch_seen[26]) == 1);

	/* The cluster group and group 1 go on at y. */
	CHECK(wait_leader(&leader) == 0 && commit_in(leader, 1, plain_id, 4, &at) == 0);
	return 0;
}

/*
 * The consensus of group 1 fails with IO on its leader y: y stays up with group 1 held out, the
 * other nodes elect a new leader, and y goes on in the cluster group and group 2.
 */
static int test_data_group_fail(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	rr_server_topic_spec_t later = {.name = "later", .partition_count = 1, .group = "billing"};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t plain_id = 0;
	uint32_t later_id = 0;
	int y = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&y) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_in(y, 1, plain_id, 1, &at) == 0);

	watch_start();
	rr_server_test_fail_group(srv[y], RR_GROUP_DEFAULT_ID);
	CHECK(wait_held(y, RR_GROUP_DEFAULT_ID, 27) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[27]) == 1 && atomic_load(&watch_seen[26]) == 0);

	int leader = -1;

	CHECK(wait_leader(&leader) == 0 && leader != y);
	CHECK(commit_except(leader, 1, plain_id, 2, y, &at) == 0);
	CHECK(new_topic(&later, &later_id, &index) == 0);
	CHECK(wait_group(2, NODES, &g2) == 0 && commit_group(g2, bills, 3) == 0);

	static rr_server_test_group_t t;

	CHECK(rr_server_test_group(srv[y], RR_GROUP_DEFAULT_ID, &t) != RR_OK);
	return 0;
}

/*
 * A failed log write in the default group on y: y logs it once, holds the group out and its other
 * nodes go on, with a new leader when y led. A restart opens the group on y again.
 */
static int data_log_fail(bool leader)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	static rr_server_test_group_t t;
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int l = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&l) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(l, 1, plain_id, 1, &at) == 0);

	int y = leader ? l : (l + 1) % NODES;

	watch_start();
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_ERR_IO) == RR_OK);

	if (leader) {
		static const uint8_t value[1] = {7};
		uint8_t buf[256];
		rr_txn_msg_t m = {.topic_id = plain_id};
		rr_txn_payload_t p = {1, 2, 2000u, &m, 1};
		size_t len = 0;

		memset(m.rec.idem_key, 2, RR_IDEM_KEY_BYTES);
		m.rec.value = value;
		m.rec.value_len = 1;
		CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
		CHECK(rr_server_test_propose(srv[y], RR_GROUP_DEFAULT_ID, RR_TXLOG_COMMIT, buf, len,
		                             &index) == RR_OK);
	} else {
		CHECK(commit_except(l, 1, plain_id, 2, y, &at) == 0);
	}

	CHECK(wait_held(y, RR_GROUP_DEFAULT_ID, 28) == 0);

	for (int i = 0; i < 2000; i++) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[28]) == 1 && atomic_load(&watch_seen[29]) == 1 &&
	      atomic_load(&watch_seen[27]) == 1);

	int nl = -1;

	CHECK(wait_leader(&nl) == 0 && nl != y);
	CHECK(commit_except(nl, 1, plain_id, 3, y, &at) == 0);

	rr_server_destroy(srv[y]);
	CHECK(rr_server_create(&cfgs[y], &srv[y]) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_test_group(srv[y], RR_GROUP_DEFAULT_ID, &t) != RR_OK || t.applied < at;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

static int test_data_log_fail_leader(void)
{
	return data_log_fail(true);
}

static int test_data_log_fail_follower(void)
{
	return data_log_fail(false);
}

/* Tick until node n reports the log-full reason (want) or reports ok. */
static int wait_log_full(int n, bool want)
{
	uint64_t end = now_ms() + rrt_ms(20000);
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (;;) {
		CHECK(rr_server_node_health(srv[n], rr_server_node_id(srv[n]), &state, &reasons) != 0);

		if (((reasons & RR_NET_HEALTH_LOG_FULL) != 0) == want) {
			CHECK(state == (want ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK));
			return 0;
		}

		CHECK(now_ms() < end && tick_all() == 0);
		sleep_ms(1);
	}
}

/* Propose one commit of key to topic_id in the default group on node n, with no wait. */
static rr_status_t propose_commit(int n, uint32_t topic_id, uint8_t key, uint64_t *index)
{
	static const uint8_t value[1] = {7};
	uint8_t buf[256];
	rr_txn_msg_t m = {.topic_id = topic_id};
	rr_txn_payload_t p = {1, key, 1000u * key, &m, 1};
	size_t len = 0;

	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;

	rr_status_t st = rr_txn_payload_encode(&p, buf, sizeof(buf), &len);

	return st != RR_OK ? st
	                   : rr_server_test_propose(srv[n], RR_GROUP_DEFAULT_ID, RR_TXLOG_COMMIT, buf,
	                                            len, index);
}

/* Tick every node for at least ms of real time. */
static int tick_real(uint64_t ms)
{
	uint64_t end = now_ms() + ms;

	while (now_ms() < end) {
		CHECK(tick_all() == 0);
		sleep_ms(1);
	}

	return 0;
}

/*
 * A full disk on a follower: the others commit without it, it keeps the group open, reports the
 * disk full each second, and catches up once space is back, without a restart.
 */
static int test_data_log_full(void)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	static rr_server_test_group_t t;
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int l = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&l) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(l, 1, plain_id, 1, &at) == 0);

	int y = (l + 1) % NODES;

	watch_start();
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_ERR_NOSPACE) == RR_OK);
	CHECK(commit_except(l, 1, plain_id, 2, y, &at) == 0);
	CHECK(wait_log_full(y, true) == 0);
	CHECK(commit_except(l, 1, plain_id, 3, y, &at) == 0);
	CHECK(tick_real(1500) == 0);
	CHECK(rr_server_test_group(srv[y], RR_GROUP_DEFAULT_ID, &t) == RR_OK && t.applied < at);
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);
	CHECK(commit_in(l, 1, plain_id, 4, &at) == 0 && wait_log_full(y, false) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[30]) >= 2 && atomic_load(&watch_seen[32]) == 1);
	CHECK(atomic_load(&watch_seen[26]) == 0 && atomic_load(&watch_seen[27]) == 0 &&
	      atomic_load(&watch_seen[33]) == 0);
	return 0;
}

/*
 * A full disk on the leader: it hands the group to another voter, which takes the publishes, and
 * it takes the group's entries again once space is back.
 */
static int test_data_log_full_leader(void)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int y = -1;
	int nl = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&y) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(y, 1, plain_id, 1, &at) == 0);

	watch_start();
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_ERR_NOSPACE) == RR_OK);
	CHECK(propose_commit(y, plain_id, 2, &index) == RR_OK);
	CHECK(wait_log_full(y, true) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     leader_count(&nl) != 1 || nl == y || rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(commit_except(nl, 1, plain_id, 3, y, &at) == 0);
	CHECK(tick_real(1500) == 0 && !rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);
	CHECK(commit_in(nl, 1, plain_id, 4, &at) == 0 && wait_log_full(y, false) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[33]) >= 1 && atomic_load(&watch_seen[32]) == 1);
	CHECK(atomic_load(&watch_seen[26]) == 0 && atomic_load(&watch_seen[27]) == 0);
	return 0;
}

/* Tick until node n reports the segment-stalled reason (want) or reports ok. */
static int wait_seg_stalled(int n, bool want)
{
	uint64_t end = now_ms() + rrt_ms(20000);
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (;;) {
		CHECK(rr_server_node_health(srv[n], rr_server_node_id(srv[n]), &state, &reasons) != 0);

		if (((reasons & RR_NET_HEALTH_SEGMENT_STALLED) != 0) == want) {
			CHECK(state == (want ? RR_NET_HEALTH_STATE_DEGRADED : RR_NET_HEALTH_STATE_OK));
			return 0;
		}

		CHECK(now_ms() < end && tick_all() == 0);
		sleep_ms(1);
	}
}

/*
 * The leader's segments find the disk full: it hands the group to another voter, which takes the
 * publishes, logs an ERROR each second, and applies every entry once space is back, with no
 * restart.
 */
static int segment_stall_leader(void)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int y = -1;
	int nl = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&y) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(y, 1, plain_id, 1, &at) == 0);

	watch_start();
	rr_server_test_writer_fail(srv[y], 1000000u, RR_ERR_NOSPACE);
	CHECK(propose_commit(y, plain_id, 2, &index) == RR_OK);
	CHECK(wait_seg_stalled(y, true) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     leader_count(&nl) != 1 || nl == y || rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(commit_except(nl, 1, plain_id, 3, y, &at) == 0);
	CHECK(tick_real(1500) == 0 && !rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_applied_index(srv[y], RR_GROUP_DEFAULT_ID) < at);
	rr_server_test_writer_fail(srv[y], 0u, RR_OK);
	CHECK(commit_in(nl, 1, plain_id, 4, &at) == 0 && wait_seg_stalled(y, false) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[34]) >= 2 && atomic_load(&watch_seen[35]) == 1);
	CHECK(atomic_load(&watch_seen[33]) >= 1);
	CHECK(atomic_load(&watch_seen[26]) == 0 && atomic_load(&watch_seen[27]) == 0);
	return 0;
}

/*
 * A follower whose segments are stalled does not stand for election. Its log holds entries the
 * third voter, stopped meanwhile, lacks, so with the leader gone the group waits. Once the writer
 * takes writes again it is elected.
 */
static int segment_stall_vote(void)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int l = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&l) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(l, 1, plain_id, 1, &at) == 0);

	int y = (l + 1) % NODES;
	int z = (l + 2) % NODES;

	rr_server_destroy(srv[z]);
	srv[z] = NULL;
	rr_server_test_writer_fail(srv[y], 1000000u, RR_ERR_NOSPACE);
	CHECK(propose_commit(l, plain_id, 2, &index) == RR_OK);
	CHECK(wait_seg_stalled(y, true) == 0);
	CHECK(propose_commit(l, plain_id, 3, &index) == RR_OK && tick_real(200) == 0);
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_server_create(&cfgs[z], &srv[z]) == RR_OK);
	CHECK(tick_real(rrt_ms(3000)) == 0);
	CHECK(!rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID) &&
	      !rr_server_is_leader(srv[z], RR_GROUP_DEFAULT_ID));
	rr_server_test_writer_fail(srv[y], 0u, RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000); !rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

/*
 * A full follower does not stand for election. It holds entries that the third voter, stopped
 * meanwhile, lacks, so with the leader gone the third cannot win and the full one must not: the
 * group waits. Once space is back the full one is elected.
 */
static int test_data_log_full_vote(void)
{
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t plain_id = 0;
	int l = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&l) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(commit_in(l, 1, plain_id, 1, &at) == 0);

	int y = (l + 1) % NODES;
	int z = (l + 2) % NODES;

	rr_server_destroy(srv[z]);
	srv[z] = NULL;
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_ERR_NOSPACE) == RR_OK);
	CHECK(propose_commit(l, plain_id, 2, &index) == RR_OK);
	CHECK(wait_log_full(y, true) == 0);
	CHECK(propose_commit(l, plain_id, 3, &index) == RR_OK && tick_real(200) == 0);
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_server_create(&cfgs[z], &srv[z]) == RR_OK);
	CHECK(tick_real(rrt_ms(3000)) == 0);
	CHECK(!rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID) &&
	      !rr_server_is_leader(srv[z], RR_GROUP_DEFAULT_ID));
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000); !rr_server_is_leader(srv[y], RR_GROUP_DEFAULT_ID);
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

/* Create a topic on node n, which leads the cluster group: tick while it asks to wait. */
static int create_on(int n, const rr_server_topic_spec_t *spec, uint32_t *id, uint64_t *index)
{
	rr_status_t st = rr_server_topic_create(srv[n], spec, id, index);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     st == RR_ERR_TIMEOUT || st == RR_ERR_EXT_MISSING || st == RR_ERR_NOMEM; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		st = rr_server_topic_create(srv[n], spec, id, index);
	}

	CHECK(st == RR_OK);
	return 0;
}

/*
 * A full disk in the cluster group of a follower: the node stays up, the others change the
 * cluster without it, and it catches up once space is back.
 */
static int test_cluster_log_full(void)
{
	rr_server_topic_spec_t spec = {.name = "late", .partition_count = 1};
	rr_server_topic_spec_t more = {.name = "later", .partition_count = 1};
	uint64_t index = 0;
	uint32_t id = 0;
	int cl = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_cluster_leader(&cl) == 0);

	int y = (cl + 1) % NODES;

	watch_start();
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_CLUSTER_ID, RR_ERR_NOSPACE) == RR_OK);
	CHECK(create_on(cl, &spec, &id, &index) == 0 && wait_log_full(y, true) == 0);
	CHECK(create_on(cl, &more, &id, &index) == 0 && tick_real(1500) == 0);
	CHECK(rr_server_applied_index(srv[y], RR_GROUP_CLUSTER_ID) < index);
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_CLUSTER_ID, RR_OK) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_applied_index(srv[y], RR_GROUP_CLUSTER_ID) < index; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(wait_log_full(y, false) == 0);
	watch_stop();
	CHECK(atomic_load(&watch_seen[30]) >= 2 && atomic_load(&watch_seen[32]) == 1 &&
	      atomic_load(&watch_seen[28]) == 0);
	return 0;
}

/* A failed log write in the cluster group stops the node: its tick fails, and it logs it once. */
static int test_cluster_log_fail(void)
{
	rr_server_topic_spec_t spec = {.name = "late", .partition_count = 1};
	uint64_t index = 0;
	uint32_t id = 0;
	int cl = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_cluster_leader(&cl) == 0);

	int y = (cl + 1) % NODES;

	watch_start();
	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_CLUSTER_ID, RR_ERR_IO) == RR_OK);

	rr_status_t st = RR_ERR_TIMEOUT;

	for (uint64_t end = now_ms() + rrt_ms(20000); st != RR_OK; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
		st = rr_server_topic_create(srv[cl], &spec, &id, &index);
	}

	for (uint64_t end = now_ms() + rrt_ms(20000); st == RR_OK; sleep_ms(1)) {
		CHECK(now_ms() < end);

		for (int i = 0; i < NODES; i++) {
			CHECK(i == y || rr_server_tick(srv[i]) == RR_OK);
		}

		st = rr_server_tick(srv[y]);
	}

	watch_stop();
	CHECK(st == RR_ERR_IO && atomic_load(&watch_seen[28]) == 1 &&
	      atomic_load(&watch_seen[29]) == 1);
	rr_server_destroy(srv[y]);
	srv[y] = NULL;
	return 0;
}

/*
 * One request pool serves every group of a node: a full follower takes no slots for the entries
 * it cannot write, so its cluster group still writes with a small pool.
 */
static int test_data_log_full_pool(void)
{
	rr_server_topic_spec_t spec = {.name = "late", .partition_count = 1};
	uint64_t last = 0;
	uint64_t index = 0;
	uint32_t id = 0;
	int l = -1;
	int cl = -1;

	pool_entries = 64;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&l) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);

	int y = bystander(l, cl);

	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_ERR_NOSPACE) == RR_OK);
	CHECK(commit_ticking(l, 1, 300, &last) == 0 && wait_log_full(y, true) == 0);
	CHECK(create_on(cl, &spec, &id, &index) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_applied_index(srv[y], RR_GROUP_CLUSTER_ID) < index; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(rr_server_test_log_full(srv[y], RR_GROUP_DEFAULT_ID, RR_OK) == RR_OK);
	CHECK(wait_applied(last, 30000) == 0 && wait_log_full(y, false) == 0);
	pool_entries = 0;
	return 0;
}

static int test_lost_cluster_group(void)
{
	return lost_cluster(true);
}

static int test_lost_cluster_no_mark(void)
{
	return lost_cluster(false);
}

/*
 * A member whose default group copy has no vote.mta next to its saved member list, or a damaged
 * one, holds the copy out as a lost copy: its vote is never guessed. With the file back it opens.
 */
static int test_vote_file_lost(void)
{
	static rr_server_test_group_t t;
	uint64_t last = 0;
	int leader = -1;
	char vote[96];
	char kept[96];
	char mark[96];
	uint8_t b = 0;
	size_t got = 0;
	rr_file_t f;
	rr_path_kind_t kind = RR_PATH_OTHER;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(commit_msg(leader, 1, 1, 1, &last) == 0 && wait_applied(last, 15000) == 0);

	int l = bystander(leader, leader);

	for (uint64_t end = now_ms() + rrt_ms(20000); !held(l, 1); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(vote, sizeof(vote), ROOT "/n%d/txlog/1/vote.mta", l + 1);
	snprintf(kept, sizeof(kept), ROOT "/n%d/vote.kept", l + 1);
	CHECK(copy_file(vote, kept) == 0 && rr_file_unlink(vote) == RR_OK);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	tick_for(1000);
	CHECK(held_out(l) && atomic_load(&watch_seen[8]) >= 1 && atomic_load(&watch_seen[36]) == 0);

	/* One flipped bit of the term. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(copy_file(kept, vote) == 0);
	CHECK(rr_file_open(vote, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pread(&f, &b, 1, 8, &got) == RR_OK && got == 1);
	b ^= 1u;
	CHECK(rr_file_pwrite(&f, &b, 1, 8) == RR_OK);
	rr_file_close(&f);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	tick_for(1000);
	CHECK(held_out(l) && atomic_load(&watch_seen[8]) >= 1 && atomic_load(&watch_seen[36]) == 0);

	/* Without the held mark the open itself refuses the copy: held out until rrd restarts. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_file_unlink(vote) == RR_OK);
	snprintf(mark, sizeof(mark), ROOT "/n%d/txlog/1.held", l + 1);
	CHECK(rr_file_unlink(mark) == RR_OK);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	tick_for(1000);
	CHECK(rr_server_test_group(srv[l], RR_GROUP_DEFAULT_ID, &t) == RR_ERR_NOT_FOUND);
	CHECK(atomic_load(&watch_seen[36]) >= 1 && rr_path_kind(vote, &kind) == RR_ERR_NOT_FOUND);
	watch_stop();

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(copy_file(kept, vote) == 0);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_test_group(srv[l], RR_GROUP_DEFAULT_ID, &t) != RR_OK; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, 1, 2, 2, &last) == 0 && wait_applied(last, 15000) == 0);
	return 0;
}

/* The same for the cluster group: no vote.mta next to its member list holds the copy out. */
static int test_cluster_vote_file_lost(void)
{
	static rr_server_test_group_t t;
	int leader = -1;
	char vote[96];
	char kept[96];
	char mark[96];
	rr_file_t f;
	rr_path_kind_t kind = RR_PATH_OTHER;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);

	int y = cluster_leader();

	CHECK(y >= 0);

	int l = bystander(y, y);

	CHECK(held(l, 0));
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(vote, sizeof(vote), ROOT "/n%d/txlog/0/vote.mta", l + 1);
	snprintf(kept, sizeof(kept), ROOT "/n%d/vote.kept", l + 1);
	CHECK(copy_file(vote, kept) == 0 && rr_file_unlink(vote) == RR_OK);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	tick_for(1000);
	/* Its checkpoint is there, so it is not empty: it runs alone, with no vote. */
	CHECK(rr_server_test_group(srv[l], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.member_count == 1);
	CHECK(!t.members[0].voting && !t.leader && held(l, 0) && t.join_floor == UINT64_MAX);

	/* A held-out copy saves no vote: the next start holds it out again. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(rr_server_test_group(srv[l], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.member_count == 1);
	CHECK(!t.members[0].voting && rr_path_kind(vote, &kind) == RR_ERR_NOT_FOUND);

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(copy_file(kept, vote) == 0);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(rr_server_test_group(srv[l], RR_GROUP_CLUSTER_ID, &t) == RR_OK &&
	      t.member_count == NODES);

	/* A cut-short install makes up no vote either: still held out, and no vote.mta is written. */
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_file_unlink(vote) == RR_OK);
	snprintf(mark, sizeof(mark), ROOT "/n%d/txlog/0/installing", l + 1);
	CHECK(rr_file_open(mark, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_sync(&f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(rr_server_test_group(srv[l], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.member_count == 1);
	CHECK(!t.members[0].voting && rr_path_kind(vote, &kind) == RR_ERR_NOT_FOUND && held(l, 0));
	CHECK(rr_path_kind(mark, &kind) == RR_ERR_NOT_FOUND && t.join_floor == UINT64_MAX);
	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);
	CHECK(rr_server_test_group(srv[l], RR_GROUP_CLUSTER_ID, &t) == RR_OK && t.member_count == 1);
	CHECK(!t.members[0].voting && rr_path_kind(vote, &kind) == RR_ERR_NOT_FOUND);
	return wait_leader(&leader);
}

/*
 * A voter of group 2 that lost the group's folders does not open the group, also when its start
 * applies the entry that made the group again. The other voters go on without it. Dropped, wiped
 * and added again, it is a member that votes and can lead.
 */
static int lost_copy_redirects(int l, int y);

static int test_lost_group_vote(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t other = {
	    .name = "pay", .partition_count = 1, .group = "payments", .create_group = true};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t pay = 0;
	int leader = -1;
	int y = -1;
	char path[96];

	/* The founders save no checkpoint: a start applies the entries that made the groups again. */
	checkpoint_ms = 3600000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	checkpoint_ms = 0;

	for (int i = 0; i < NODES; i++) {
		CHECK(keep_cluster_state(i) == 0);
	}

	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &y) == 0);
	CHECK(new_topic(&other, &pay, &index) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(1, NODES + 1, &y) == 0);
	CHECK(commit_group(y, bills, 1) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !has_group3(); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	int l = bystander(y, 3);

	rr_server_destroy(srv[l]);
	srv[l] = NULL;
	snprintf(path, sizeof(path), ROOT "/n%d/txlog/2", l + 1);
	rm_tree(path);
	snprintf(path, sizeof(path), ROOT "/n%d/topics/2", l + 1);
	rm_tree(path);
	CHECK(old_cluster_state(l) == 0);
	watch_start();
	CHECK(rr_server_create(&cfgs[l], &srv[l]) == RR_OK);

	/* Its later group opens. */
	for (uint64_t end = now_ms() + rrt_ms(20000); rr_server_test_group(srv[l], 3, &t) != RR_OK;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(refused(l) && atomic_load(&watch_seen[8]) >= 1);

	/* A later try refuses the group again, and no folder is made. */
	tick_for(6000);
	watch_stop();
	CHECK(refused(l) && atomic_load(&watch_seen[8]) >= 2 && atomic_load(&watch_seen[8]) <= 4);

	/* The others still count it as a voter, and commit without it. */
	y = -1;

	for (uint64_t end = now_ms() + rrt_ms(20000); y < 0; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);

		for (int i = 0; i < SLOTS; i++) {
			if (i != l && rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader) {
				y = i;
			}
		}
	}

	CHECK(rr_server_test_group(srv[y], 2, &t) == RR_OK && t.member_count == NODES + 1);

	for (size_t j = 0; j < t.member_count; j++) {
		CHECK(t.members[j].id != node_id_of(l) || t.members[j].voting);
	}

	CHECK(commit_except(y, 2, bills, 2, l, &at) == 0);
	CHECK(refused(l));
	CHECK(lost_copy_redirects(l, y) == 0);

	const uint32_t lost[2] = {2, 3};

	CHECK(wait_not_open(l, lost, 1) == 0);

	/* A second group closed on it: both are named, in id order. */
	rr_server_test_hold_group(srv[l], 3);
	rr_server_test_close_group(srv[l], 3);
	CHECK(wait_not_open(l, lost, 2) == 0);
	rr_server_test_hold_group(srv[l], 0);
	CHECK(wait_not_open(l, lost, 1) == 0);

	/* The repair. */
	CHECK(readd_node(l, 1, bills, 0) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000); own_vote(l) != 1; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	/* The mark comes with the copy's first checkpoint after it has members, not with the vote. */
	for (uint64_t end = now_ms() + rrt_ms(20000); !held(l, 2); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(wait_not_open(l, lost, 0) == 0);
	CHECK(transfer_group(2, "billing", l) == 0);
	return commit_group(l, bills, 6);
}

/* Every running node deletes an empty group. A node that was down does it when it is back. */
static int test_group_delete(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs = {.path = EXT_LEADER};
	rr_dl_t dl;

	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);

	int drops = ext_counter(&dl, 30);

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0);

	int down = bystander(cl, cl);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(rr_server_topic_drop(srv[cl], "bills", &index) == RR_OK);
	CHECK(wait_topic(bills, &index) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(group_files(i) == (i == down));
	}

	/* Each running node heard of the topic once, with its files, and kept no tombstone. */
	CHECK(ext_counter(&dl, 30) == drops + NODES - 1 && ext_counter(&dl, 31) > 0);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000); group_files(down); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(rr_server_test_group(srv[down], 2, &t) != RR_OK);

	/* The name makes a new group on every node. */
	CHECK(wait_leader(&leader) == 0 && new_topic(&spec, &bills, &index) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_test_group(srv[i], 3, &t) == RR_OK && t.topics == 1 && !group_files(i));
	}

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	rr_dl_close(&dl);
	return 0;
}

#define SPREAD_LAST 4 /* the cluster group 0, the default group 1 and three more */

static uint64_t saved_of(int i, uint32_t group)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], group, &t) == RR_OK ? t.checkpoint_index : 0;
}

static uint64_t applied_of(int i, uint32_t group)
{
	static rr_server_test_group_t t;

	return rr_server_test_group(srv[i], group, &t) == RR_OK ? t.applied : 0;
}

/* Commit in a data group on its leader. */
static int commit_on(uint32_t group, uint32_t topic_id, uint8_t key, uint64_t *at)
{
	static rr_server_test_group_t t;
	uint64_t end = guard_ms() + rrt_ms(20000);

	for (;;) {
		for (int i = 0; i < NODES; i++) {
			if (rr_server_test_group(srv[i], group, &t) == RR_OK && t.leader) {
				return commit_in(i, group, topic_id, key, at);
			}
		}

		CHECK(guard_ms() < end && step() == 0);
	}
}

/* Tick every node once. saved is the group whose checkpoint node i saved, -1 for none. */
static int tick_saved(int i, int *saved)
{
	uint64_t before[SPREAD_LAST + 1];

	for (uint32_t g = 0; g <= SPREAD_LAST; g++) {
		before[g] = saved_of(i, g);
	}

	CHECK(step() == 0);
	*saved = -1;

	for (uint32_t g = 0; g <= SPREAD_LAST; g++) {
		if (saved_of(i, g) != before[g]) {
			CHECK(*saved == -1);
			*saved = (int) g;
		}
	}

	return 0;
}

static int next_saved(int i, int *saved)
{
	uint64_t end = guard_ms() + rrt_ms(10000);

	do {
		CHECK(guard_ms() < end && tick_saved(i, saved) == 0);
	} while (*saved < 0);

	return 0;
}

/* Wait for node i to start a round: it saves a commit in group 2. */
static int round_started(int i, uint32_t topic_id, uint8_t key)
{
	uint64_t at = 0;
	uint64_t end = guard_ms() + rrt_ms(10000);

	CHECK(commit_on(2, topic_id, key, &at) == 0);

	while (saved_of(i, 2) < at) {
		CHECK(guard_ms() < end && step() == 0);
	}

	return 0;
}

/* Propose a row for group 2 on the cluster leader and tick until every running node applied it. */
static int set_group2(uint64_t base, const char *ids, const char *votes, uint64_t *at)
{
	uint8_t buf[RR_GROUP_SET_MAX_BYTES];
	rr_group_set_t gs;
	size_t len = 0;
	int cl = cluster_leader();

	memset(&gs, 0, sizeof(gs));
	gs.group_id = 2;
	gs.base_index = base;

	for (size_t i = 0; ids[i] != '\0'; i++) {
		CHECK(rr_group_members_put(&gs.place.members, (uint32_t) node_id_of(ids[i] - '1'),
		                           votes[i] == 'V') == RR_OK);
	}

	CHECK(cl >= 0 && rr_group_set_encode(&gs, buf, &len) == RR_OK);
	CHECK(rr_server_test_propose(srv[cl], RR_GROUP_CLUSTER_ID, RR_TXLOG_GROUP_SET, buf, len, at) ==
	      RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);; sleep_ms(1)) {
		int all = 1;

		CHECK(now_ms() < end && tick_all() == 0);

		for (int i = 0; i < SLOTS; i++) {
			static rr_server_test_group_t t;

			all = all && (srv[i] == NULL ||
			              (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) == RR_OK &&
			               t.applied >= *at));
		}

		if (all) {
			return 0;
		}
	}
}

/* Tick until the leader of group 2 among the founders has count members, node 4 as state says. */
enum { JOINER_OUT, JOINER_LEARNER, JOINER_VOTER };

static int wait_group2_members(size_t count, int state)
{
	for (uint64_t end = now_ms() + rrt_ms(30000);; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);

		for (int i = 0; i < NODES; i++) {
			static rr_server_test_group_t t;

			if (rr_server_test_group(srv[i], 2, &t) != RR_OK || !t.leader ||
			    t.member_count != count) {
				continue;
			}

			int now = JOINER_OUT;

			for (size_t j = 0; j < t.member_count; j++) {
				if (t.members[j].id == node_id_of(3)) {
					now = t.members[j].voting ? JOINER_VOTER : JOINER_LEARNER;
				}
			}

			if (now == state) {
				return 0;
			}
		}
	}
}

/*
 * A group made explicit with the three founders: a node added to the cluster joins the default
 * group only. Listed as a learner it opens the group and catches up; unlisted, the group drops it.
 */
static int test_group_members(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t created = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &created) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK && t.row_changed > 0);
	CHECK(t.row.flags == RR_GROUP_FLAG_ALL_NODES && t.row.members.count == 0);
	created = t.row_changed;

	/* The same three nodes, listed: no node changes. */
	CHECK(set_group2(created, "123", "VVV", &at) == 0);

	uint64_t explicit_at = at;

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_test_group(srv[i], 2, &t) == RR_OK && t.row_changed == explicit_at);
		CHECK(t.row.flags == 0 && t.row.members.count == 3 && t.member_count == NODES);
	}

	/* Node 4 joins the cluster and the default group, but not group 2. */
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);

	for (uint64_t end = now_ms() + 3000; now_ms() < end; sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	CHECK(rr_server_test_group(srv[3], 1, &t) == RR_OK);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_ERR_NOT_FOUND);
	CHECK(wait_group2_members(NODES, JOINER_OUT) == 0);

	/* Listed as a learner, it opens the group, is added without a vote and gets the messages. */
	CHECK(set_group2(explicit_at, "1234", "VVV-", &at) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && !t.leader);

	/* Listed as a voter, it is promoted. Marked a learner again, it keeps its vote until removed.
	 */
	CHECK(set_group2(at, "1234", "VVVV", &at) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_VOTER) == 0);
	CHECK(set_group2(at, "1234", "VVV-", &at) == 0);

	/* No longer listed: the group's Raft config drops it, and it still gets the cluster log. */
	CHECK(set_group2(at, "123", "VVV", &at) == 0);
	CHECK(wait_group2_members(NODES, JOINER_OUT) == 0);
	CHECK(set_group2(at, "123", "VVV", &at) == 0);
	return 0;
}

/*
 * A founder is down while node 4 joins and takes the lead of group 2. Back, its copy does not know
 * node 4, yet must take its appends and catch up.
 */
static int test_stale_copy(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);

	int down = bystander(cluster_leader(), g2);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(transfer_group(2, "billing", 3) == 0);
	CHECK(commit_group(3, bills, 2) == 0);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);

	/* Every copy, the stale one included, applies a message that node 4 commits. */
	CHECK(commit_group(3, bills, 3) == 0);
	CHECK(rr_server_test_group(srv[down], 2, &t) == RR_OK && t.member_count == NODES + 1);
	return own_vote(down) == 1 ? 0 : 1;
}

/*
 * The same for a copy without a vote: node 4 is a read-only member and is down while a founder
 * is dropped, loses its disk, is added again and takes the lead of group 2.
 */
static int test_stale_copy_learner(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t bills = 0;
	char dir[64];
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(make_joiner() == 0 && join_forming(3) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0 &&
	      rr_server_member_add(srv[cl], node_id_of(3), "127.0.0.1", ports[3], true) == RR_OK);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0 && own_vote(3) == 0);

	/* The founder leaves while node 4 is up, so its copy of group 2 no longer lists it. */
	int gone = bystander(cluster_leader(), g2);

	rr_server_destroy(srv[gone]);
	srv[gone] = NULL;
	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_member_remove(srv[cl], node_id_of(gone)) == RR_OK);
	CHECK(wait_group(1, NODES, &g2) == 0);

	for (int i = 0; i < SLOTS; i++) {
		uint64_t end = now_ms() + rrt_ms(30000);

		while (srv[i] != NULL && (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) != RR_OK ||
		                          t.member_count != NODES)) {
			CHECK(now_ms() < end && tick_all() == 0);
		}
	}

	stop_joiner();
	snprintf(dir, sizeof(dir), ROOT "/n%d", gone + 1);
	rm_tree(dir);
	CHECK(rr_dir_create(dir) == RR_OK);
	make_config(gone);
	CHECK(rr_server_create(&cfgs[gone], &srv[gone]) == RR_OK);
	CHECK(join_forming(gone) == 0);
	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_member_add(srv[cl], node_id_of(gone), "127.0.0.1", ports[gone],
	                                      false) == RR_OK);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(transfer_group(2, "billing", gone) == 0);
	CHECK(commit_group(gone, bills, 2) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(commit_group(gone, bills, 3) == 0);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && t.member_count == NODES + 1);
	return own_vote(3) == 0 ? 0 : 1;
}

/* Send m from the stand-in to node to, in group, for 1.5 s. */
static int send_for(rr_net_peers_t *rogue, int to, uint32_t group, const rr_consensus_msg_t *m)
{
	uint64_t end = now_ms() + 1500;

	while (now_ms() < end) {
		CHECK(rr_net_peers_send(rogue, group, node_id_of(to), m) == RR_OK);
		CHECK(tick_all() == 0);
		sleep_ms(20);
	}

	return 0;
}

/*
 * A copy takes in a sender it does not know only for an append or a snapshot from a cluster
 * member. Node 4 is in the cluster, not in group 2: a stand-in sends its frames at a high term.
 */
static int test_stale_copy_guard(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_net_peers_t *rogue = NULL;
	rr_consensus_msg_t m;
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "VVV", &at) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group2_members(NODES, JOINER_OUT) == 0);
	stop_joiner();
	CHECK(stand_in(3, &rogue) == 0);

	uint64_t high = rr_server_term(srv[0], 2) + 1000000;

	/* An append of an older term is refused, so the vote request that follows is refused too. */
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.leader_id = node_id_of(3);
	CHECK(send_for(rogue, 0, 2, &m) == 0);
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_VOTE_REQ;
	m.term = high;
	m.candidate_id = node_id_of(3);
	CHECK(send_for(rogue, 0, 2, &m) == 0);
	CHECK(rr_server_term(srv[0], 2) < high);

	/* An append is taken: the copy moves to its term. */
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = high;
	m.leader_id = node_id_of(3);
	CHECK(send_for(rogue, 1, 2, &m) == 0);
	CHECK(rr_server_term(srv[1], 2) >= high);

	/* Out of the cluster, the same append is refused. */
	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_member_remove(srv[cl], node_id_of(3)) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(30000);
	     rr_server_test_group(srv[2], RR_GROUP_CLUSTER_ID, &t) != RR_OK || t.member_count != NODES;
	     sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	m.term = high * 2;
	CHECK(send_for(rogue, 2, 2, &m) == 0);
	CHECK(rr_server_term(srv[2], 2) < high * 2);
	rr_net_peers_stop(rogue);
	return 0;
}

/* 1 when node i's cluster copy has the member id. */
static int cluster_knows(int i, int32_t id)
{
	static rr_server_test_group_t t;

	if (rr_server_test_group(srv[i], RR_GROUP_CLUSTER_ID, &t) != RR_OK) {
		return 0;
	}

	for (size_t j = 0; j < t.member_count; j++) {
		if (t.members[j].id == id) {
			return 1;
		}
	}

	return 0;
}

/*
 * The cluster leader joins while a founder is down. Back, the founder's cluster copy lists neither
 * the leader nor a link to it, so it asks a member it knows for the member list and catches up.
 */
static int test_stale_cluster(void)
{
	static rr_server_test_group_t t;
	static rr_server_test_group_t lead;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t more = {.name = "notes", .partition_count = 1};
	uint64_t index = 0;
	uint32_t bills = 0;
	uint32_t notes = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);

	int down = bystander(cluster_leader(), g2);

	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, "cluster", 3) == 0);
	CHECK(transfer_group(2, "billing", 3) == 0);
	CHECK(new_topic(&more, &notes, &index) == 0);
	CHECK(commit_group(3, bills, 2) == 0);
	CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &lead) == RR_OK && lead.leader);

	hold_clock();
	watch_start();
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);

	/* When node 4 has the lower id it dials, after a pause that grew to 30 s while down was down.
	 */
	for (uint64_t end = guard_ms() + rrt_ms(90000);
	     !cluster_knows(down, node_id_of(3)) ||
	     rr_server_test_group(srv[down], RR_GROUP_CLUSTER_ID, &t) != RR_OK ||
	     t.applied < lead.applied;) {
		CHECK(guard_ms() < end && step() == 0);
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[17]) >= 1);

	/* The messages of group 2 from node 4 came before the cluster caught up: they closed no link.
	 */
	CHECK(atomic_load(&watch_seen[15]) == 0);

	/* Its copy of group 2 follows and lists node 4. */
	CHECK(rr_server_test_group(srv[3], 2, &lead) == RR_OK && lead.leader);

	for (uint64_t end = guard_ms() + rrt_ms(30000);
	     rr_server_test_group(srv[down], 2, &t) != RR_OK || t.member_count != NODES + 1 ||
	     t.applied < lead.applied;) {
		CHECK(guard_ms() < end && step() == 0);
	}

	return own_vote(down) == 1 ? 0 : 1;
}

/* Keeps the token of a MEMBERS_ASK that reached a stand-in. */
static rr_status_t catch_ask(void *ctx, uint32_t group_id, int32_t from, uint8_t type,
                             const uint8_t *body, size_t len)
{
	RR_UNUSED(from);

	if (group_id != RR_GROUP_CLUSTER_ID || type != RR_NET_FRAME_MEMBERS_ASK) {
		return RR_OK;
	}

	return rr_net_members_ask_decode(body, len, ctx);
}

static rr_status_t drop_msg(void *ctx, uint32_t group_id, int32_t from, const rr_consensus_msg_t *m)
{
	RR_UNUSED(ctx);
	RR_UNUSED(group_id);
	RR_UNUSED(from);
	RR_UNUSED(m);
	return RR_OK;
}

/* One step, with both stand-ins drained. */
static int step_rogues(rr_net_peers_t *const r[2])
{
	for (int k = 0; k < 2; k++) {
		CHECK(rr_net_peers_drain(r[k], 64, drop_msg, NULL) == RR_OK);
	}

	return step();
}

/* A MEMBERS answer to node 1 that lists one node id at a free port. */
static int send_members(rr_net_peers_t *from, uint64_t token, uint64_t applied, int32_t id)
{
	static rr_net_members_t m;
	static uint8_t body[RR_NET_MEMBERS_BODY_MAX];
	size_t len = 0;

	memset(&m, 0, sizeof(m));
	m.token = token;
	m.applied = applied;
	m.count = 1;
	m.rows[0].id = id;
	m.rows[0].port = rrt_port_reserve();
	snprintf(m.rows[0].host, sizeof(m.rows[0].host), "127.0.0.1");
	CHECK(rr_net_members_encode(&m, body, &len) == RR_OK);
	CHECK(rr_net_peers_send_aux(from, RR_GROUP_CLUSTER_ID, node_id_of(0), RR_NET_FRAME_MEMBERS,
	                            body, len) == RR_OK);
	return 0;
}

/*
 * A node with no cluster leader takes a member list only from the node it asked, with the token of
 * the ask, and only when that node has applied more. Two stand-ins take the place of nodes 2 and 3.
 */
static int test_stale_cluster_guard(void)
{
	static rr_server_test_group_t t;
	rr_net_peers_t *rogue[2] = {NULL, NULL};
	uint64_t tokens[2] = {0, 0};
	int leader = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);

	for (int k = 0; k < 2; k++) {
		rr_server_destroy(srv[k + 1]);
		srv[k + 1] = NULL;
		CHECK(stand_in(k + 1, &rogue[k]) == 0);
		rr_net_peers_set_aux(rogue[k], catch_ask, &tokens[k]);
	}

	for (uint64_t end = guard_ms() + rrt_ms(30000); tokens[0] == 0 && tokens[1] == 0;) {
		CHECK(guard_ms() < end && step_rogues(rogue) == 0);
	}

	watch_start();

	int asked = tokens[0] != 0 ? 0 : 1;
	uint64_t token = tokens[asked];

	CHECK(rr_server_test_group(srv[0], RR_GROUP_CLUSTER_ID, &t) == RR_OK);
	CHECK(send_members(rogue[asked], token ^ 2u, t.applied + 1, 91) == 0);
	CHECK(send_members(rogue[1 - asked], token, t.applied + 1, 92) == 0);
	CHECK(send_members(rogue[asked], token, t.applied, 93) == 0);

	for (int n = 0; n < 100; n++) {
		CHECK(step_rogues(rogue) == 0);
	}

	CHECK(send_members(rogue[asked], token, t.applied + 1, 94) == 0);

	for (uint64_t end = guard_ms() + rrt_ms(10000); atomic_load(&watch_seen[21]) == 0;) {
		CHECK(guard_ms() < end && step_rogues(rogue) == 0);
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[18]) == 0 && atomic_load(&watch_seen[19]) == 0);
	CHECK(atomic_load(&watch_seen[20]) == 0 && atomic_load(&watch_seen[21]) == 1);

	for (int k = 0; k < 2; k++) {
		rr_net_peers_stop(rogue[k]);
	}

	return 0;
}

/* Counts the vote answers that reached a stand-in. */
static rr_status_t count_votes(void *ctx, uint32_t group_id, int32_t from,
                               const rr_consensus_msg_t *m)
{
	RR_UNUSED(group_id);
	RR_UNUSED(from);
	*(int *) ctx += m->type == RR_CONSENSUS_VOTE_RESP;
	return RR_OK;
}

/* Tick until the cluster group and the default group have n members on every running node. */
static int wait_both_members(size_t n)
{
	static rr_server_test_group_t t;

	for (uint64_t end = now_ms() + rrt_ms(30000);; sleep_ms(1)) {
		bool all = true;

		CHECK(now_ms() < end && tick_all() == 0);

		for (int i = 0; i < SLOTS; i++) {
			for (uint32_t g = 0; g <= RR_GROUP_DEFAULT_ID && srv[i] != NULL; g++) {
				all = all && rr_server_test_group(srv[i], g, &t) == RR_OK && t.member_count == n;
			}
		}

		if (all) {
			return 0;
		}
	}
}

/* A node at a new address joins, node to hears it and answers, and the node is dropped again. */
static int visit_from_stranger(int to)
{
	const char *cert = ROOT "/stranger.crt";
	const char *key = ROOT "/stranger.key";
	uint16_t port = rrt_port_reserve();
	rr_net_peer_t peer = {.id = node_id_of(to), .host = "127.0.0.1", .port = ports[to]};
	rr_net_peers_config_t pc = {.peers = &peer,
	                            .peer_count = 1,
	                            .listen_addr = "127.0.0.1",
	                            .listen_port = port,
	                            .cert_path = cert,
	                            .key_path = key,
	                            .ca_path = ROOT "/ca.crt",
	                            .frame_bytes = 64u * 1024u};
	rr_consensus_msg_t m = {.type = RR_CONSENSUS_VOTE_REQ};
	rr_net_peers_t *net = NULL;
	int32_t id = 0;
	int answers = 0;
	int cl = cluster_leader();

	CHECK(port != 0 && rr_crypto_node_id("127.0.0.1", port, &id) == RR_OK);
	CHECK(rrt_issue_node(pki_ca, "127.0.0.1", port, cert, key) == 0);
	pc.node_id = id;
	m.candidate_id = id;
	CHECK(cl >= 0 && rr_server_member_add(srv[cl], id, "127.0.0.1", port, true) == RR_OK);
	CHECK(rr_net_peers_start(&pc, &net) == RR_OK);
	CHECK(wait_both_members(NODES + 1) == 0);

	/* A vote request of term 0 changes nothing, and its answer shows that the node was heard. */
	for (uint64_t end = now_ms() + rrt_ms(30000); answers == 0; sleep_ms(5)) {
		CHECK(now_ms() < end && tick_all() == 0);
		CHECK(rr_net_peers_send(net, RR_GROUP_CLUSTER_ID, node_id_of(to), &m) == RR_OK);
		CHECK(rr_net_peers_drain(net, 64, count_votes, &answers) == RR_OK);
	}

	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_member_remove(srv[cl], id) == RR_OK);
	CHECK(wait_both_members(NODES) == 0);
	rr_net_peers_stop(net);
	rr_file_unlink(cert);
	rr_file_unlink(key);
	return 0;
}

/*
 * Fill the logs of both groups until every founder has deleted the files with the entries so far:
 * a node that joins then starts from a snapshot, not from each member change before it.
 */
static int cut_both_logs(int leader)
{
	static uint8_t data[8192];
	rr_server_extfile_spec_t fs = {
	    .ext = "alpha", .name = "schemas", .data = data, .len = sizeof(data)};
	uint64_t upto[2] = {applied_of(leader, 0), applied_of(leader, 1)};
	uint64_t last = 0;
	bool cut = false;

	for (uint64_t end = now_ms() + rrt_ms(30000), seq = 1; !cut; seq += 40) {
		CHECK(now_ms() < end);
		data[0]++;
		CHECK(put_file(&fs) == 0);
		fs.expected_version++;
		CHECK(commit_ticking(leader, seq, 40, &last) == 0 && wait_applied(last, 15000) == 0);
		tick_for(100);
		cut = true;

		for (int i = 0; i < NODES; i++) {
			cut = cut && first_group_index(i, 0) > upto[0] && first_group_index(i, 1) > upto[1];
		}
	}

	return 0;
}

/* Tick for ms: node a leads the default group and is not fenced on any tick. */
static int never_fenced(int a, long ms, const char *when)
{
	for (long n = 0; n < ms; n++) {
		CHECK(step() == 0);
		CHECK(rr_server_is_leader(srv[a], RR_GROUP_DEFAULT_ID));

		if (rr_server_lease_fenced(srv[a], RR_GROUP_DEFAULT_ID) != 0) {
			fprintf(stderr, "the leader is fenced %s\n", when);
			CHECK(0);
		}
	}

	return 0;
}

/* Node a commits one entry and every running node applies it. */
static int quorum_works(int a, uint64_t seq)
{
	uint64_t last = 0;

	CHECK(commit_n(a, seq, 1, &last) == 0 && wait_applied(last, 15000) == 0);
	CHECK(rr_server_is_leader(srv[a], RR_GROUP_DEFAULT_ID));
	return 0;
}

/* Stop founder down for 3 s: three of four voters run, so leader a is never fenced. */
static int fence_with_one_down(int a, int down, uint64_t seq, int strangers)
{
	rr_server_destroy(srv[down]);
	srv[down] = NULL;

	if (never_fenced(a, 3000, "with 3 of 4 voters up") != 0) {
		fprintf(stderr, "node %d is down, after %d nodes came and went\n", down + 1, strangers);
		CHECK(0);
	}

	CHECK(quorum_works(a, seq) == 0);
	CHECK(rr_server_create(&cfgs[down], &srv[down]) == RR_OK);
	return quorum_works(a, seq + 1);
}

/*
 * The default group's leader has heard that many nodes that came and went. Then node 4 joins as a
 * voter. With each founder stopped in turn, three of four voters run, so the leader must not fence
 * itself.
 */
static int fence_after_strangers(int strangers)
{
	int a = -1;

	limit_owner_ms = 1000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&a) == 0);

	for (int n = 0; n < strangers; n++) {
		CHECK(visit_from_stranger(a) == 0);
	}

	CHECK(cut_both_logs(a) == 0);
	CHECK(make_joiner() == 0 && join_and_promote(a) == 0);
	CHECK(wait_both_groups(node_id_of(3)) == 0);
	hold_clock();
	CHECK(never_fenced(a, 3000, "with 4 of 4 voters up") == 0);

	int down = bystander(a, cluster_leader());

	CHECK(fence_with_one_down(a, down, 1000000, strangers) == 0);
	CHECK(fence_with_one_down(a, bystander(a, down), 1000002, strangers) == 0);
	limit_owner_ms = 0;
	return 0;
}

static int reset_nodes(void);

static int test_fence_after_node_changes(void)
{
	CHECK(fence_after_strangers(0) == 0);
	CHECK(reset_nodes() == 0);
	return fence_after_strangers(RR_CONSENSUS_MEMBERS_MAX - NODES + 1);
}

/* One client request, sent from its own thread while the test thread ticks the nodes. */
typedef struct ask {
	char cert[64];
	char key[64];
	uint16_t port;
	uint8_t type;
	uint8_t body[1024];
	size_t len;
	uint8_t reply_type;
	uint8_t reply[1024];
	size_t reply_len;
	atomic_int done;
	int rc;
	unsigned wait_s;    /* how long the client waits for each frame; 0 keeps the default */
	uint8_t first_type; /* a frame sent before the request on the same connection, 0 for none */
	uint8_t first_body[512];
	size_t first_len;
	uint8_t first_reply_type;
} ask_t;

static void *ask_run(void *arg)
{
	ask_t *a = arg;
	rrt_client_t c;
	uint8_t hello[RR_NET_CLIENT_HELLO_BYTES];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	uint8_t type = 0;
	size_t len = 0;

	a->rc = 1;

	if (rrt_client_open(&c, a->port, a->cert, a->key, ROOT "/ca.crt") == 0) {
		rr_net_client_hello_encode(&h, hello);

		bool sent =
		    (a->wait_s == 0 || rrt_client_set_timeout(&c, a->wait_s) == 0) &&
		    rrt_client_send_frame(&c, RR_NET_FRAME_CLIENT_HELLO, hello, sizeof(hello)) == 0 &&
		    rrt_client_recv_frame(&c, &type, a->reply, sizeof(a->reply), &len) == 0 &&
		    type == RR_NET_FRAME_SERVER_HELLO;

		if (sent && a->first_type != 0) {
			sent = rrt_client_send_frame(&c, a->first_type, a->first_body, a->first_len) == 0 &&
			       rrt_client_recv_frame(&c, &a->first_reply_type, a->reply, sizeof(a->reply),
			                             &len) == 0;
		}

		sent = sent && rrt_client_send_frame(&c, a->type, a->body, a->len) == 0;

		if (sent && rrt_client_recv_frame(&c, &type, a->reply, sizeof(a->reply), &len) == 0) {
			a->reply_type = type;
			a->reply_len = len;
			a->rc = 0;
		}

		rrt_client_close(&c);
	}

	atomic_store(&a->done, 1);
	return NULL;
}

/* Send the frame in a to node i as who (a certificate in ROOT) and tick until the reply comes. */
static int ask_start(int i, const char *who, ask_t *a, rr_thread_t *t)
{
	CHECK(i >= 0 && i < SLOTS);
	snprintf(a->cert, sizeof(a->cert), ROOT "/%s.crt", who);
	snprintf(a->key, sizeof(a->key), ROOT "/%s.key", who);
	a->port = ports[i];
	a->reply_type = 0;
	a->reply_len = 0;
	atomic_store(&a->done, 0);
	CHECK(rr_thread_create(t, ask_run, a) == RR_OK);
	return 0;
}

/* Tick until the reply of a started request comes. */
static int ask_end(ask_t *a, rr_thread_t *t)
{
	uint64_t end = now_ms() + rrt_ms(20000);
	int ticked = 0;

	while (atomic_load(&a->done) == 0 && now_ms() < end) {
		ticked |= tick_all();
		sleep_ms(1);
	}

	CHECK(rr_thread_join(t, NULL) == RR_OK);
	CHECK(ticked == 0 && a->rc == 0);
	return 0;
}

static int ask(int i, const char *who, ask_t *a)
{
	rr_thread_t t;

	CHECK(ask_start(i, who, a, &t) == 0);
	return ask_end(a, &t);
}

static int ask_begin(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_begin_t m = {.request_id = rid};

	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	a->type = RR_NET_FRAME_BEGIN;
	CHECK(rr_net_begin_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

/* A message alone, answered once committed. */
static int ask_publish(ask_t *a, uint32_t rid, const char *topic, uint8_t key)
{
	static const uint8_t value[1] = {7};
	rr_net_publish_t head = {rid, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, 1};
	rr_record_t rec = {0};
	size_t n = 0;

	memset(rec.idem_key, key, RR_IDEM_KEY_BYTES);
	rec.value = value;
	rec.value_len = 1;
	rr_net_publish_head_encode(&head, a->body);
	CHECK(rr_net_publish_msg_encode(topic, &rec, a->body + RR_NET_PUBLISH_FIXED,
	                                sizeof(a->body) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	a->type = RR_NET_FRAME_PUBLISH;
	a->len = RR_NET_PUBLISH_FIXED + n;
	return 0;
}

/* The error code of the reply to rid, or -1 when it is not an error frame for rid. */
static int error_of(const ask_t *a, uint32_t rid)
{
	rr_net_error_t e;

	if (a->reply_type != RR_NET_FRAME_ERROR ||
	    rr_net_error_decode(a->reply, a->reply_len, &e) != RR_OK || e.request_id != rid) {
		return -1;
	}

	return e.code;
}

/* True when the reply to rid is a REDIRECT of group to node i in term, with role. */
static bool redirected_in(const ask_t *a, uint32_t rid, uint32_t group, int i, uint64_t term,
                          uint8_t role)
{
	rr_net_redirect_t r;

	return a->reply_type == RR_NET_FRAME_REDIRECT &&
	       rr_net_redirect_decode(a->reply, a->reply_len, &r) == RR_OK && r.request_id == rid &&
	       r.port == ports[i] && strcmp(r.host, "127.0.0.1") == 0 && r.term == term &&
	       r.group_id == group && r.role == role;
}

/* True when the reply to rid is a REDIRECT to node i in term, as the leader of group 2. */
static bool redirected_to(const ask_t *a, uint32_t rid, int i, uint64_t term)
{
	return redirected_in(a, rid, 2, i, term, RR_NET_REDIRECT_LEADER);
}

/* 1 when the reply is a REDIRECT of group 2 whose target leads it, 0 for another member, else -1.
 */
static int g2_redirect_leads(const ask_t *a)
{
	rr_net_redirect_t r;

	if (a->reply_type != RR_NET_FRAME_REDIRECT ||
	    rr_net_redirect_decode(a->reply, a->reply_len, &r) != RR_OK || r.group_id != 2) {
		return -1;
	}

	return r.role == RR_NET_REDIRECT_LEADER ? 1 : 0;
}

/* The founder that leads group 2, and its term in the report of it that node 4 keeps. */
static int g2_reported(int *leader, uint64_t *term)
{
	static rr_server_test_report_t r;
	static rr_server_test_group_t t;

	*leader = -1;

	for (int i = 0; i < NODES; i++) {
		if (rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader) {
			*leader = i;
		}
	}

	if (*leader < 0 || rr_server_test_peer_report(srv[3], node_id_of(*leader), &r) != RR_OK) {
		return -1;
	}

	for (uint16_t i = 0; i < r.health.led_count; i++) {
		if (r.led[i].group_id == 2) {
			*term = r.led[i].term;
			return 0;
		}
	}

	return -1;
}

/* Node to leads data group id, named name, by LEADER_TRANSFER sent to the current leader. */
static int transfer_group(uint32_t id, const char *name, int to)
{
	static rr_server_test_group_t t;
	static ask_t a;
	rr_net_leader_transfer_t m = {.request_id = 90, .port = ports[to]};
	uint64_t end = now_ms() + rrt_ms(30000);

	snprintf(m.host, sizeof(m.host), "127.0.0.1");
	snprintf(m.group, sizeof(m.group), "%s", name);
	a.type = RR_NET_FRAME_LEADER_TRANSFER;
	CHECK(rr_net_leader_transfer_encode(&m, a.body, &a.len) == RR_OK);

	while (rr_server_test_group(srv[to], id, &t) != RR_OK || !t.leader) {
		int leader = -1;

		CHECK(now_ms() < end);

		for (int i = 0; i < SLOTS; i++) {
			if (srv[i] != NULL && rr_server_test_group(srv[i], id, &t) == RR_OK && t.leader) {
				leader = i;
			}
		}

		if (leader >= 0) {
			CHECK(ask(leader, "admin", &a) == 0);
		}

		tick_for(100);
	}

	return 0;
}

static int transfer_default(int to)
{
	return transfer_group(1, "default", to);
}

/* Add or remove actions of the admin certificate on name, through the cluster leader. */
static int change_admin(uint8_t op, uint8_t actions, const char *name)
{
	rr_acl_change_t acl = {.count = 1,
	                       .rows = {{.op = op, .rule = {.principal = ADMIN, .actions = actions}}}};
	uint64_t end = now_ms() + rrt_ms(20000);
	uint64_t index = 0;
	rr_status_t st = RR_ERR_TIMEOUT;

	snprintf(acl.rows[0].rule.topic, sizeof(acl.rows[0].rule.topic), "%s", name);

	while (st != RR_OK) {
		int cl = cluster_leader();

		CHECK(now_ms() < end);

		if (cl >= 0) {
			acl.expected_version = rr_server_acl_version(srv[cl]);
		}

		st = cl >= 0 ? rr_server_acl_change(srv[cl], &acl, &index) : RR_ERR_TIMEOUT;
		CHECK(st == RR_OK || st == RR_ERR_TIMEOUT || st == RR_ERR_DENIED);
		tick_for(20);
	}

	return 0;
}

/* Give the admin certificate publish and consume on name, through the cluster leader. */
static int allow_admin(const char *name)
{
	return change_admin(RR_ACL_OP_ADD, RR_ACL_PUBLISH | RR_ACL_CONSUME, name);
}

/* allow_admin returns once the leader took the change: wait until every node has applied it. */
static int wait_allowed(const char *name)
{
	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		int all = 1;

		CHECK(now_ms() < end);

		for (int i = 0; i < SLOTS; i++) {
			all = all &&
			      (srv[i] == NULL || rr_server_authorize(srv[i], ADMIN, name, RR_ACL_CONSUME) != 0);
		}

		if (all) {
			return 0;
		}
	}
}

/* Node k keeps a report from node from that leads no group. */
static int inject_no_led(int k, int32_t from)
{
	rr_net_node_health_t m = {.state = RR_NET_HEALTH_STATE_OK, .hosted = 2};
	rr_net_node_led_t none[1] = {{0}};
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	CHECK(rr_net_node_health_encode(&m, none, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[k], RR_GROUP_CLUSTER_ID, from, body, len) == RR_OK);
	return 0;
}

static int redirect_target(const ask_t *a, uint32_t rid, uint64_t *term);
static int inject_state(int from, uint8_t state, uint64_t term);

/* The topic "bills" in group 2, listed as the three founders, and node 4 in the cluster only. */
static int elsewhere_setup(uint64_t *at)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t created = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &created) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(allow_admin("bills") == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "VVV", at) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	return 0;
}

/* A dry-run drop of a topic no node knows: it goes to the default group. */
static int ask_unknown_drop(int i, uint32_t rid, ask_t *a)
{
	rr_net_topic_drop_t m = {.request_id = rid, .flags = RR_NET_DROP_DRY_RUN};

	snprintf(m.name, sizeof(m.name), "nope");
	a->type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&m, a->body, &a->len) == RR_OK);
	return ask(i, "admin", a);
}

static int ask_drop_at(int i, uint32_t rid, uint16_t flags, ask_t *a)
{
	rr_net_topic_drop_t m = {.request_id = rid, .flags = flags};

	snprintf(m.name, sizeof(m.name), "orders");
	a->type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&m, a->body, &a->len) == RR_OK);
	return ask(i, "admin", a);
}

/*
 * The cluster and the topic's group have different leaders. Both refuse a drop without the consent
 * while a transaction is prepared; with it the group's leader redirects and the cluster's drops.
 */
static int test_drop_needs_consent(void)
{
	static ask_t a;
	rr_net_topic_drop_ok_t ok;
	uint64_t last = 0;
	uint32_t id = 0;
	int leader = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0);
	CHECK(allow_admin("orders") == 0 && wait_allowed("orders") == 0);

	int cl = (leader + 1) % NODES;

	CHECK(transfer_default(leader) == 0);
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, cl) == 0);
	CHECK(prepare_msg(leader, 1, 1, 1, &last) == 0 && wait_applied(last, 15000) == 0);

	CHECK(ask_drop_at(cl, 1, 0, &a) == 0 && error_of(&a, 1) == RR_NET_ERR_CONFIRM_REQUIRED);
	CHECK(ask_drop_at(leader, 2, 0, &a) == 0 && error_of(&a, 2) == RR_NET_ERR_CONFIRM_REQUIRED);
	CHECK(rr_server_topic_find(srv[cl], "orders", &id) == RR_OK && id == 1);

	CHECK(ask_drop_at(leader, 3, RR_NET_DROP_ABORT_TXNS, &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_REDIRECT);
	CHECK(ask_drop_at(cl, 4, RR_NET_DROP_ABORT_TXNS, &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(rr_net_topic_drop_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.topic_id == 1 && ok.prepared_txns == 1 && ok.index > 0);
	return 0;
}

/*
 * Until the founding list is applied no node has the default group open, and no node leads it: a
 * request for it gets NO_LEADER. Once it is applied, the group's leader answers it.
 */
static int test_founding_window(void)
{
	static ask_t a;
	int leader = -1;

	rr_server_test_hold_founding(true);
	CHECK(new_ports() == 0 && start_all() == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(ask_unknown_drop(i, 80u + (uint32_t) i, &a) == 0);
		CHECK(error_of(&a, 80u + (uint32_t) i) == RR_NET_ERR_NO_LEADER);
	}

	rr_server_test_hold_founding(false);
	CHECK(wait_leader(&leader) == 0 && ask_unknown_drop(leader, 90, &a) == 0);
	CHECK(error_of(&a, 90) != RR_NET_ERR_NO_LEADER && a.reply_type != RR_NET_FRAME_REDIRECT);
	return 0;
}

/*
 * Node 4 is a cluster member that group 2 does not list. A write sent to it goes to the group's
 * leader named by the health reports, NO_LEADER when no report names one, DENIED without the
 * right. Once the row lists node 4 and until node 4 opens the group, a write goes to that leader,
 * with none to another member that is not unhealthy, and with none of those it gets BUSY.
 */
static int test_group_elsewhere(void)
{
	static rr_server_test_group_t t;
	static ask_t a;
	uint64_t at = 0;
	uint64_t term = 0;
	int g2 = -1;

	CHECK(elsewhere_setup(&at) == 0);
	CHECK(rrt_issue(pki_ca, "spiffe://rr.test/user", ROOT "/user.crt", ROOT "/user.key") == 0);

	/* Node 4 leads the default group, so a refused request is answered there, not redirected. */
	CHECK(transfer_default(3) == 0);

	/* The redirect carries the term of group 2, so move its leader until the cluster's differs. */
	for (uint64_t end = now_ms() + rrt_ms(60000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_publish(&a, 1, "bills", 1) == 0 && ask(3, "admin", &a) == 0);

		if (g2_reported(&g2, &term) != 0 || !redirected_to(&a, 1, g2, term)) {
			continue;
		}

		CHECK(rr_server_test_group(srv[3], RR_GROUP_CLUSTER_ID, &t) == RR_OK);

		if (t.term != term) {
			break;
		}

		CHECK(transfer_group(2, "billing", (g2 + 1) % NODES) == 0);
	}

	CHECK(term > 0 && rr_server_test_group(srv[3], 2, &t) == RR_ERR_NOT_FOUND);
	CHECK(ask_begin(&a, 2, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, 2, g2, term));
	CHECK(ask_publish(&a, 3, "bills", 3) == 0 && ask(g2, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_PUBLISH_OK);

	/* Without the right: DENIED, as for a topic that does not exist. */
	CHECK(ask_begin(&a, 4, "bills") == 0 && ask(3, "user", &a) == 0);
	CHECK(error_of(&a, 4) == RR_NET_ERR_DENIED);
	CHECK(ask_publish(&a, 5, "bills", 5) == 0 && ask(3, "user", &a) == 0);
	CHECK(error_of(&a, 5) == RR_NET_ERR_DENIED);

	/* No report names a leader. Resends wait an hour, so the injected report stays. */
	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	CHECK(inject_no_led(3, node_id_of(g2)) == 0);
	CHECK(ask_begin(&a, 6, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, 6) == RR_NET_ERR_NO_LEADER);
	CHECK(ask_publish(&a, 7, "bills", 7) == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, 7) == RR_NET_ERR_NO_LEADER);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 0);
	}

	/* Listed, but not open yet: the leader that the reports name. */
	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(at, "1234", "VVV-", &at) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_begin(&a, 8, "bills") == 0 && ask(3, "admin", &a) == 0);

		if (g2_reported(&g2, &term) == 0 && redirected_to(&a, 8, g2, term)) {
			break;
		}
	}

	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_ERR_NOT_FOUND);
	CHECK(ask_publish(&a, 9, "bills", 9) == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, 9, g2, term));
	CHECK(ask_begin(&a, 10, "bills") == 0 && ask(3, "user", &a) == 0);
	CHECK(error_of(&a, 10) == RR_NET_ERR_DENIED);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	/* No report names a leader: the other members in turn, never node 4 itself. */
	int seen[NODES] = {0};
	uint32_t rid = 20;

	CHECK(inject_no_led(3, node_id_of(g2)) == 0);

	for (int k = 0; k < 6; k++, rid++) {
		uint64_t got = 0;

		CHECK(ask_publish(&a, rid, "bills", 9) == 0 && ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && got == 0 && g2_redirect_leads(&a) == 0);
		seen[to]++;
	}

	CHECK(seen[0] > 0 && seen[1] > 0 && seen[2] > 0);

	/* A member that is unhealthy is not named. With no other member: BUSY. */
	int sick = (g2 + 1) % NODES;

	CHECK(inject_state(sick, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);

	for (int k = 0; k < 6; k++, rid++) {
		uint64_t got = 0;

		CHECK(ask_begin(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && to != sick && g2_redirect_leads(&a) == 0);
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(inject_state(i, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);
	}

	CHECK(ask_begin(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_BUSY);
	CHECK(ask_publish(&a, rid, "bills", 9) == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_BUSY);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 0);
	}

	rr_server_test_hold_group(srv[3], 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	return 0;
}

/* Node l lost its copy of group 2, which y leads: a write for the group is sent on to y. */
static int lost_copy_redirects(int l, int y)
{
	static ask_t a;
	rr_net_redirect_t r = {0};

	CHECK(allow_admin("bills") == 0 && wait_allowed("bills") == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000); r.port != ports[y]; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_publish(&a, 1, "bills", 9) == 0 && ask(l, "admin", &a) == 0);

		if (a.reply_type != RR_NET_FRAME_REDIRECT ||
		    rr_net_redirect_decode(a.reply, a.reply_len, &r) != RR_OK) {
			r.port = 0;
		}
	}

	CHECK(ask_begin(&a, 2, "bills") == 0 && ask(l, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_REDIRECT);
	CHECK(rr_net_redirect_decode(a.reply, a.reply_len, &r) == RR_OK && r.port == ports[y]);
	return 0;
}

static int ask_subscribe_start(ask_t *a, uint32_t rid, const char *topic, uint8_t start)
{
	rr_net_subscribe_t m = {.request_id = rid, .form = RR_NET_SUB_MESSAGE, .start = start};

	snprintf(m.name, sizeof(m.name), "s%u", (unsigned) rid);
	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	a->type = RR_NET_FRAME_SUBSCRIBE;
	CHECK(rr_net_subscribe_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

static int ask_subscribe(ask_t *a, uint32_t rid, const char *topic)
{
	return ask_subscribe_start(a, rid, topic, RR_NET_START_RESUME);
}

static int ask_sample(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_sample_t m = {.request_id = rid};

	snprintf(m.name, sizeof(m.name), "%s", topic);
	a->type = RR_NET_FRAME_SAMPLE;
	CHECK(rr_net_sample_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

/* Node l holds its cluster group out: a topic it has in a data group, and one it never had. */
static int held_out_answers(int l)
{
	static ask_t a;
	uint32_t rid = 1;

	CHECK(rrt_issue(pki_ca, "spiffe://rr.test/user", ROOT "/user.crt", ROOT "/user.key") == 0);

	for (int k = 0; k < 2; k++) {
		const char *topic = k == 0 ? "orders" : "nosuch";

		CHECK(ask_subscribe(&a, rid, topic) == 0 && ask(l, "user", &a) == 0);
		CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);
		CHECK(ask_sample(&a, rid, topic) == 0 && ask(l, "user", &a) == 0);
		CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);
		CHECK(ask_begin(&a, rid, topic) == 0 && ask(l, "user", &a) == 0);
		CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);
		CHECK(ask_publish(&a, rid, topic, (uint8_t) rid) == 0 && ask(l, "user", &a) == 0);
		CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);
	}

	/* Admin requests too, the bootstrap admin included. */
	rr_net_topic_list_t list = {.request_id = rid, .index = 0};

	a.type = RR_NET_FRAME_TOPIC_LIST;
	CHECK(rr_net_topic_list_encode(&list, a.body, &a.len) == RR_OK);
	CHECK(ask(l, "admin", &a) == 0 && error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);

	/* Health answers any client: unhealthy, and why. */
	rr_net_health_ok_t ok;

	a.type = RR_NET_FRAME_HEALTH;
	a.len = RR_NET_HEALTH_BYTES;
	rr_net_health_encode(rid, a.body);
	CHECK(ask(l, "user", &a) == 0 && a.reply_type == RR_NET_FRAME_HEALTH_OK);
	CHECK(rr_net_health_ok_decode(a.reply, a.reply_len, &ok) == RR_OK && ok.request_id == rid);
	CHECK(ok.state == RR_NET_HEALTH_STATE_UNHEALTHY &&
	      (ok.reasons & RR_NET_HEALTH_CLUSTER_HELD_OUT) != 0);

	/* It refuses node links, so no peer has a report of it and none sends a client there. */
	uint8_t state = 0;
	uint32_t reasons = 0;

	for (int i = 0; i < SLOTS; i++) {
		CHECK(srv[i] == NULL || i == l ||
		      rr_server_node_health(srv[i], node_id_of(l), &state, &reasons) == 0);
	}

	return 0;
}

/* The founder that a REDIRECT for rid points to, with its term; -1 for any other reply. */
static int redirect_target(const ask_t *a, uint32_t rid, uint64_t *term)
{
	rr_net_redirect_t r;

	if (a->reply_type != RR_NET_FRAME_REDIRECT ||
	    rr_net_redirect_decode(a->reply, a->reply_len, &r) != RR_OK || r.request_id != rid ||
	    strcmp(r.host, "127.0.0.1") != 0) {
		return -1;
	}

	for (int i = 0; i < NODES; i++) {
		if (r.port == ports[i]) {
			*term = r.term;
			return i;
		}
	}

	return -1;
}

/* Node 4 keeps a report of founder from in this state, leading group 2 in term when not 0. */
static int inject_state(int from, uint8_t state, uint64_t term)
{
	rr_net_node_health_t m = {.state = state, .hosted = 2, .led_count = term != 0 ? 1 : 0};
	rr_net_node_led_t led[1] = {{.group_id = 2, .term = term}};
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	if (state == RR_NET_HEALTH_STATE_UNHEALTHY) {
		m.reasons = RR_NET_HEALTH_APPLY_STOPPED;
	}

	CHECK(rr_net_node_health_encode(&m, led, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[3], RR_GROUP_CLUSTER_ID, node_id_of(from), body, len) ==
	      RR_OK);
	return 0;
}

/* Node k keeps a report of founder from as degraded, with that group not open on it. */
static int inject_closed(int k, int from, uint32_t group)
{
	static rr_net_node_health_t m;
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	memset(&m, 0, sizeof(m));
	m.state = RR_NET_HEALTH_STATE_DEGRADED;
	m.reasons = RR_NET_HEALTH_GROUP_NOT_OPEN;
	m.hosted = 2;
	m.affected_count = 1;
	m.affected[0] = group;
	CHECK(rr_net_node_health_encode(&m, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[k], RR_GROUP_CLUSTER_ID, node_id_of(from), body, len) ==
	      RR_OK);
	return 0;
}

/*
 * Subscriptions and samples sent to node 4 for group 2, which does not list it, go to a member with
 * a fresh report that is not unhealthy and has the group open, in turn. With none, to the leader;
 * with no leader either, NO_LEADER. Once the row lists node 4 and until node 4 opens the group,
 * they go to such a member that does not lead, with none to the leader, and with an unhealthy
 * leader they get BUSY.
 */
static int test_group_elsewhere_read(void)
{
	static ask_t a;
	uint64_t at = 0;
	uint64_t term = 0;
	uint64_t got = 0;
	uint32_t rid = 1;
	int g2 = -1;
	int seen[NODES] = {0};

	CHECK(elsewhere_setup(&at) == 0);

	/* Wait until node 4 has the row and a fresh report of each founder. */
	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		int n = 0;

		CHECK(now_ms() < end);

		for (int i = 0; i < NODES; i++) {
			uint8_t state = 0;
			uint32_t reasons = 0;

			n += rr_server_node_health(srv[3], node_id_of(i), &state, &reasons) != 0 ? 1 : 0;
		}

		CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);

		if (n == NODES && g2_reported(&g2, &term) == 0 && redirect_target(&a, rid++, &got) >= 0) {
			break;
		}
	}

	/* Node 4 is not listed for group 2 and has no copy: that is not a group it fails to open. */
	const uint32_t none[1] = {0};

	CHECK(wait_not_open(3, none, 0) == 0);

	/* The reports stay as injected from here: an unchanged report is not sent again. */
	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	for (int k = 0; k < 6; k++, rid++) {
		CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && got == term && g2_redirect_leads(&a) == (to == g2));
		seen[to]++;
	}

	CHECK(seen[0] > 0 && seen[1] > 0 && seen[2] > 0);
	CHECK(ask_sample(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirect_target(&a, rid++, &got) >= 0 && got == term);

	/* A member that reported the group as not open is never picked; for another group it is. */
	int shut = (g2 + 2) % NODES;

	CHECK(inject_closed(3, shut, 2) == 0);

	for (int k = 0; k < 16; k++, rid++) {
		CHECK((k % 2 == 0 ? ask_subscribe(&a, rid, "bills") : ask_sample(&a, rid, "bills")) == 0);
		CHECK(ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && to != shut && g2_redirect_leads(&a) == (to == g2));
	}

	CHECK(inject_closed(3, shut, 9) == 0);
	memset(seen, 0, sizeof(seen));

	for (int k = 0; k < 6; k++, rid++) {
		CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && g2_redirect_leads(&a) == (to == g2));
		seen[to]++;
	}

	CHECK(seen[shut] > 0);
	CHECK(inject_state(shut, RR_NET_HEALTH_STATE_OK, 0) == 0);

	/* An unhealthy member is never picked. */
	int sick = (g2 + 1) % NODES;

	CHECK(inject_state(sick, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);

	for (int k = 0; k < 16; k++, rid++) {
		CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && to != sick && g2_redirect_leads(&a) == (to == g2));
	}

	/* No healthy member: the leader. */
	for (int i = 0; i < NODES; i++) {
		CHECK(inject_state(i, RR_NET_HEALTH_STATE_UNHEALTHY, i == g2 ? term : 0) == 0);
	}

	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, rid++, g2, term));
	CHECK(ask_sample(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, rid++, g2, term));

	/* No leader either: NO_LEADER. */
	CHECK(inject_state(g2, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);
	CHECK(ask_sample(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_NO_LEADER);

	/* Listed, but not open yet. */
	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 0);
	}

	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(at, "1234", "VVV-", &at) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		int n = 0;

		CHECK(now_ms() < end);

		for (int i = 0; i < NODES; i++) {
			uint8_t state = 0;
			uint32_t reasons = 0;

			n += rr_server_node_health(srv[3], node_id_of(i), &state, &reasons) != 0 &&
			     state == RR_NET_HEALTH_STATE_OK;
		}

		if (n == NODES && g2_reported(&g2, &term) == 0) {
			break;
		}
	}

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	memset(seen, 0, sizeof(seen));

	for (int k = 0; k < 8; k++, rid++) {
		CHECK((k % 2 == 0 ? ask_subscribe(&a, rid, "bills") : ask_sample(&a, rid, "bills")) == 0);
		CHECK(ask(3, "admin", &a) == 0);

		int to = redirect_target(&a, rid, &got);

		CHECK(to >= 0 && got == term);
		seen[to]++;
	}

	CHECK(seen[g2] == 0 && seen[(g2 + 1) % NODES] > 0 && seen[(g2 + 2) % NODES] > 0);

	/* A member with the group not open is not picked; with no other member, the leader. */
	shut = (g2 + 1) % NODES;
	CHECK(inject_closed(3, shut, 2) == 0);

	for (int k = 0; k < 4; k++, rid++) {
		CHECK((k % 2 == 0 ? ask_subscribe(&a, rid, "bills") : ask_sample(&a, rid, "bills")) == 0);
		CHECK(ask(3, "admin", &a) == 0);
		CHECK(redirect_target(&a, rid, &got) == (g2 + 2) % NODES);
	}

	CHECK(inject_closed(3, (g2 + 2) % NODES, 2) == 0);
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, rid++, g2, term));
	CHECK(inject_closed(3, (g2 + 2) % NODES, 9) == 0);
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirect_target(&a, rid++, &got) == (g2 + 2) % NODES);
	CHECK(inject_state(shut, RR_NET_HEALTH_STATE_OK, 0) == 0);
	CHECK(inject_state((g2 + 2) % NODES, RR_NET_HEALTH_STATE_OK, 0) == 0);
	sick = (g2 + 1) % NODES;
	CHECK(inject_state(sick, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);

	for (int k = 0; k < 4; k++, rid++) {
		CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
		CHECK(redirect_target(&a, rid, &got) == (g2 + 2) % NODES);
	}

	/* No other member: the leader. */
	CHECK(inject_state((g2 + 2) % NODES, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, rid++, g2, term));
	CHECK(ask_sample(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, rid++, g2, term));

	/* The leader is unhealthy too: BUSY. */
	CHECK(inject_state(g2, RR_NET_HEALTH_STATE_UNHEALTHY, term) == 0);
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_BUSY);
	CHECK(ask_sample(&a, rid, "bills") == 0 && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, rid++) == RR_NET_ERR_BUSY);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_test_health_period(srv[i], 0);
	}

	rr_server_test_hold_group(srv[3], 0);
	return 0;
}

/* TOPIC_LIST on node i for the entry at index; the reply is in *info. */
static int list_at(int i, uint32_t index, rr_net_topic_info_t *info)
{
	static ask_t a;
	rr_net_topic_list_t m = {.request_id = 70, .index = index};

	a.type = RR_NET_FRAME_TOPIC_LIST;
	CHECK(rr_net_topic_list_encode(&m, a.body, &a.len) == RR_OK);
	CHECK(ask(i, "admin", &a) == 0 && a.reply_type == RR_NET_FRAME_TOPIC_INFO);
	CHECK(rr_net_topic_info_decode(a.reply, a.reply_len, info) == RR_OK && info->request_id == 70);
	return 0;
}

/* Group 1 with a topic, five messages and the subscription s7 at generation 1, cursor 2. */
static int behind_setup(int *leader)
{
	uint64_t last = 0;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(leader) == 0);
	CHECK(create_topic("orders", &last) == 0);

	for (uint8_t k = 1; k <= 5; k++) {
		CHECK(commit_msg(*leader, 1, k, k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(allow_admin("orders") == 0);
	CHECK(wait_allowed("orders") == 0);

	CHECK(rr_server_cursor_seek(srv[*leader], RR_GROUP_DEFAULT_ID, 1, "s7", 0, 2) == RR_OK);
	CHECK(wait_cursor(1, "s7", 1, 2, 15000) == 0);
	return 0;
}

/* SEEK on the leader, and tick until the leader has applied it. */
static int seek_on_leader(int leader, uint32_t gen, uint64_t value)
{
	CHECK(rr_server_cursor_seek(srv[leader], RR_GROUP_DEFAULT_ID, 1, "s7", gen, value) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(15000);; sleep_ms(1)) {
		uint32_t g = 0;
		uint64_t v = 0;

		CHECK(now_ms() < end && tick_all() == 0);
		rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "s7", 1, &g, &v);

		if (g == gen + 1u && v == value) {
			return 0;
		}
	}
}

/*
 * A follower that missed a SEEK does not answer SUBSCRIBE from its old cursor table. It answers
 * once it has caught up, with the generation and the cursor of the SEEK.
 */
static int test_subscribe_behind(void)
{
	static ask_t a;
	rr_net_subscribe_ok_t ok;
	rr_thread_t t;
	int leader = -1;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	rr_server_test_cut_group(srv[f], 1, true);
	CHECK(seek_on_leader(leader, 1, 4) == 0);
	CHECK(ask_subscribe(&a, 7, "orders") == 0 && ask_start(f, "admin", &a, &t) == 0);

	for (uint64_t end = now_ms() + 100u; now_ms() < end; sleep_ms(1)) {
		CHECK(tick_all() == 0);
	}

	CHECK(atomic_load(&a.done) == 0);
	rr_server_test_cut_group(srv[f], 1, false);
	CHECK(ask_end(&a, &t) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.generation == 2 && ok.cursor == 4);
	return 0;
}

/*
 * The hook cuts consensus frames only, so the leader still answers with its index. A follower that
 * cannot reach that index refuses SUBSCRIBE with BUSY and never answers from its old table.
 */
static int test_subscribe_cut(void)
{
	static ask_t a;
	int leader = -1;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	rr_server_test_cut_group(srv[f], 1, true);
	CHECK(seek_on_leader(leader, 1, 4) == 0);
	CHECK(ask_subscribe(&a, 7, "orders") == 0 && ask(f, "admin", &a) == 0);
	CHECK(error_of(&a, 7) == RR_NET_ERR_BUSY);
	rr_server_test_cut_group(srv[f], 1, false);
	return 0;
}

/* A subscription read by its own thread: the last sequence it got and the code that ended it. */
typedef struct stream {
	uint16_t port;
	atomic_int open;
	atomic_ullong last_seq;
	atomic_int end_code;
	atomic_int done;
	int rc;
} stream_t;

static void *stream_run(void *arg)
{
	stream_t *s = arg;
	static uint8_t buf[RR_NET_CLIENT_REPLY_MAX];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	rr_net_subscribe_t m = {.request_id = 1, .form = RR_NET_SUB_MESSAGE};
	uint8_t hello[RR_NET_CLIENT_HELLO_BYTES];
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	size_t blen = 0;
	rrt_client_t c;
	uint8_t type = 0;
	size_t len = 0;

	s->rc = 1;
	snprintf(m.name, sizeof(m.name), "s7");
	snprintf(m.topic, sizeof(m.topic), "orders");
	rr_net_client_hello_encode(&h, hello);

	if (rr_net_subscribe_encode(&m, body, &blen) != RR_OK ||
	    rrt_client_open(&c, s->port, ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt") != 0) {
		atomic_store(&s->done, 1);
		return NULL;
	}

	bool ok = rrt_client_send_frame(&c, RR_NET_FRAME_CLIENT_HELLO, hello, sizeof(hello)) == 0 &&
	          rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0 &&
	          type == RR_NET_FRAME_SERVER_HELLO &&
	          rrt_client_send_frame(&c, RR_NET_FRAME_SUBSCRIBE, body, blen) == 0 &&
	          rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0 &&
	          type == RR_NET_FRAME_SUBSCRIBE_OK;

	atomic_store(&s->open, ok ? 1 : 0);

	while (ok && rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0) {
		rr_net_message_t msg;
		rr_net_error_t e = {0};

		if (type == RR_NET_FRAME_MESSAGE && rr_net_message_decode(buf, len, &msg) == RR_OK) {
			atomic_store(&s->last_seq, msg.sequence);
		} else {
			s->rc =
			    type == RR_NET_FRAME_ERROR && rr_net_error_decode(buf, len, &e) == RR_OK ? 0 : 1;
			atomic_store(&s->end_code, s->rc == 0 ? (int) e.code : -1);
			break;
		}
	}

	rrt_client_close(&c);
	atomic_store(&s->done, 1);
	return NULL;
}

/* Tick until cond holds for the stream, or 20 s pass. */
static int tick_until(const stream_t *s, int (*cond)(const stream_t *s))
{
	for (uint64_t end = now_ms() + rrt_ms(20000); !cond(s); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	return 0;
}

static int got_five(const stream_t *s)
{
	return atomic_load(&s->last_seq) == 5u;
}

static int ended(const stream_t *s)
{
	return atomic_load(&s->done) != 0;
}

/*
 * A follower ends its subscription with DENIED once it applies a revoke of consume: a message
 * committed after that is never sent.
 */
static int test_revoke_on_follower(void)
{
	static stream_t s;
	rr_thread_t t;
	int leader = -1;
	uint64_t last = 0;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	s.port = ports[f];
	CHECK(rr_thread_create(&t, stream_run, &s) == RR_OK);
	CHECK(tick_until(&s, got_five) == 0);
	CHECK(change_admin(RR_ACL_OP_REMOVE, RR_ACL_CONSUME, "orders") == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_authorize(srv[f], ADMIN, "orders", RR_ACL_CONSUME) != 0; tick_for(20)) {
		CHECK(now_ms() < end);
	}

	CHECK(commit_msg(leader, 1, 6, 6, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	CHECK(tick_until(&s, ended) == 0);
	CHECK(rr_thread_join(&t, NULL) == RR_OK);
	CHECK(s.rc == 0 && atomic_load(&s.end_code) == RR_NET_ERR_DENIED);
	CHECK(atomic_load(&s.last_seq) == 5u);
	return 0;
}

/* A node whose peers are gone refuses SUBSCRIBE: no leader confirms a read index. */
static int test_subscribe_alone(void)
{
	static ask_t a;
	int leader = -1;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	for (int i = 0; i < NODES; i++) {
		if (i != f) {
			rr_server_destroy(srv[i]);
			srv[i] = NULL;
		}
	}

	CHECK(ask_subscribe(&a, 7, "orders") == 0 && ask(f, "admin", &a) == 0);
	CHECK(error_of(&a, 7) == RR_NET_ERR_NO_LEADER);
	return 0;
}

/* Step the servers until the reply of a started request comes, up to most milliseconds. */
static int ask_steps(ask_t *a, rr_thread_t *t, int most)
{
	for (int i = 0; atomic_load(&a->done) == 0; i++) {
		CHECK(i < most && step() == 0);
	}

	CHECK(rr_thread_join(t, NULL) == RR_OK && a->rc == 0);
	return 0;
}

/* Create a topic through the cluster leader while nodes x and y hold their cluster apply. */
static int lagging_spec(const rr_server_topic_spec_t *spec, int x, int y, uint64_t *index)
{
	const char *name = spec->name;
	uint32_t id = 0;
	rr_status_t st = RR_ERR_TIMEOUT;

	rr_server_test_cluster_apply_stop(srv[x], rr_server_applied_index(srv[x], RR_GROUP_CLUSTER_ID));
	rr_server_test_cluster_apply_stop(srv[y], rr_server_applied_index(srv[y], RR_GROUP_CLUSTER_ID));

	for (int i = 0; st != RR_OK; i++) {
		int cl = cluster_leader();

		CHECK(i < 10000 && cl >= 0 && step() == 0);
		st = rr_server_topic_create(srv[cl], spec, &id, index);
		CHECK(st == RR_OK || st == RR_ERR_TIMEOUT || st == RR_ERR_EXT_MISSING);
	}

	for (int i = 0; i < 300; i++) {
		CHECK(step() == 0);
	}

	CHECK(rr_server_topic_find(srv[x], name, &id) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_topic_find(srv[y], name, &id) == RR_ERR_NOT_FOUND);
	return 0;
}

static int lagging_topic(const char *name, int x, int y, uint64_t *index)
{
	rr_server_topic_spec_t spec = {.name = name, .partition_count = 1};

	return lagging_spec(&spec, x, y, index);
}

/*
 * A node whose cluster state lags a topic create does not answer UNKNOWN_TOPIC: SUBSCRIBE and
 * PUBLISH wait for a read index of the cluster group, then run. Past the wait: BUSY. A topic that
 * does not exist is UNKNOWN_TOPIC once the node's cluster state is current.
 */
static int test_subscribe_lagging_topic(void)
{
	static ask_t a;
	rr_thread_t t;
	uint64_t index = 0;
	int cl = -1;
	int leader = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("lag1") == 0);

	/* d leads the default group and f follows both groups; neither leads the cluster group. */
	int d = leader;

	if (cl == d) {
		CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, bystander(d, d)) == 0);
	}

	cl = cluster_leader();
	CHECK(cl >= 0 && cl != d && rr_server_is_leader(srv[d], RR_GROUP_DEFAULT_ID));

	int f = bystander(cl, d);

	/* SUBSCRIBE on f waits while f's cluster state lags, and opens once it has the topic. */
	CHECK(lagging_topic("lag1", d, f, &index) == 0);
	CHECK(ask_subscribe(&a, 1, "lag1") == 0 && ask_start(f, "admin", &a, &t) == 0);

	for (int i = 0; i < 300; i++) {
		CHECK(step() == 0);
	}

	CHECK(atomic_load(&a.done) == 0);

	/* The group's leader proposes the topic once it applies the create: f's group takes it. */
	uint32_t id = 0;

	rr_server_test_cluster_apply_stop(srv[d], 0);

	for (int i = 0; rr_server_topic_find(srv[f], "lag1", &id) != RR_OK; i++) {
		CHECK(i < 20000 && step() == 0);
	}

	CHECK(atomic_load(&a.done) == 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	CHECK(ask_steps(&a, &t, 20000) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);

	/* PUBLISH on the lagging leader of the group waits too, and is never UNKNOWN_TOPIC. */
	CHECK(lagging_topic("lag2", d, f, &index) == 0);
	CHECK(ask_publish(&a, 2, "lag2", 2) == 0 && ask_start(d, "admin", &a, &t) == 0);

	for (int i = 0; i < 300; i++) {
		CHECK(step() == 0);
	}

	CHECK(atomic_load(&a.done) == 0);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	CHECK(ask_steps(&a, &t, 20000) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_PUBLISH_OK || error_of(&a, 2) == RR_NET_ERR_BUSY);

	/* Cluster state that stays behind past the wait: BUSY, which a client retries. */
	static ask_t b;
	static ask_t c;
	rr_thread_t tb;
	rr_thread_t tc;

	/* A held step can take more than a millisecond: the clients wait out the refusal. */
	a.wait_s = 60;
	b.wait_s = 60;
	c.wait_s = 60;
	CHECK(lagging_topic("lag3", d, f, &index) == 0);
	CHECK(ask_subscribe(&a, 3, "lag3") == 0 && ask_start(f, "admin", &a, &t) == 0);
	CHECK(ask_sample(&b, 6, "lag3") == 0 && ask_start(f, "admin", &b, &tb) == 0);
	CHECK(ask_begin(&c, 7, "lag3") == 0 && ask_start(d, "admin", &c, &tc) == 0);
	CHECK(ask_steps(&a, &t, 20000) == 0 && ask_steps(&b, &tb, 20000) == 0);
	CHECK(ask_steps(&c, &tc, 20000) == 0);
	CHECK(error_of(&a, 3) == RR_NET_ERR_BUSY && error_of(&b, 6) == RR_NET_ERR_BUSY);
	CHECK(error_of(&c, 7) == RR_NET_ERR_BUSY);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);

	/* A topic that does not exist. */
	CHECK(ask_subscribe(&a, 4, "nosuch") == 0 && ask_start(f, "admin", &a, &t) == 0);
	CHECK(ask_steps(&a, &t, 20000) == 0);
	CHECK(error_of(&a, 4) == RR_NET_ERR_UNKNOWN_TOPIC);
	CHECK(ask_publish(&a, 5, "nosuch", 5) == 0 && ask_start(d, "admin", &a, &t) == 0);
	CHECK(ask_steps(&a, &t, 20000) == 0);
	CHECK(error_of(&a, 5) == RR_NET_ERR_UNKNOWN_TOPIC);
	return 0;
}

/* Requests sent back to back on one connection from a thread, then their replies read in order. */
#define PIPE_MAX 40

typedef struct pipe {
	char cert[64];
	char key[64];
	uint16_t port;
	size_t count;
	uint8_t types[PIPE_MAX];
	uint8_t *bodies[PIPE_MAX];
	size_t lens[PIPE_MAX];
	uint8_t reply_types[PIPE_MAX];
	uint32_t reply_rids[PIPE_MAX];
	uint16_t reply_codes[PIPE_MAX]; /* the code of an ERROR reply */
	bool gated;                     /* after the hello, wait for go before sending */
	atomic_int hello;
	atomic_int go;
	atomic_int sent;
	atomic_int replies;
	atomic_int done;
	int rc;
} pipe_t;

static void *pipe_run(void *arg)
{
	pipe_t *p = arg;
	rrt_client_t c;
	uint8_t hello[RR_NET_CLIENT_HELLO_BYTES];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	static _Thread_local uint8_t reply[4096];
	uint8_t type = 0;
	size_t len = 0;

	p->rc = 1;

	if (rrt_client_open(&c, p->port, p->cert, p->key, ROOT "/ca.crt") == 0) {
		rr_net_client_hello_encode(&h, hello);

		bool ok = rrt_client_set_timeout(&c, 120) == 0 &&
		          rrt_client_send_frame(&c, RR_NET_FRAME_CLIENT_HELLO, hello, sizeof(hello)) == 0 &&
		          rrt_client_recv_frame(&c, &type, reply, sizeof(reply), &len) == 0 &&
		          type == RR_NET_FRAME_SERVER_HELLO;

		atomic_store(&p->hello, 1);

		while (ok && p->gated && atomic_load(&p->go) == 0) {
			sleep_ms(1);
		}

		for (size_t i = 0; ok && i < p->count; i++) {
			ok = rrt_client_send_frame(&c, p->types[i], p->bodies[i], p->lens[i]) == 0;
		}

		atomic_store(&p->sent, 1);

		for (size_t i = 0; ok && i < p->count; i++) {
			ok = rrt_client_recv_frame(&c, &type, reply, sizeof(reply), &len) == 0 && len >= 4;
			p->reply_types[i] = type;
			p->reply_rids[i] = ok ? rr_get_le32(reply) : 0;
			p->reply_codes[i] =
			    ok && type == RR_NET_FRAME_ERROR && len >= 6 ? rr_get_le16(reply + 4) : 0;
			atomic_fetch_add(&p->replies, 1);
		}

		p->rc = ok ? 0 : 1;
		rrt_client_close(&c);
	}

	atomic_store(&p->done, 1);
	return NULL;
}

/* Add a frame; the pipe owns body (from rr_alloc). */
static int pipe_add(pipe_t *p, uint8_t type, uint8_t *body, size_t len)
{
	CHECK(body != NULL && p->count < PIPE_MAX);
	p->types[p->count] = type;
	p->bodies[p->count] = body;
	p->lens[p->count] = len;
	p->count++;
	return 0;
}

static int pipe_begin(pipe_t *p, uint32_t rid, const char *topic)
{
	rr_net_begin_t m = {.request_id = rid};
	uint8_t *body = rr_alloc(RR_MEM_NET, RR_NET_BEGIN_MAX);
	size_t len = 0;

	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	CHECK(body != NULL && rr_net_begin_encode(&m, body, &len) == RR_OK);
	return pipe_add(p, RR_NET_FRAME_BEGIN, body, len);
}

/* A PUBLISH of one message of value_len bytes with idem key bytes key. */
static int pipe_publish(pipe_t *p, uint32_t rid, uint8_t mode, const char *topic, uint8_t key,
                        size_t value_len)
{
	size_t cap = RR_NET_PUBLISH_FIXED + value_len + 1024u;
	uint8_t *body = rr_alloc(RR_MEM_NET, cap);
	uint8_t *value = rr_zalloc(RR_MEM_NET, 1, value_len + 1u);
	rr_net_publish_t head = {rid, mode, RR_NET_ACK_COMMIT, 1};
	rr_record_t rec = {0};
	size_t n = 0;

	CHECK(body != NULL && value != NULL);
	memset(rec.idem_key, key, RR_IDEM_KEY_BYTES);
	rec.value = value;
	rec.value_len = (uint32_t) value_len;
	rr_net_publish_head_encode(&head, body);
	CHECK(rr_net_publish_msg_encode(topic, &rec, body + RR_NET_PUBLISH_FIXED,
	                                cap - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	rr_free(value);
	return pipe_add(p, RR_NET_FRAME_PUBLISH, body, RR_NET_PUBLISH_FIXED + n);
}

static int pipe_commit(pipe_t *p, uint32_t rid)
{
	uint8_t *body = rr_zalloc(RR_MEM_NET, 1, RR_NET_COMMIT_BYTES);

	CHECK(body != NULL);
	rr_put_le32(body, rid);
	return pipe_add(p, RR_NET_FRAME_COMMIT, body, RR_NET_COMMIT_BYTES);
}

static int pipe_start(pipe_t *p, int i, rr_thread_t *t)
{
	snprintf(p->cert, sizeof(p->cert), ROOT "/admin.crt");
	snprintf(p->key, sizeof(p->key), ROOT "/admin.key");
	p->port = ports[i];
	atomic_store(&p->hello, 0);
	atomic_store(&p->go, 0);
	atomic_store(&p->sent, 0);
	atomic_store(&p->replies, 0);
	atomic_store(&p->done, 0);
	CHECK(rr_thread_create(t, pipe_run, p) == RR_OK);
	return 0;
}

static void pipe_free(pipe_t *p)
{
	for (size_t i = 0; i < p->count; i++) {
		rr_free(p->bodies[i]);
	}

	p->count = 0;
}

/* Once every frame is sent, steps on a real millisecond each so the node takes them in. */
static int pipe_sent(pipe_t *p)
{
	for (int i = 0; atomic_load(&p->sent) == 0 && atomic_load(&p->done) == 0; i++) {
		CHECK(i < 20000 && step() == 0);
		sleep_ms(1);
	}

	for (int i = 0; i < 100; i++) {
		CHECK(step() == 0);
		sleep_ms(1);
	}

	return 0;
}

static int pipe_steps(pipe_t *p, rr_thread_t *t, int most)
{
	for (int i = 0; atomic_load(&p->done) == 0; i++) {
		CHECK(i < most && step() == 0);
		sleep_ms(1);
	}

	CHECK(rr_thread_join(t, NULL) == RR_OK && p->rc == 0);
	return 0;
}

/* A PUBLISH alone whose body has exactly body_len bytes. */
static int pipe_publish_sized(pipe_t *p, uint32_t rid, const char *topic, uint8_t key,
                              size_t body_len)
{
	CHECK(pipe_publish(p, rid, RR_NET_PUBLISH_ALONE, topic, key, 0) == 0);
	p->count--;

	size_t empty = p->lens[p->count];

	rr_free(p->bodies[p->count]);
	CHECK(body_len > empty);
	CHECK(pipe_publish(p, rid, RR_NET_PUBLISH_ALONE, topic, key, body_len - empty) == 0);
	CHECK(p->lens[p->count - 1] == body_len);
	return 0;
}

static atomic_int g_budget_waits;
static atomic_uint g_budget_wait_len; /* the body length of the last request that waited */

static void budget_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];
	const char *at = NULL;

	memcpy(buf, line, len);
	buf[len] = '\0';
	at = strstr(buf, ": a request of ");

	if (at != NULL && strstr(at, " waits for ") != NULL) {
		atomic_store(&g_budget_wait_len, (unsigned) strtoul(at + 15, NULL, 10));
		atomic_fetch_add(&g_budget_waits, 1);
	}

	if (level >= RR_LOG_WARN) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

/* Wait in real time, nothing ticked, until the count of budget waits reaches want. */
static int budget_waits_reach(int want)
{
	for (uint64_t i = 0; atomic_load(&g_budget_waits) < want; i++) {
		CHECK(i < rrt_ms(10000));
		sleep_ms(1);
	}

	return 0;
}

#define BIG_BODY 32768u

/*
 * Large requests past the first slot share client_large_publish_memory; nothing is ticked while
 * they are read, so all stay in flight. The bound is two large requests (a slot is under 8 KB):
 * the first slot and bodies at the threshold take none, the third large one waits, and it is read
 * once a reply gives its bytes back. Another connection's first request never waits.
 */
static int test_pipeline_budget(void)
{
	static pipe_t a;
	static pipe_t b;
	rr_thread_t ta;
	rr_thread_t tb;
	uint64_t index = 0;
	uint32_t id = 0;
	int d = -1;

	large_threshold = 8192;
	large_memory = 80u * 1024u;
	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&d) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("big") == 0);

	rr_server_topic_spec_t big = {.name = "big", .partition_count = 1};

	CHECK(new_topic(&big, &id, &index) == 0 && wait_applied(index, 20000) == 0);
	d = -1;
	CHECK(wait_leader(&d) == 0);

	/* a: L1 (first slot), 4 at the threshold, L2 and L3 (the bound), L4 (waits), L5. */
	uint32_t rid = 1;

	CHECK(pipe_publish_sized(&a, rid++, "big", 1, BIG_BODY) == 0);

	for (uint8_t k = 0; k < 4; k++) {
		CHECK(pipe_publish_sized(&a, rid++, "big", (uint8_t) (2u + k), 8192) == 0);
	}

	for (uint32_t k = 1; k <= 4; k++) {
		CHECK(pipe_publish_sized(&a, rid++, "big", (uint8_t) (10u + k), BIG_BODY + k) == 0);
	}

	CHECK(pipe_publish_sized(&b, 1, "big", 20, BIG_BODY + 9) == 0);
	a.gated = true;
	b.gated = true;
	CHECK(pipe_start(&a, d, &ta) == 0 && pipe_start(&b, d, &tb) == 0);

	for (int i = 0; atomic_load(&a.hello) == 0 || atomic_load(&b.hello) == 0; i++) {
		CHECK(i < 20000 && step() == 0);
		sleep_ms(1);
	}

	atomic_store(&g_budget_waits, 0);
	atomic_store(&g_budget_wait_len, 0);
	rr_log_set_level(RR_LOG_DEBUG);
	rr_log_set_sink(budget_sink, NULL);
	atomic_store(&a.go, 1);
	CHECK(budget_waits_reach(1) == 0);
	atomic_store(&b.go, 1);
	sleep_ms(300);

	int waits = atomic_load(&g_budget_waits);
	unsigned wait_len = atomic_load(&g_budget_wait_len);

	rr_log_set_sink(watch_sink, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(waits == 1 && wait_len == BIG_BODY + 3u);
	CHECK(pipe_steps(&a, &ta, 20000) == 0 && pipe_steps(&b, &tb, 20000) == 0);

	for (size_t k = 0; k < a.count; k++) {
		CHECK(a.reply_types[k] == RR_NET_FRAME_PUBLISH_OK && a.reply_rids[k] == k + 1u);
	}

	CHECK(b.reply_types[0] == RR_NET_FRAME_PUBLISH_OK);
	pipe_free(&a);
	pipe_free(&b);
	a.gated = false;
	b.gated = false;
	large_threshold = 0;
	large_memory = 0;
	return 0;
}

/*
 * PUBLISH, HEALTH, PUBLISH, TOPIC_LIST back to back: HEALTH and TOPIC_LIST are answered before the
 * publishes commit, and the replies still come in request order.
 */
static int test_pipeline_mixed_order(void)
{
	static pipe_t p;
	rr_thread_t t;
	uint64_t index = 0;
	uint32_t id = 0;
	int d = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&d) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("mix") == 0);

	rr_server_topic_spec_t mix = {.name = "mix", .partition_count = 1};

	CHECK(new_topic(&mix, &id, &index) == 0 && wait_applied(index, 20000) == 0);
	d = -1;
	CHECK(wait_leader(&d) == 0);

	uint8_t *health = rr_alloc(RR_MEM_NET, RR_NET_HEALTH_BYTES);
	uint8_t *list = rr_alloc(RR_MEM_NET, RR_NET_TOPIC_LIST_FIXED + RR_NET_ACL_TOPIC_MAX);
	rr_net_topic_list_t m = {.request_id = 4, .index = 0};
	size_t list_len = 0;

	CHECK(health != NULL && list != NULL);
	rr_net_health_encode(2, health);
	CHECK(rr_net_topic_list_encode(&m, list, &list_len) == RR_OK);
	CHECK(pipe_publish(&p, 1, RR_NET_PUBLISH_ALONE, "mix", 1, 10) == 0);
	CHECK(pipe_add(&p, RR_NET_FRAME_HEALTH, health, RR_NET_HEALTH_BYTES) == 0);
	CHECK(pipe_publish(&p, 3, RR_NET_PUBLISH_ALONE, "mix", 3, 10) == 0);
	CHECK(pipe_add(&p, RR_NET_FRAME_TOPIC_LIST, list, list_len) == 0);
	CHECK(pipe_start(&p, d, &t) == 0 && pipe_steps(&p, &t, 20000) == 0);

	static const uint8_t want[4] = {RR_NET_FRAME_PUBLISH_OK, RR_NET_FRAME_HEALTH_OK,
	                                RR_NET_FRAME_PUBLISH_OK, RR_NET_FRAME_TOPIC_INFO};

	for (uint32_t k = 0; k < 4; k++) {
		CHECK(p.reply_types[k] == want[k] && p.reply_rids[k] == k + 1u);
	}

	pipe_free(&p);
	return 0;
}

/*
 * A waiter with a request still in flight is read when another connection gives the bytes back:
 * c holds the bound, x's first request sits in the topic wait and its second waits for bytes.
 */
static int test_pipeline_budget_wake(void)
{
	static pipe_t c;
	static pipe_t x;
	rr_thread_t tc;
	rr_thread_t tx;
	uint64_t index = 0;
	uint32_t id = 0;
	int cl = -1;
	int d = -1;

	large_threshold = 8192;
	large_memory = 80u * 1024u;
	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&d) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("big") == 0);

	rr_server_topic_spec_t big = {.name = "big", .partition_count = 1};

	CHECK(new_topic(&big, &id, &index) == 0 && wait_applied(index, 20000) == 0);
	d = -1;
	CHECK(wait_leader(&d) == 0);

	if (cl == d) {
		CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, bystander(d, d)) == 0);
	}

	cl = cluster_leader();
	CHECK(cl >= 0 && cl != d && rr_server_is_leader(srv[d], RR_GROUP_DEFAULT_ID));

	int f = bystander(cl, d);

	CHECK(lagging_topic("late", d, f, &index) == 0);

	for (uint32_t k = 0; k < 4; k++) {
		CHECK(pipe_publish_sized(&c, k + 1u, "big", (uint8_t) (1u + k), BIG_BODY + k) == 0);
	}

	CHECK(pipe_publish_sized(&x, 1, "late", 10, 1024) == 0);
	CHECK(pipe_publish_sized(&x, 2, "big", 11, BIG_BODY + 7) == 0);
	CHECK(pipe_publish_sized(&x, 3, "big", 12, 50000) == 0);
	c.gated = true;
	x.gated = true;
	CHECK(pipe_start(&c, d, &tc) == 0 && pipe_start(&x, d, &tx) == 0);

	for (int i = 0; atomic_load(&c.hello) == 0 || atomic_load(&x.hello) == 0; i++) {
		CHECK(i < 20000 && step() == 0);
		sleep_ms(1);
	}

	/* Nothing is ticked until x waits: c's second and third hold the bound, its fourth waits. */
	atomic_store(&g_budget_waits, 0);
	atomic_store(&g_budget_wait_len, 0);
	rr_log_set_level(RR_LOG_DEBUG);
	rr_log_set_sink(budget_sink, NULL);
	atomic_store(&c.go, 1);
	CHECK(budget_waits_reach(1) == 0);
	CHECK(atomic_load(&g_budget_wait_len) == BIG_BODY + 3u);
	atomic_store(&x.go, 1);
	CHECK(budget_waits_reach(2) == 0);
	CHECK(atomic_load(&g_budget_wait_len) == BIG_BODY + 7u);
	CHECK(pipe_steps(&c, &tc, 20000) == 0);

	for (size_t k = 0; k < c.count; k++) {
		CHECK(c.reply_types[k] == RR_NET_FRAME_PUBLISH_OK);
	}

	/* c gave its bytes back: x's second is read and its third waits, while its first waits. */
	for (int i = 0; atomic_load(&g_budget_waits) < 3; i++) {
		CHECK(i < 2000 && step() == 0);
		sleep_ms(1);
	}

	rr_log_set_sink(watch_sink, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(atomic_load(&g_budget_wait_len) == 50000u && atomic_load(&x.replies) == 0);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	CHECK(pipe_steps(&x, &tx, 20000) == 0);
	CHECK(x.reply_rids[0] == 1 && x.reply_rids[1] == 2 && x.reply_rids[2] == 3);
	CHECK(x.reply_types[1] == RR_NET_FRAME_PUBLISH_OK &&
	      x.reply_types[2] == RR_NET_FRAME_PUBLISH_OK);
	pipe_free(&c);
	pipe_free(&x);
	c.gated = false;
	x.gated = false;
	large_threshold = 0;
	large_memory = 0;
	return 0;
}

/* The commit time of the last message of topic, sampled on node i once it has one. */
static int sample_commit_us(int i, const char *topic, uint64_t *us)
{
	static ask_t a;
	rr_net_sample_ok_t ok;

	for (int k = 0;; k++) {
		rr_thread_t t;

		CHECK(k < 100 && ask_sample(&a, 90, topic) == 0);
		CHECK(ask_start(i, "admin", &a, &t) == 0 && ask_steps(&a, &t, 20000) == 0);
		CHECK(a.reply_type == RR_NET_FRAME_SAMPLE_OK);
		CHECK(rr_net_sample_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);

		if (ok.count == 1) {
			*us = ok.commit_time_us;
			return 0;
		}

		tick_for(20);
	}
}

/*
 * BEGIN, PUBLISH in the transaction to a topic this node does not know yet, COMMIT, back to back:
 * the COMMIT waits behind the PUBLISH in the topic wait, so the commit has the message. Never a
 * refused PUBLISH and a COMMIT_OK.
 */
static int test_pipeline_twait_txn(void)
{
	static pipe_t p;
	rr_thread_t t;
	uint64_t index = 0;
	int cl = -1;
	int leader = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("base") == 0);

	int d = leader;

	if (cl == d) {
		CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, bystander(d, d)) == 0);
	}

	cl = cluster_leader();
	CHECK(cl >= 0 && cl != d && rr_server_is_leader(srv[d], RR_GROUP_DEFAULT_ID));

	int f = bystander(cl, d);

	rr_server_topic_spec_t base = {.name = "base", .partition_count = 1};
	uint32_t base_id = 0;

	CHECK(new_topic(&base, &base_id, &index) == 0 && wait_applied(index, 20000) == 0);
	CHECK(lagging_topic("late", d, f, &index) == 0);
	CHECK(pipe_begin(&p, 1, "base") == 0);
	CHECK(pipe_publish(&p, 2, RR_NET_PUBLISH_IN_TXN, "late", 9, 10) == 0);
	CHECK(pipe_commit(&p, 3) == 0);
	CHECK(pipe_start(&p, d, &t) == 0);

	CHECK(pipe_sent(&p) == 0);
	CHECK(atomic_load(&p.done) == 0);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	CHECK(pipe_steps(&p, &t, 20000) == 0);
	CHECK(p.reply_types[0] == RR_NET_FRAME_BEGIN_OK && p.reply_rids[0] == 1);
	CHECK(p.reply_rids[1] == 2 && p.reply_rids[2] == 3);
	CHECK(p.reply_types[1] == RR_NET_FRAME_PUBLISH_OK ? p.reply_types[2] == RR_NET_FRAME_COMMIT_OK
	                                                  : p.reply_types[2] == RR_NET_FRAME_ERROR);
	pipe_free(&p);

	/*
	 * A PUBLISH to an older topic, sent after one that waits, is taken only once that one left the
	 * wait. The waiting one may still be BUSY: the group takes a new topic after the cluster does.
	 */
	uint64_t release_us = 0;
	uint64_t base_us = 0;

	CHECK(lagging_topic("late2", d, f, &index) == 0);
	CHECK(pipe_publish(&p, 4, RR_NET_PUBLISH_ALONE, "late2", 10, 10) == 0);
	CHECK(pipe_publish(&p, 5, RR_NET_PUBLISH_ALONE, "base", 11, 10) == 0);
	CHECK(pipe_start(&p, d, &t) == 0);
	CHECK(pipe_sent(&p) == 0);
	CHECK(atomic_load(&p.done) == 0);
	CHECK(rr_clock_realtime_us(&release_us) == RR_OK);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	CHECK(pipe_steps(&p, &t, 20000) == 0);
	CHECK(p.reply_rids[0] == 4 && p.reply_rids[1] == 5);
	CHECK(p.reply_types[0] == RR_NET_FRAME_PUBLISH_OK ||
	      (p.reply_types[0] == RR_NET_FRAME_ERROR && p.reply_codes[0] == RR_NET_ERR_BUSY));
	CHECK(p.reply_types[1] == RR_NET_FRAME_PUBLISH_OK);
	pipe_free(&p);
	CHECK(sample_commit_us(f, "base", &base_us) == 0);
	CHECK(base_us >= release_us);
	return 0;
}

/* Send a create of name to node i: the reply is in a once ask_steps returns. */
static int ask_create(ask_t *a, int i, uint32_t rid, const char *name, rr_thread_t *t)
{
	rr_net_topic_create_t m = {.request_id = rid, .partition_count = 1};

	snprintf(m.name, sizeof(m.name), "%s", name);
	a->type = RR_NET_FRAME_TOPIC_CREATE;
	a->wait_s = 120;
	CHECK(rr_net_topic_create_encode(&m, a->body, &a->len) == RR_OK);
	return ask_start(i, "admin", a, t);
}

/*
 * A change whose cluster entry is in the log gets its own answer, never BUSY: late past the old 10
 * s deadline it waits for the apply. Applied while the data group here cannot follow, it answers
 * after the settle bound.
 */
static int test_change_late(void)
{
	static ask_t a;
	rr_thread_t t;
	rr_net_topic_create_ok_t ok;
	int cl = -1;
	int leader = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);
	CHECK(allow_admin("*") == 0);

	rr_server_test_cluster_apply_stop(srv[cl],
	                                  rr_server_applied_index(srv[cl], RR_GROUP_CLUSTER_ID));
	CHECK(ask_create(&a, cl, 1, "late1", &t) == 0);

	for (int i = 0; i < 11000; i++) {
		CHECK(step() == 0);
	}

	CHECK(atomic_load(&a.done) == 0 && cluster_leader() == cl);
	rr_server_test_cluster_apply_stop(srv[cl], 0);
	CHECK(ask_steps(&a, &t, 20000) == 0 && a.reply_type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(rr_net_topic_create_ok_decode(a.reply, a.reply_len, &ok) == RR_OK && ok.request_id == 1);

	rr_server_test_cut_group(srv[cl], RR_GROUP_DEFAULT_ID, true);
	CHECK(ask_create(&a, cl, 2, "late2", &t) == 0);

	for (int i = 0; i < 8000; i++) {
		CHECK(step() == 0);
	}

	CHECK(atomic_load(&a.done) == 0);
	CHECK(ask_steps(&a, &t, 20000) == 0 && a.reply_type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(rr_net_topic_create_ok_decode(a.reply, a.reply_len, &ok) == RR_OK && ok.request_id == 2);
	rr_server_test_cut_group(srv[cl], RR_GROUP_DEFAULT_ID, false);
	return 0;
}

static int ask_drop_dry(ask_t *a, uint32_t rid, const char *topic);

static int ask_drop(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_topic_drop_t m = {.request_id = rid};

	snprintf(m.name, sizeof(m.name), "%s", topic);
	a->type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

/* A dry run that raises the largest message of a new topic by one byte. */
static int ask_alter_new(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_topic_alter_t m = {.request_id = rid,
	                          .flags = RR_NET_ALTER_DRY_RUN,
	                          .mask = RR_NET_ALTER_MAX_MESSAGE,
	                          .expected_version = 1,
	                          .max_message_bytes = 4097};

	snprintf(m.name, sizeof(m.name), "%s", topic);
	a->type = RR_NET_FRAME_TOPIC_ALTER;
	CHECK(rr_net_topic_alter_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

/* BEGIN on open, then a PUBLISH in that transaction to topic, on one connection. */
static int ask_txn_publish(ask_t *a, uint32_t rid, const char *open, const char *topic)
{
	rr_net_begin_t b = {.request_id = rid + 1000u};

	snprintf(b.topic, sizeof(b.topic), "%s", open);
	a->first_type = RR_NET_FRAME_BEGIN;
	CHECK(rr_net_begin_encode(&b, a->first_body, &a->first_len) == RR_OK);
	CHECK(ask_publish(a, rid, topic, (uint8_t) rid) == 0);
	a->body[4] = RR_NET_PUBLISH_IN_TXN;
	return 0;
}

static int ask_ext_cmd(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_ext_command_t m = {.request_id = rid};

	snprintf(m.ext, sizeof(m.ext), "%s", "test_cmds");
	snprintf(m.op, sizeof(m.op), "%s", "echo");
	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	a->type = RR_NET_FRAME_EXT_COMMAND;
	CHECK(rr_net_ext_command_encode(&m, a->body, sizeof(a->body), &a->len) == RR_OK);
	return 0;
}

/* Start each request on node i, step, and check that none is answered yet. */
static int start_held(ask_t **asks, rr_thread_t *ts, size_t n, int i)
{
	for (size_t k = 0; k < n; k++) {
		CHECK(ask_start(i, "admin", asks[k], &ts[k]) == 0);
	}

	for (int s = 0; s < 300; s++) {
		CHECK(step() == 0);
	}

	for (size_t k = 0; k < n; k++) {
		CHECK(atomic_load(&asks[k]->done) == 0);
	}

	return 0;
}

/*
 * A drop, an alter and a PUBLISH in a transaction on the leader of the topic's group, and
 * EXT_COMMAND on a new cluster leader, do not answer UNKNOWN_TOPIC from cluster state that lags a
 * topic create.
 */
static int test_topic_admin_lagging(void)
{
	static ask_t a[4];
	ask_t *all[4] = {&a[0], &a[1], &a[2], &a[3]};
	rr_thread_t t[4];
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs = {.path = EXT_COMMANDS};
	uint64_t index = 0;
	int cl = -1;
	int leader = -1;

	hold_clock();
	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(wait_cluster_leader(&cl) == 0);
	CHECK(allow_admin("*") == 0 && wait_allowed("lag1") == 0);

	/* d leads the default group and f follows both groups; neither leads the cluster group. */
	int d = leader;

	if (cl == d) {
		CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, bystander(d, d)) == 0);
	}

	cl = cluster_leader();
	CHECK(cl >= 0 && cl != d && rr_server_is_leader(srv[d], RR_GROUP_DEFAULT_ID));

	int f = bystander(cl, d);

	CHECK(create_topic("known", &index) == 0 && wait_applied(index, 15000) == 0);

	for (int k = 0; k < 4; k++) {
		a[k].wait_s = 60;
	}

	/* On d, the leader of the group: each waits while d lags, then answers from current state. */
	CHECK(lagging_topic("lag1", d, f, &index) == 0);
	CHECK(ask_drop_dry(&a[0], 1, "lag1") == 0 && ask_alter_new(&a[1], 2, "lag1") == 0);
	CHECK(ask_drop(&a[2], 3, "lag1") == 0 && ask_txn_publish(&a[3], 4, "known", "lag1") == 0);
	CHECK(start_held(all, t, 4, d) == 0);
	CHECK(a[3].first_reply_type == RR_NET_FRAME_BEGIN_OK);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);

	for (int k = 0; k < 4; k++) {
		CHECK(ask_steps(&a[k], &t[k], 20000) == 0);
	}

	/* The data group of d can still lag: BUSY, which a client retries. */
	CHECK(a[0].reply_type == RR_NET_FRAME_TOPIC_DROP_OK || error_of(&a[0], 1) == RR_NET_ERR_BUSY);
	CHECK(a[1].reply_type == RR_NET_FRAME_TOPIC_ALTER_OK || error_of(&a[1], 2) == RR_NET_ERR_BUSY);
	CHECK(a[2].reply_type == RR_NET_FRAME_REDIRECT || error_of(&a[2], 3) == RR_NET_ERR_BUSY);
	CHECK(error_of(&a[3], 4) == RR_NET_ERR_BUSY);

	/* Cluster state that stays behind past the wait: BUSY. */
	CHECK(lagging_topic("lag2", d, f, &index) == 0);
	CHECK(ask_drop_dry(&a[0], 5, "lag2") == 0 && ask_txn_publish(&a[1], 6, "known", "lag2") == 0);
	CHECK(ask_start(d, "admin", &a[0], &t[0]) == 0 && ask_start(d, "admin", &a[1], &t[1]) == 0);
	CHECK(ask_steps(&a[0], &t[0], 20000) == 0 && ask_steps(&a[1], &t[1], 20000) == 0);
	CHECK(error_of(&a[0], 5) == RR_NET_ERR_BUSY && error_of(&a[1], 6) == RR_NET_ERR_BUSY);
	rr_server_test_cluster_apply_stop(srv[d], 0);
	rr_server_test_cluster_apply_stop(srv[f], 0);

	/* A topic that does not exist. */
	CHECK(ask_drop_dry(&a[0], 7, "nosuch") == 0 && ask_alter_new(&a[1], 8, "nosuch") == 0);
	CHECK(ask_drop(&a[2], 9, "nosuch") == 0 && ask_txn_publish(&a[3], 10, "known", "nosuch") == 0);

	for (int k = 0; k < 4; k++) {
		CHECK(ask_start(d, "admin", &a[k], &t[k]) == 0 && ask_steps(&a[k], &t[k], 20000) == 0);
		CHECK(error_of(&a[k], 7u + (uint32_t) k) == RR_NET_ERR_UNKNOWN_TOPIC);
	}

	a[3].first_type = 0;

	/* f leads the cluster group before it has applied a create: EXT_COMMAND is BUSY. */
	rr_server_topic_spec_t spec = {.name = "lag3", .partition_count = 1, .extension_count = 1};

	spec.extensions[0] = "test_cmds";
	CHECK(lagging_spec(&spec, f, d, &index) == 0);
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, f) == 0);
	CHECK(ask_ext_cmd(&a[0], 11, "lag3") == 0 && ask_start(f, "admin", &a[0], &t[0]) == 0);
	CHECK(ask_steps(&a[0], &t[0], 20000) == 0 && error_of(&a[0], 11) == RR_NET_ERR_BUSY);
	rr_server_test_cluster_apply_stop(srv[f], 0);
	rr_server_test_cluster_apply_stop(srv[d], 0);

	for (uint32_t rid = 12; a[0].reply_type != RR_NET_FRAME_EXT_COMMAND_OK; rid++) {
		CHECK(rid < 2000 && step() == 0);
		CHECK(ask_ext_cmd(&a[0], rid, "lag3") == 0 && ask_start(f, "admin", &a[0], &t[0]) == 0);
		CHECK(ask_steps(&a[0], &t[0], 20000) == 0);
		CHECK(a[0].reply_type == RR_NET_FRAME_EXT_COMMAND_OK ||
		      error_of(&a[0], rid) == RR_NET_ERR_BUSY);
	}

	CHECK(ask_ext_cmd(&a[0], 2001, "nosuch") == 0 && ask_start(f, "admin", &a[0], &t[0]) == 0);
	CHECK(ask_steps(&a[0], &t[0], 20000) == 0 && error_of(&a[0], 2001) == RR_NET_ERR_UNKNOWN_TOPIC);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	return 0;
}

/* A SUBSCRIBE sent to a follower right after the leader applied a SEEK sees that SEEK. */
static int test_subscribe_after_seek(void)
{
	static ask_t a;
	int leader = -1;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	for (uint32_t gen = 1; gen <= 12; gen++) {
		rr_net_subscribe_ok_t ok;

		CHECK(seek_on_leader(leader, gen, 1u + gen % 4u) == 0);
		CHECK(ask_subscribe(&a, 7, "orders") == 0 && ask(f, "admin", &a) == 0);
		CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
		CHECK(rr_net_subscribe_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
		CHECK(ok.generation == gen + 1u && ok.cursor == 1u + gen % 4u);
	}

	return 0;
}

/* A consumer of s7 on its own thread. It acks each message in the generation it came in. */
typedef struct seeker {
	uint16_t port;
	atomic_int go;   /* set it to send SEEK EARLIEST once message 5 is acked */
	atomic_int stop; /* set it to end the thread */
	atomic_ullong last_seq;
	atomic_int answer;      /* of the SEEK: 0 none yet, -1 SEEK_OK, else the error code */
	atomic_int ended;       /* the server ended the stream or the connection */
	atomic_int hold;        /* while set, messages are taken and not acked */
	atomic_ullong seen_seq; /* the last message taken, acked or not */
	atomic_uint seen_gen;
	atomic_int again;  /* messages up to 5 of a generation after 1 with the redelivered flag */
	atomic_int fresh;  /* the same without the flag */
	uint32_t owed_gen; /* thread only: the message to ack once hold is clear, sequence 0 for none */
	uint64_t owed_seq;
} seeker_t;

static bool seeker_ack(seeker_t *s, rrt_client_t *c, uint32_t sub_id)
{
	uint8_t ack[RR_NET_ACK_BYTES];
	rr_net_ack_t a = {0, sub_id, s->owed_gen, s->owed_seq};

	rr_net_ack_encode(&a, ack);

	if (rrt_client_send_frame(c, RR_NET_FRAME_ACK, ack, sizeof(ack)) != 0) {
		return false;
	}

	atomic_store(&s->last_seq, s->owed_seq);
	s->owed_seq = 0;
	return true;
}

/* Takes one frame. Returns false when the stream is over. */
static bool seeker_frame(seeker_t *s, rrt_client_t *c, uint32_t sub_id, uint8_t type,
                         const uint8_t *buf, size_t len)
{
	rr_net_message_t msg;
	rr_net_error_t e;

	if (type == RR_NET_FRAME_PING) {
		return rrt_client_send_frame(c, RR_NET_FRAME_PONG, buf, len) == 0;
	}

	if (type == RR_NET_FRAME_SEEK_OK) {
		atomic_store(&s->answer, -1);
		return true;
	}

	if (type == RR_NET_FRAME_ERROR && rr_net_error_decode(buf, len, &e) == RR_OK &&
	    e.request_id == 2) {
		atomic_store(&s->answer, (int) e.code);
		return true;
	}

	if (type != RR_NET_FRAME_MESSAGE || rr_net_message_decode(buf, len, &msg) != RR_OK) {
		return false;
	}

	if (msg.generation > 1u && msg.sequence <= 5u) {
		atomic_fetch_add((msg.flags & RR_NET_DELIVER_REDELIVERED) != 0 ? &s->again : &s->fresh, 1);
	}

	s->owed_gen = msg.generation;
	s->owed_seq = msg.sequence;
	atomic_store(&s->seen_gen, msg.generation);
	atomic_store(&s->seen_seq, msg.sequence);
	return atomic_load(&s->hold) != 0 || seeker_ack(s, c, sub_id);
}

static void *seeker_run(void *arg)
{
	static uint8_t buf[RR_NET_CLIENT_REPLY_MAX];
	seeker_t *s = arg;
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	rr_net_subscribe_t m = {.request_id = 1, .form = RR_NET_SUB_MESSAGE};
	rr_net_subscribe_ok_t ok = {0};
	uint8_t hello[RR_NET_CLIENT_HELLO_BYTES];
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	uint8_t seek[RR_NET_SEEK_BYTES];
	size_t blen = 0;
	rrt_client_t c;
	uint8_t type = 0;
	size_t len = 0;
	bool sent = false;

	snprintf(m.name, sizeof(m.name), "s7");
	snprintf(m.topic, sizeof(m.topic), "orders");
	rr_net_client_hello_encode(&h, hello);

	if (rr_net_subscribe_encode(&m, body, &blen) != RR_OK ||
	    rrt_client_open(&c, s->port, ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt") != 0) {
		atomic_store(&s->ended, 1);
		return NULL;
	}

	bool open = rrt_client_send_frame(&c, RR_NET_FRAME_CLIENT_HELLO, hello, sizeof(hello)) == 0 &&
	            rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0 &&
	            type == RR_NET_FRAME_SERVER_HELLO &&
	            rrt_client_send_frame(&c, RR_NET_FRAME_SUBSCRIBE, body, blen) == 0 &&
	            rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0 &&
	            type == RR_NET_FRAME_SUBSCRIBE_OK &&
	            rr_net_subscribe_ok_decode(buf, len, &ok) == RR_OK &&
	            rrt_client_set_timeout(&c, 1) == 0;

	while (open && atomic_load(&s->stop) == 0) {
		if (s->owed_seq != 0 && atomic_load(&s->hold) == 0) {
			open = seeker_ack(s, &c, ok.subscription_id);
			continue;
		}

		if (!sent && atomic_load(&s->last_seq) == 5u && atomic_load(&s->go) != 0) {
			rr_net_seek_t sk = {2, ok.subscription_id, RR_NET_SEEK_EARLIEST, 0};

			rr_net_seek_encode(&sk, seek);
			sent = rrt_client_send_frame(&c, RR_NET_FRAME_SEEK, seek, sizeof(seek)) == 0;
			open = sent;
			continue;
		}

		if (rrt_client_recv_frame(&c, &type, buf, sizeof(buf), &len) == 0) {
			open = seeker_frame(s, &c, ok.subscription_id, type, buf, len);
		} else {
			open = c.recv_why == RRT_RECV_TIMEOUT && c.recv_got == 0;
		}
	}

	rrt_client_close(&c);
	atomic_store(&s->ended, open ? 0 : 1);
	return NULL;
}

/*
 * A SEEK whose SET reaches its node only after the deadline of the request. Whatever the client is
 * told, its stream starts again from the target of the SEEK in the new generation, and what it acks
 * there is recorded.
 */
static int test_seek_applied_late(void)
{
	static seeker_t s;
	static ask_t a;
	rr_net_subscribe_ok_t ok;
	rr_thread_t t;
	int leader = -1;
	uint64_t last = 0;
	uint32_t g = 0;
	uint64_t v = 0;

	memset(&s, 0, sizeof(s));
	hold_clock();
	/* The cut follower must not lose its lease: only the SET is late. */
	limit_owner_ms = 60000;
	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	s.port = ports[f];
	CHECK(rr_thread_create(&t, seeker_run, &s) == RR_OK);

	for (int i = 0; atomic_load(&s.last_seq) != 5u; i++) {
		CHECK(i < 20000 && atomic_load(&s.ended) == 0 && step() == 0);
	}

	/* Control: before the SEEK, the acks are recorded. */
	CHECK(wait_cursor(1, "s7", 1, 5, 15000) == 0);

	/* The SET goes to the leader and applies there; the follower does not see it. */
	rr_server_test_cut_group(srv[f], RR_GROUP_DEFAULT_ID, true);
	atomic_store(&s.hold, 1);
	atomic_store(&s.go, 1);

	for (int i = 0; i < 15000 && atomic_load(&s.answer) == 0; i++) {
		CHECK(step() == 0);
	}

	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "s7", 1, &g, &v);
	CHECK(g == 2 && v == 0);
	rr_server_cursor_get(srv[f], RR_GROUP_DEFAULT_ID, 1, "s7", 1, &g, &v);
	CHECK(g == 1 && v == 5);

	/* The follower catches up. Message 6 comes after the SET in the log. */
	rr_server_test_cut_group(srv[f], RR_GROUP_DEFAULT_ID, false);
	CHECK(wait_leader(&leader) == 0);
	CHECK(commit_msg(leader, 1, 6, 6, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	/* The stream comes again from the target, in the generation of the SET. Nothing is acked yet.
	 */
	for (int i = 0; i < 10000 && atomic_load(&s.ended) == 0 &&
	                (atomic_load(&s.seen_gen) != 2u || atomic_load(&s.seen_seq) != 6u);
	     i++) {
		CHECK(step() == 0);
	}

	if (atomic_load(&s.seen_gen) != 2u || atomic_load(&s.seen_seq) != 6u) {
		fprintf(stderr, "late seek: answer %d, ended %d, the client took %llu in generation %u\n",
		        atomic_load(&s.answer), atomic_load(&s.ended),
		        (unsigned long long) atomic_load(&s.seen_seq), atomic_load(&s.seen_gen));
	}

	CHECK(atomic_load(&s.ended) == 0);
	CHECK(atomic_load(&s.seen_gen) == 2u && atomic_load(&s.seen_seq) == 6u);
	CHECK(atomic_load(&s.again) == 5 && atomic_load(&s.fresh) == 0);

	/* A consumer that connects now opens on the target and the generation of the SEEK. */
	CHECK(ask_subscribe(&a, 7, "orders") == 0);
	CHECK(ask(f, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.generation == 2 && ok.cursor == 0);

	atomic_store(&s.hold, 0);

	int recorded = wait_cursor(1, "s7", 2, 6, 15000);

	rr_server_cursor_get(srv[leader], RR_GROUP_DEFAULT_ID, 1, "s7", 1, &g, &v);

	if (recorded != 0) {
		fprintf(
		    stderr,
		    "late seek: answer %d, the client acked %llu, the cursor is at gen %u, value %llu\n",
		    atomic_load(&s.answer), (unsigned long long) atomic_load(&s.last_seq), (unsigned) g,
		    (unsigned long long) v);
	}

	CHECK(recorded == 0 && atomic_load(&s.ended) == 0);
	atomic_store(&s.stop, 1);
	CHECK(rr_thread_join(&t, NULL) == RR_OK);
	CHECK(atomic_load(&s.ended) == 0);
	limit_owner_ms = 0;
	return 0;
}

/*
 * A SET that no request of the node waits for moves the cursor under an active owner: the stream
 * starts again from it in the new generation, and the acks are recorded there.
 */
static int test_set_under_owner(void)
{
	static seeker_t s;
	rr_thread_t t;
	int leader = -1;

	memset(&s, 0, sizeof(s));
	hold_clock();
	limit_owner_ms = 60000;
	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	s.port = ports[f];
	CHECK(rr_thread_create(&t, seeker_run, &s) == RR_OK);

	for (int i = 0; atomic_load(&s.last_seq) != 5u; i++) {
		CHECK(i < 20000 && atomic_load(&s.ended) == 0 && step() == 0);
	}

	CHECK(wait_cursor(1, "s7", 1, 5, 15000) == 0);
	CHECK(rr_server_cursor_seek(srv[leader], RR_GROUP_DEFAULT_ID, 1, "s7", 1, 3) == RR_OK);

	int recorded = wait_cursor(1, "s7", 2, 5, 15000);

	if (recorded != 0) {
		fprintf(stderr, "set under owner: ended %d, the client took %llu in generation %u\n",
		        atomic_load(&s.ended), (unsigned long long) atomic_load(&s.seen_seq),
		        atomic_load(&s.seen_gen));
	}

	atomic_store(&s.stop, 1);
	CHECK(rr_thread_join(&t, NULL) == RR_OK);
	limit_owner_ms = 0;
	CHECK(recorded == 0 && atomic_load(&s.ended) == 0);
	CHECK(atomic_load(&s.seen_gen) == 2u && atomic_load(&s.again) == 2 &&
	      atomic_load(&s.fresh) == 0);
	return 0;
}

/*
 * The owner is on one node and retention passed its acked cursor. EARLIEST at another node does not
 * move the cursor: the newcomer stands by on it.
 */
static int test_start_behind_owner_elsewhere(void)
{
	static ask_t a;
	rr_server_topic_spec_t spec = {
	    .name = "orders", .partition_count = 2, .segment_bytes = 256, .retention_ms = 1000};
	rr_net_subscribe_ok_t ok;
	uint32_t id = 0;
	uint64_t last = 0;
	int leader = -1;
	int cut = 0;

	retention_check_ms = 1000;
	limit_owner_ms = 60000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0);

	for (uint8_t k = 0; k < 24; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	CHECK(allow_admin("orders") == 0);
	CHECK(wait_allowed("orders") == 0);

	int f1 = (leader + 1) % NODES;
	int f2 = (leader + 2) % NODES;

	CHECK(rr_server_lease_request(srv[f1], RR_GROUP_DEFAULT_ID, id, "s9", 101) == RR_OK);
	CHECK(wait_owner(id, "s9", (uint32_t) node_id_of(f1), 101, 15000) == 0);
	CHECK(rr_server_cursor_ack(srv[f1], RR_GROUP_DEFAULT_ID, id, "s9", 0, 3) == RR_OK);
	CHECK(wait_cursor(id, "s9", 0, 3, 15000) == 0);

	/* The commit time moves on, so the old files are past retention. */
	tick_for(2100);
	CHECK(commit_msg(leader, id, 99, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	for (int round = 0; round < 150 && !cut; round++) {
		tick_for(100);
		cut = 1;

		for (int i = 0; i < NODES; i++) {
			cut = cut && node_cut(i);
		}
	}

	CHECK(cut);

	/* The acked cursor is behind the cut. */
	CHECK(ask_subscribe(&a, 9, "orders") == 0);
	CHECK(ask(f2, "admin", &a) == 0);
	CHECK(error_of(&a, 9) == RR_NET_ERR_CURSOR_BEHIND_RETENTION);

	CHECK(ask_subscribe_start(&a, 9, "orders", RR_NET_START_EARLIEST) == 0);
	CHECK(ask(f2, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.generation == 0 && ok.cursor == 3);
	tick_for(300);

	for (int i = 0; i < NODES; i++) {
		uint32_t g = 0;
		uint64_t v = 0;

		rr_server_cursor_get(srv[i], RR_GROUP_DEFAULT_ID, id, "s9", 1, &g, &v);
		CHECK(g == 0 && v == 3);
	}

	retention_check_ms = 0;
	limit_owner_ms = 0;
	return 0;
}

/* LATEST on an unused name at a follower: the leader writes the move, and the follower opens on it.
 */
static int test_subscribe_latest(void)
{
	static ask_t a;
	rr_net_subscribe_ok_t ok;
	int leader = -1;

	CHECK(behind_setup(&leader) == 0);

	int f = (leader + 1) % NODES;

	CHECK(ask_subscribe_start(&a, 9, "orders", RR_NET_START_LATEST) == 0);
	CHECK(ask(f, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.generation == 1 && ok.cursor == 5);
	CHECK(wait_cursor(1, "s9", 1, 5, 15000) == 0);
	return 0;
}

/* Tick until cluster leader at has a report of the extension from every node. */
static int wait_ext_known(int at, const char *name)
{
	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		int running = 0;
		int known = 0;

		for (int i = 0; i < SLOTS; i++) {
			running += srv[i] != NULL;
			known += srv[i] != NULL && rr_server_ext_node_state(srv[at], node_id_of(i), name) == 1;
		}

		if (known == running) {
			return 0;
		}

		CHECK(now_ms() < end);
	}
}

static int ask_transfer(ask_t *a, uint32_t rid, const char *group)
{
	rr_net_leader_transfer_t m = {.request_id = rid};

	snprintf(m.group, sizeof(m.group), "%s", group);
	a->type = RR_NET_FRAME_LEADER_TRANSFER;
	return rr_net_leader_transfer_encode(&m, a->body, &a->len) == RR_OK ? 0 : -1;
}

/* Node 4 answers a transfer of group 2 with a REDIRECT to the leader that its reports name. */
static int transfer_elsewhere(uint32_t rid)
{
	static ask_t a;
	uint64_t term = 0;
	int g2 = -1;

	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_transfer(&a, rid, "billing") == 0 && ask(3, "admin", &a) == 0);
		CHECK(error_of(&a, rid) != RR_NET_ERR_NOT_FOUND);

		if (g2_reported(&g2, &term) == 0 && redirected_to(&a, rid, g2, term)) {
			return 0;
		}
	}
}

/*
 * Node 4, which group 2 does not list, lists the group's topics from the cluster table with 0
 * messages. As the cluster leader it creates a topic in group 2 and alters and extends one, and
 * each answer comes once its cluster entry is applied, not at the deadline.
 */
static int test_group_elsewhere_admin(void)
{
	static rr_net_topic_info_t info;
	static ask_t a;
	static ask_t tr;
	rr_ext_spec_t xs = {.path = EXT_LEADER};
	rr_ext_manager_t *ext = NULL;
	uint64_t at = 0;

	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(elsewhere_setup(&at) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(list_at(3, 0, &info) == 0);

		if (info.total == 1) {
			break;
		}
	}

	CHECK(strcmp(info.name, "bills") == 0 && strcmp(info.group, "billing") == 0);
	CHECK(info.partition_count == 1 && info.messages == 0 && info.settings_version > 0);

	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, 3) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !rr_server_test_admin_ready(srv[3]);
	     tick_for(20)) {
		CHECK(now_ms() < end);
	}

	/* A new cluster leader refuses an enable until every node reported its extensions. */
	CHECK(wait_ext_known(3, "test_leader") == 0);

	rr_net_topic_create_t c = {.request_id = 71, .partition_count = 1};
	rr_net_topic_create_ok_t cok;

	snprintf(c.name, sizeof(c.name), "bills2");
	snprintf(c.group, sizeof(c.group), "billing");
	a.type = RR_NET_FRAME_TOPIC_CREATE;
	CHECK(rr_net_topic_create_encode(&c, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(rr_net_topic_create_ok_decode(a.reply, a.reply_len, &cok) == RR_OK && cok.topic_id > 0);

	rr_net_topic_alter_t al = {.request_id = 72,
	                           .flags = RR_NET_ALTER_CONFIRM_REDUCTION,
	                           .mask = RR_NET_ALTER_MAX_MESSAGE,
	                           .expected_version = info.settings_version,
	                           .max_message_bytes = info.max_message_bytes / 2u};
	rr_net_topic_alter_ok_t aok;

	snprintf(al.name, sizeof(al.name), "bills");
	a.type = RR_NET_FRAME_TOPIC_ALTER;
	CHECK(rr_net_topic_alter_encode(&al, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(a.reply, a.reply_len, &aok) == RR_OK);
	CHECK(aok.settings_version == info.settings_version + 1u && aok.index > 0);
	CHECK(aok.flags == RR_NET_ALTER_NOT_HOSTED);

	/* A retention cut needs the group's files for its preview: here they are not read. */
	rr_net_topic_alter_t cut = {.request_id = 74,
	                            .flags = RR_NET_ALTER_CONFIRM_REDUCTION,
	                            .mask = RR_NET_ALTER_RETENTION,
	                            .expected_version = aok.settings_version,
	                            .retention_ms = 3600000};

	snprintf(cut.name, sizeof(cut.name), "bills");
	CHECK(rr_net_topic_alter_encode(&cut, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(a.reply, a.reply_len, &aok) == RR_OK);
	CHECK(aok.flags == RR_NET_ALTER_NOT_HOSTED && aok.index > 0);
	CHECK(aok.reductions == RR_NET_ALTER_RETENTION && aok.new_retention_ms == 3600000);
	CHECK(aok.detach_files == 0 && aok.detach_bytes == 0 && aok.detach_messages == 0);

	rr_net_topic_ext_t ex = {.request_id = 73, .expected_version = info.ext_version};
	rr_net_topic_ext_ok_t eok;

	snprintf(ex.name, sizeof(ex.name), "bills");
	snprintf(ex.enable.name[0], sizeof(ex.enable.name[0]), "test_leader");
	ex.enable.count = 1;
	a.type = RR_NET_FRAME_TOPIC_EXT;
	CHECK(rr_net_topic_ext_encode(&ex, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_EXT_OK);
	CHECK(rr_net_topic_ext_ok_decode(a.reply, a.reply_len, &eok) == RR_OK);
	CHECK(eok.added == 1 && eok.ext_version == info.ext_version + 1u);

	/* The list on node 4 follows: both topics, the new settings. */
	CHECK(list_at(3, 0, &info) == 0 && info.total == 2 && strcmp(info.name, "bills") == 0);
	CHECK(info.settings_version == aok.settings_version && info.exts.count == 1);
	CHECK(list_at(3, 1, &info) == 0 && strcmp(info.name, "bills2") == 0);
	CHECK(strcmp(info.group, "billing") == 0 && info.messages == 0);

	/* A real drop is made, with the counts from the table only; the group keeps "bills". */
	rr_net_topic_drop_t dr = {.request_id = 75};
	rr_net_topic_drop_ok_t dok;

	CHECK(allow_admin("bills2") == 0);
	CHECK(wait_allowed("bills2") == 0);

	snprintf(dr.name, sizeof(dr.name), "bills2");
	a.type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&dr, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(rr_net_topic_drop_ok_decode(a.reply, a.reply_len, &dok) == RR_OK);
	CHECK(dok.flags == RR_NET_DROP_NOT_HOSTED && dok.index > 0 && dok.topic_id == cok.topic_id);
	CHECK(dok.partitions == 1 && dok.messages == 0 && dok.bytes == 0 && dok.group[0] == '\0');
	CHECK(dok.acl_rules == 1);
	CHECK(list_at(3, 0, &info) == 0 && info.total == 1 && strcmp(info.name, "bills") == 0);

	/* A transfer of a group not run here goes to its leader; a name no group has is NOT_FOUND. */
	CHECK(transfer_elsewhere(77) == 0);
	CHECK(ask_transfer(&tr, 78, "nope") == 0 && ask(3, "admin", &tr) == 0);
	CHECK(error_of(&tr, 78) == RR_NET_ERR_NOT_FOUND);

	/* Listed but not open yet: its topics are not shown, and a drop waits, until the group opens.
	 */
	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(at, "1234", "VVV-", &at) == 0);
	CHECK(list_at(3, 0, &info) == 0 && info.total == 0);
	dr.request_id = 76;
	snprintf(dr.name, sizeof(dr.name), "bills");
	CHECK(rr_net_topic_drop_encode(&dr, a.body, &a.len) == RR_OK && ask(3, "admin", &a) == 0);
	CHECK(error_of(&a, 76) == RR_NET_ERR_BUSY);
	CHECK(transfer_elsewhere(79) == 0);
	rr_server_test_hold_group(srv[3], 0);

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	rr_ext_unload(ext);
	return 0;
}

static int ask_drop_dry(ask_t *a, uint32_t rid, const char *topic)
{
	rr_net_topic_drop_t m = {.request_id = rid, .flags = RR_NET_DROP_DRY_RUN};

	snprintf(m.name, sizeof(m.name), "%s", topic);
	a->type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

static int ask_alter_dry(ask_t *a, uint32_t rid, const rr_net_topic_info_t *info)
{
	rr_net_topic_alter_t m = {.request_id = rid,
	                          .flags = RR_NET_ALTER_DRY_RUN,
	                          .mask = RR_NET_ALTER_MAX_MESSAGE,
	                          .expected_version = info->settings_version,
	                          .max_message_bytes = info->max_message_bytes + 1u};

	snprintf(m.name, sizeof(m.name), "%s", info->name);
	a->type = RR_NET_FRAME_TOPIC_ALTER;
	CHECK(rr_net_topic_alter_encode(&m, a->body, &a->len) == RR_OK);
	return 0;
}

/*
 * Dry runs of a drop and an alter are answered by the leader of the topic's group. Node 4, outside
 * group 2, and a follower of group 2 redirect them to that leader. So does node 4 once the row
 * lists it, until it opens the group.
 */
static int test_group_elsewhere_dry(void)
{
	static rr_net_topic_info_t info;
	static ask_t a;
	rr_net_topic_drop_ok_t dok;
	rr_net_topic_alter_ok_t aok;
	uint64_t at = 0;
	uint64_t term = 0;
	uint64_t seen = 0;
	int g2 = -1;

	CHECK(elsewhere_setup(&at) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(list_at(3, 0, &info) == 0);

		if (info.total == 1) {
			break;
		}
	}

	/* Node 4 leads the cluster group, so a redirect to it is never one to the group 2 leader. */
	CHECK(transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, 3) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_drop_dry(&a, 81, "bills") == 0 && ask(3, "admin", &a) == 0);

		if (g2_reported(&g2, &term) == 0 && redirected_to(&a, 81, g2, term)) {
			break;
		}
	}

	CHECK(ask_alter_dry(&a, 82, &info) == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, 82, g2, term));

	int follower = (g2 + 1) % NODES;

	CHECK(ask_alter_dry(&a, 83, &info) == 0 && ask(follower, "admin", &a) == 0);
	CHECK(redirect_target(&a, 83, &seen) == g2);
	CHECK(ask_drop_dry(&a, 84, "bills") == 0 && ask(follower, "admin", &a) == 0);
	CHECK(redirect_target(&a, 84, &seen) == g2);

	/* Node g2 follows the cluster group: it answers from its table, though the term just moved. */
	CHECK(ask_alter_dry(&a, 85, &info) == 0 && ask(g2, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(a.reply, a.reply_len, &aok) == RR_OK);
	CHECK(aok.flags == RR_NET_ALTER_DRY_RUN && aok.index == 0 &&
	      aok.settings_version == info.settings_version);
	CHECK(ask_drop_dry(&a, 86, "bills") == 0 && ask(g2, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(rr_net_topic_drop_ok_decode(a.reply, a.reply_len, &dok) == RR_OK);
	CHECK(dok.flags == RR_NET_DROP_DRY_RUN && dok.index == 0 && strcmp(dok.group, "billing") == 0);

	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(at, "1234", "VVV-", &at) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_drop_dry(&a, 87, "bills") == 0 && ask(3, "admin", &a) == 0);

		if (g2_reported(&g2, &term) == 0 && redirected_to(&a, 87, g2, term)) {
			break;
		}
	}

	CHECK(ask_alter_dry(&a, 88, &info) == 0 && ask(3, "admin", &a) == 0);
	CHECK(redirected_to(&a, 88, g2, term));
	rr_server_test_hold_group(srv[3], 0);
	return 0;
}

/* The term in which founder from leads the default group, in the report of it that node at keeps.
 */
static int default_reported(int at, int from, uint64_t *term)
{
	static rr_server_test_report_t r;

	if (rr_server_test_peer_report(srv[at], node_id_of(from), &r) != RR_OK) {
		return -1;
	}

	for (uint16_t i = 0; i < r.health.led_count; i++) {
		if (r.led[i].group_id == RR_GROUP_DEFAULT_ID) {
			*term = r.led[i].term;
			return 0;
		}
	}

	return -1;
}

/* Node at keeps a report of founder from in this state, leading the default group when term != 0.
 */
static int inject_default(int at, int from, uint8_t state, uint64_t term)
{
	rr_net_node_health_t m = {.state = state, .hosted = 1, .led_count = term != 0 ? 1 : 0};
	rr_net_node_led_t led[1] = {{.group_id = RR_GROUP_DEFAULT_ID, .term = term}};
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	if (state == RR_NET_HEALTH_STATE_UNHEALTHY) {
		m.reasons = RR_NET_HEALTH_APPLY_STOPPED;
	}

	CHECK(rr_net_node_health_encode(&m, led, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[at], RR_GROUP_CLUSTER_ID, node_id_of(from), body, len) ==
	      RR_OK);
	return 0;
}

/* One of the eight requests that need the default group when it is asked for the topic. */
static int ask_kind(ask_t *a, int kind, uint32_t rid, const char *topic,
                    const rr_net_topic_info_t *info)
{
	rr_net_publish_t in_txn = {rid, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, 1};
	rr_net_topic_info_t named = *info;

	snprintf(named.name, sizeof(named.name), "%s", topic);

	switch (kind) {
		case 0:
			return ask_publish(a, rid, topic, 9);
		case 1:
			return ask_begin(a, rid, topic);
		case 2:
			CHECK(ask_publish(a, rid, topic, 9) == 0);
			rr_net_publish_head_encode(&in_txn, a->body);
			return 0;
		case 3:
			a->type = RR_NET_FRAME_PREPARE;
			a->len = RR_NET_PREPARE_BYTES;
			rr_net_prepare_encode(rid, a->body);
			return 0;
		case 4:
			return ask_drop_dry(a, rid, topic);
		case 5:
			return ask_alter_dry(a, rid, &named);
		case 6:
			return ask_subscribe(a, rid, topic);
		default:
			return ask_sample(a, rid, topic);
	}
}

#define KIND_WRITES 6 /* kinds 0 to 5 go to the leader, 6 and 7 are a reader's */
#define KINDS 8

/*
 * A node that the default group lists and that does not have it open, as after a failed open. A
 * request that needs the group, for a topic of it or for a name in no table, is sent to another
 * member: a write to the leader that the reports name, a reader to the member that does not lead.
 * With no member to name the answer is BUSY. Without the right it is DENIED. The other group of
 * the node is served, and the default group opens again from its files.
 */
static int test_default_group_closed(void)
{
	static rr_server_test_group_t t;
	static rr_net_topic_info_t info;
	static ask_t a;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	const char *names[2] = {"orders", "nothing"};
	uint64_t last = 0;
	uint64_t term = 0;
	uint64_t got = 0;
	uint32_t bills = 0;
	uint32_t rid = 1;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(create_topic("orders", &last) == 0 && wait_applied(last, 15000) == 0);
	CHECK(new_topic(&spec, &bills, &last) == 0 && wait_group(1, NODES, &g2) == 0);
	CHECK(allow_admin("orders") == 0 && wait_allowed("orders") == 0);
	CHECK(allow_admin("bills") == 0 && wait_allowed("bills") == 0);
	CHECK(allow_admin("nothing") == 0 && wait_allowed("nothing") == 0);
	CHECK(rrt_issue(pki_ca, "spiffe://rr.test/user", ROOT "/user.crt", ROOT "/user.key") == 0);
	CHECK(wait_leader(&leader) == 0 && list_at(leader, 0, &info) == 0);
	CHECK(strcmp(info.name, "orders") == 0);

	int x = (leader + 1) % NODES;
	int other = (leader + 2) % NODES;

	rr_server_test_hold_group(srv[x], RR_GROUP_DEFAULT_ID);
	rr_server_test_close_group(srv[x], RR_GROUP_DEFAULT_ID);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		uint8_t state = 0;
		uint32_t reasons = 0;

		CHECK(now_ms() < end);

		if (rr_server_test_group(srv[x], RR_GROUP_DEFAULT_ID, &t) == RR_ERR_NOT_FOUND &&
		    rr_server_test_group(srv[leader], RR_GROUP_DEFAULT_ID, &t) == RR_OK && t.leader &&
		    default_reported(x, leader, &term) == 0 && term == t.term &&
		    rr_server_node_health(srv[x], node_id_of(other), &state, &reasons) != 0) {
			break;
		}
	}

	for (int i = 0; i < NODES; i++) {
		rr_server_test_health_period(srv[i], 3600ull * 1000000ull);
	}

	CHECK(rr_server_is_leader(srv[x], RR_GROUP_DEFAULT_ID) == 0);
	CHECK(rr_server_test_group(srv[x], 2, &t) == RR_OK);

	/* A topic of the group and a name in no table get the same answer. */
	for (int n = 0; n < 2; n++) {
		for (int kind = 0; kind < KINDS; kind++, rid++) {
			CHECK(ask_kind(&a, kind, rid, names[n], &info) == 0 && ask(x, "admin", &a) == 0);
			CHECK(kind < KIND_WRITES ? redirected_in(&a, rid, RR_GROUP_DEFAULT_ID, leader, term,
			                                         RR_NET_REDIRECT_LEADER)
			                         : redirected_in(&a, rid, RR_GROUP_DEFAULT_ID, other, term,
			                                         RR_NET_REDIRECT_MEMBER));
		}
	}

	/* A publish that is refused as malformed on the leader is sent there too. */
	rr_net_publish_t two = {rid, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, 2};

	CHECK(ask_publish(&a, rid, "orders", 9) == 0);
	rr_net_publish_head_encode(&two, a.body);
	CHECK(ask(x, "admin", &a) == 0 &&
	      redirected_in(&a, rid++, RR_GROUP_DEFAULT_ID, leader, term, RR_NET_REDIRECT_LEADER));

	/* A real drop or alter of a name in no table is the cluster leader's to refuse. */
	rr_net_topic_drop_t dr = {.request_id = rid};
	rr_net_topic_alter_t al = {.request_id = rid + 1u,
	                           .mask = RR_NET_ALTER_MAX_MESSAGE,
	                           .max_message_bytes = info.max_message_bytes + 1u};
	bool leads = rr_server_is_leader(srv[x], RR_GROUP_CLUSTER_ID) != 0;

	snprintf(dr.name, sizeof(dr.name), "nothing");
	snprintf(al.name, sizeof(al.name), "nothing");
	a.type = RR_NET_FRAME_TOPIC_DROP;
	CHECK(rr_net_topic_drop_encode(&dr, a.body, &a.len) == RR_OK && ask(x, "admin", &a) == 0);
	CHECK(leads ? error_of(&a, rid) == RR_NET_ERR_UNKNOWN_TOPIC
	            : a.reply_type == RR_NET_FRAME_REDIRECT);
	a.type = RR_NET_FRAME_TOPIC_ALTER;
	CHECK(rr_net_topic_alter_encode(&al, a.body, &a.len) == RR_OK && ask(x, "admin", &a) == 0);
	CHECK(leads ? error_of(&a, rid + 1u) == RR_NET_ERR_UNKNOWN_TOPIC
	            : a.reply_type == RR_NET_FRAME_REDIRECT);
	rid += 2;

	/* Twice more for a reader: the turn never comes to this node or to the leader. */
	for (int k = 0; k < 4; k++, rid++) {
		CHECK(ask_kind(&a, 6 + k % 2, rid, "orders", &info) == 0 && ask(x, "admin", &a) == 0);
		CHECK(redirected_in(&a, rid, RR_GROUP_DEFAULT_ID, other, term, RR_NET_REDIRECT_MEMBER));
	}

	/* Without the right: DENIED, whether the topic exists or not. */
	const int by_right[4] = {0, 1, 6, 7};

	for (int n = 0; n < 2; n++) {
		for (int k = 0; k < 4; k++, rid++) {
			CHECK(ask_kind(&a, by_right[k], rid, names[n], &info) == 0);
			CHECK(ask(x, "user", &a) == 0 && error_of(&a, rid) == RR_NET_ERR_DENIED);
		}
	}

	/* The other group of the node is not touched. */
	CHECK(ask_subscribe(&a, rid, "bills") == 0 && ask(x, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK || redirect_target(&a, rid, &got) >= 0);
	rid++;

	/* The member that does not lead is unhealthy: a reader goes to the leader. */
	CHECK(inject_default(x, other, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);

	for (int kind = 0; kind < KINDS; kind++, rid++) {
		CHECK(ask_kind(&a, kind, rid, "orders", &info) == 0 && ask(x, "admin", &a) == 0);
		CHECK(redirected_in(&a, rid, RR_GROUP_DEFAULT_ID, leader, term, RR_NET_REDIRECT_LEADER));
	}

	/* No report names a leader: a write goes to the member that is left, the healthy one. */
	CHECK(inject_default(x, leader, RR_NET_HEALTH_STATE_OK, 0) == 0);

	for (int kind = 0; kind < KINDS; kind++, rid++) {
		CHECK(ask_kind(&a, kind, rid, "orders", &info) == 0 && ask(x, "admin", &a) == 0);
		CHECK(redirected_in(&a, rid, RR_GROUP_DEFAULT_ID, leader, 0, RR_NET_REDIRECT_MEMBER));
	}

	/* No member to name: BUSY from every request. */
	CHECK(inject_default(x, leader, RR_NET_HEALTH_STATE_UNHEALTHY, 0) == 0);

	for (int n = 0; n < 2; n++) {
		for (int kind = 0; kind < KINDS; kind++, rid++) {
			CHECK(ask_kind(&a, kind, rid, names[n], &info) == 0 && ask(x, "admin", &a) == 0);
			CHECK(error_of(&a, rid) == RR_NET_ERR_BUSY);
		}
	}

	for (int i = 0; i < NODES; i++) {
		rr_server_test_health_period(srv[i], 0);
	}

	/* The group opens again from its files and follows the leader. */
	rr_server_test_hold_group(srv[x], 0);
	CHECK(wait_leader(&leader) == 0 && commit_msg(leader, 1, 1, 1, &last) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		CHECK(now_ms() < end);

		if (rr_server_test_group(srv[x], RR_GROUP_DEFAULT_ID, &t) == RR_OK && t.applied >= last) {
			break;
		}
	}

	return 0;
}

/* A checkpoint round saves one group a tick with no budget, in id order, the cluster group first.
 */
static int test_checkpoint_spread(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {.partition_count = 1, .create_group = true};
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint32_t topics[SPREAD_LAST + 1] = {0};
	uint64_t at[SPREAD_LAST + 1] = {0};
	uint64_t index = 0;
	char name[2][8];
	int leader = -1;
	int saved = -1;
	int x = 0;

	hold_clock();
	checkpoint_ms = 3000;
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	checkpoint_ms = 0;

	for (uint32_t g = 2; g <= SPREAD_LAST; g++) {
		snprintf(name[0], sizeof(name[0]), "s%u", (unsigned) g);
		snprintf(name[1], sizeof(name[1]), "g%u", (unsigned) g);
		spec.name = name[0];
		spec.group = name[1];
		CHECK(new_topic(&spec, &topics[g], &index) == 0);
		CHECK(rr_server_test_group(srv[x], g, &t) == RR_OK && t.topics == 1);
	}

	rr_server_test_checkpoint_budget(srv[x], 0);
	CHECK(round_started(x, topics[2], 1) == 0);
	CHECK(new_topic(&plain, &topics[1], &index) == 0);

	for (uint32_t g = 2; g <= SPREAD_LAST; g++) {
		CHECK(commit_on(g, topics[g], 2, &at[g]) == 0);
	}

	/* The next round has not started yet: every group is dirty. */
	for (uint32_t g = 0; g <= SPREAD_LAST; g++) {
		CHECK(saved_of(x, g) < applied_of(x, g));
	}

	for (uint32_t g = 0; g <= SPREAD_LAST; g++) {
		CHECK(next_saved(x, &saved) == 0 && saved == (int) g);
		CHECK(saved_of(x, g) == applied_of(x, g));
	}

	/* Group 2 is opened again at the end of the list: the round still goes by group id. */
	rr_server_test_close_group(srv[x], 2);
	CHECK(round_started(x, topics[2], 3) == 0);

	for (uint32_t g = 2; g <= SPREAD_LAST; g++) {
		CHECK(commit_on(g, topics[g], 4, &at[g]) == 0);
	}

	CHECK(next_saved(x, &saved) == 0 && saved == 2);

	/* A group closed at the cursor does not end the round. Opened again, it is clean. */
	uint64_t start = guard_ms();

	rr_server_test_close_group(srv[x], 3);
	CHECK(next_saved(x, &saved) == 0);

	/* A checkpoint pending at the close is saved as its store stops: the group opens at it. */
	if (saved == 3) {
		CHECK(saved_of(x, 3) >= at[3] && next_saved(x, &saved) == 0);
	}

	CHECK(saved == 4);
	CHECK(guard_ms() - start < 1000 && saved_of(x, 4) >= at[4]);
	return 0;
}

/* True when every peer keeps a report of node x whose led list holds groups 2 and 3 in order. */
static bool peers_see_led_order(int x)
{
	static rr_server_test_report_t r;

	for (int i = 0; i < NODES; i++) {
		if (i == x) {
			continue;
		}

		if (rr_server_test_peer_report(srv[i], node_id_of(x), &r) != RR_OK) {
			return false;
		}

		int at2 = -1;
		int at3 = -1;

		for (uint16_t j = 0; j < r.health.led_count; j++) {
			if (r.led[j].group_id == 2) {
				at2 = j;
			} else if (r.led[j].group_id == 3) {
				at3 = j;
			}
		}

		if (at2 < 0 || at3 < at2) {
			return false;
		}
	}

	return true;
}

/* A node that opens group 3 before group 2 still reports the groups it leads in id order. */
static int test_led_order(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t bills = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t audits = {
	    .name = "audits", .partition_count = 1, .group = "audit", .create_group = true};
	uint64_t index = 0;
	uint32_t id = 0;
	int leader = -1;
	const int x = 0;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	rr_server_test_hold_group(srv[x], 2);

	/* Node x holds group 2, so only the second create can wait for every founder. */
	for (rr_status_t st = RR_ERR_EXT_MISSING; st != RR_OK; tick_for(20)) {
		int cl = cluster_leader();

		CHECK(cl >= 0);
		st = rr_server_topic_create(srv[cl], &bills, &id, &index);
		CHECK(st == RR_OK || st == RR_ERR_EXT_MISSING);
	}

	CHECK(new_topic(&audits, &id, &index) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000); rr_server_test_group(srv[x], 3, &t) != RR_OK ||
	                                              rr_server_test_group(srv[x], 2, &t) == RR_OK;
	     tick_for(20)) {
		CHECK(now_ms() < end);
	}

	rr_server_test_hold_group(srv[x], 0);
	CHECK(transfer_group(2, "billing", x) == 0 && transfer_group(3, "audit", x) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000); !peers_see_led_order(x); tick_for(20)) {
		CHECK(now_ms() < end);
	}

	return 0;
}

/* The GROUP_INFO of the group with that name, as node i answers it. */
static int group_info(int i, const char *name, rr_net_group_info_t *out)
{
	static ask_t a;
	rr_net_group_list_t m = {.request_id = 70};

	do {
		a.type = RR_NET_FRAME_GROUP_LIST;
		a.len = RR_NET_GROUP_LIST_BYTES;
		rr_net_group_list_encode(&m, a.body);
		CHECK(ask(i, "admin", &a) == 0 && a.reply_type == RR_NET_FRAME_GROUP_INFO);
		CHECK(rr_net_group_info_decode(a.reply, a.reply_len, out) == RR_OK);
		CHECK(m.index < out->count);
		m.index++;
	} while (strcmp(out->name, name) != 0);

	return 0;
}

/* The row flags of node x in a GROUP_INFO, or -1 when it has no row. */
static int member_flags(const rr_net_group_info_t *g, int x)
{
	for (uint8_t i = 0; i < g->member_count; i++) {
		if (g->members[i].id == node_id_of(x)) {
			return g->members[i].flags;
		}
	}

	return -1;
}

/* Ask node from to move the lead of a group to node to. The error code, or 0 when it started. */
static int transfer_answer(int from, const char *name, int to)
{
	static ask_t a;
	rr_net_leader_transfer_t m = {.request_id = 91, .port = ports[to]};

	snprintf(m.host, sizeof(m.host), "127.0.0.1");
	snprintf(m.group, sizeof(m.group), "%s", name);
	a.type = RR_NET_FRAME_LEADER_TRANSFER;
	CHECK(rr_net_leader_transfer_encode(&m, a.body, &a.len) == RR_OK);
	CHECK(ask(from, "admin", &a) == 0);
	return a.reply_type == RR_NET_FRAME_LEADER_TRANSFER_OK ? 0 : error_of(&a, 91);
}

/*
 * A node with a data group closed reports degraded and names the group. The others mark the group
 * and the member, refuse the node as a leader of that group, and accept it for another.
 */
static int test_group_not_open(void)
{
	static rr_server_test_group_t t;
	static rr_net_group_info_t info;
	static ask_t a;
	rr_server_topic_spec_t bills = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t audits = {
	    .name = "audits", .partition_count = 1, .group = "audit", .create_group = true};
	rr_net_health_ok_t ok;
	const uint32_t closed[1] = {2};
	uint64_t index = 0;
	uint32_t id = 0;
	int leader = -1;
	const int x = 1;
	const int z = 2;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&bills, &id, &index) == 0 && new_topic(&audits, &id, &index) == 0);
	CHECK(transfer_group(2, "billing", 0) == 0 && transfer_group(3, "audit", 0) == 0);
	CHECK(wait_not_open(x, closed, 0) == 0);
	CHECK(group_info(0, "billing", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) == 0);
	CHECK(member_flags(&info, x) == RR_NET_NODE_VOTING);

	rr_server_test_hold_group(srv[x], 2);
	rr_server_test_close_group(srv[x], 2);

	for (uint64_t end = now_ms() + rrt_ms(30000); rr_server_test_group(srv[x], 2, &t) == RR_OK;
	     tick_for(20)) {
		CHECK(now_ms() < end);
	}

	CHECK(wait_not_open(x, closed, 1) == 0);
	CHECK(wait_not_open(z, closed, 0) == 0);

	a.type = RR_NET_FRAME_HEALTH;
	a.len = RR_NET_HEALTH_BYTES;
	rr_net_health_encode(71, a.body);
	CHECK(ask(x, "admin", &a) == 0 && a.reply_type == RR_NET_FRAME_HEALTH_OK);
	CHECK(rr_net_health_ok_decode(a.reply, a.reply_len, &ok) == RR_OK);
	CHECK(ok.state == RR_NET_HEALTH_STATE_DEGRADED && ok.reasons == RR_NET_HEALTH_GROUP_NOT_OPEN);

	/* A node that runs the group marks it and the member. The node itself has no rows for it. */
	CHECK(group_info(0, "billing", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) != 0);
	CHECK(member_flags(&info, x) == (RR_NET_NODE_VOTING | RR_NET_NODE_GROUP_NOT_OPEN));
	CHECK(member_flags(&info, z) == RR_NET_NODE_VOTING);
	CHECK(member_flags(&info, 0) == (RR_NET_NODE_VOTING | RR_NET_NODE_LEADER | RR_NET_NODE_SELF));
	CHECK(group_info(0, "audit", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) == 0);
	CHECK(member_flags(&info, x) == RR_NET_NODE_VOTING);
	CHECK(group_info(x, "billing", &info) == 0 && info.member_count == 0);
	CHECK((info.flags & (RR_NET_GROUP_HOSTED | RR_NET_GROUP_DEGRADED)) == RR_NET_GROUP_DEGRADED);
	CHECK(group_info(x, "audit", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) == 0);

	/* The leader sends a reader to a member that has the group open, never to the node. */
	uint64_t got = 0;

	CHECK(allow_admin("bills") == 0 && wait_allowed("bills") == 0);

	for (uint32_t rid = 100; rid < 108; rid++) {
		CHECK((rid % 2 == 0 ? ask_subscribe(&a, rid, "bills") : ask_sample(&a, rid, "bills")) == 0);
		CHECK(ask(0, "admin", &a) == 0);
		CHECK(redirect_target(&a, rid, &got) == z);
	}

	/* Listed without a vote, the node does not mark the group: it is still not open on it. */
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "V-V", &index) == 0);
	CHECK(wait_not_open(x, closed, 1) == 0);
	CHECK(group_info(x, "billing", &info) == 0 && info.flags == 0 && info.member_count == 0);
	CHECK(set_group2(index, "123", "VVV", &index) == 0);
	CHECK(group_info(x, "billing", &info) == 0 && info.flags == RR_NET_GROUP_DEGRADED);

	/* Its copy held every committed entry when it closed: only the report keeps the lead away. */
	CHECK(transfer_answer(0, "billing", x) == RR_NET_ERR_NOT_CAUGHT_UP);
	CHECK(transfer_group(3, "audit", x) == 0);

	/* Degraded for a second reason: not a target, whatever the group. */
	static rr_net_node_health_t m;
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	m.state = RR_NET_HEALTH_STATE_DEGRADED;
	m.reasons = RR_NET_HEALTH_GROUP_NOT_OPEN | RR_NET_HEALTH_EXT_MISSING;
	m.hosted = 2;
	m.affected_count = 1;
	m.affected[0] = 9;
	rr_server_test_health_period(srv[z], 3600ull * 1000000ull);
	tick_for(200);

	/* With no other member to send a reader to, the leader serves it. */
	static rr_net_node_health_t zm;

	zm.state = RR_NET_HEALTH_STATE_UNHEALTHY;
	zm.reasons = RR_NET_HEALTH_APPLY_STOPPED;
	zm.hosted = 2;
	CHECK(rr_net_node_health_encode(&zm, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[0], RR_GROUP_CLUSTER_ID, node_id_of(z), body, len) ==
	      RR_OK);
	CHECK(ask_subscribe(&a, 110, "bills") == 0 && ask(0, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_SUBSCRIBE_OK);
	zm.state = RR_NET_HEALTH_STATE_OK;
	zm.reasons = 0;
	CHECK(rr_net_node_health_encode(&zm, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[0], RR_GROUP_CLUSTER_ID, node_id_of(z), body, len) ==
	      RR_OK);

	CHECK(rr_net_node_health_encode(&m, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[x], RR_GROUP_CLUSTER_ID, node_id_of(z), body, len) ==
	      RR_OK);
	CHECK(transfer_answer(x, "audit", z) == RR_NET_ERR_NOT_CAUGHT_UP);
	m.reasons = RR_NET_HEALTH_GROUP_NOT_OPEN;
	CHECK(rr_net_node_health_encode(&m, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[x], RR_GROUP_CLUSTER_ID, node_id_of(z), body, len) ==
	      RR_OK);
	CHECK(transfer_answer(x, "audit", z) == 0);

	rr_server_test_health_period(srv[z], 0);

	/* Opened again, the node and the group are ok. */
	rr_server_test_hold_group(srv[x], 0);
	CHECK(wait_not_open(x, closed, 0) == 0);

	for (uint64_t end = now_ms() + rrt_ms(30000);; tick_for(20)) {
		CHECK(now_ms() < end && group_info(0, "billing", &info) == 0);

		if ((info.flags & RR_NET_GROUP_DEGRADED) == 0) {
			break;
		}
	}

	CHECK(member_flags(&info, x) == RR_NET_NODE_VOTING);
	CHECK(group_info(x, "billing", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) == 0);

	int to_x = 0;

	for (uint32_t rid = 120; rid < 126; rid++) {
		CHECK(ask_sample(&a, rid, "bills") == 0 && ask(0, "admin", &a) == 0);
		to_x += redirect_target(&a, rid, &got) == x ? 1 : 0;
	}

	CHECK(to_x > 0);

	/* A report that went stale marks no member: the node is unknown. */
	rr_server_test_hold_group(srv[x], 2);
	rr_server_test_close_group(srv[x], 2);
	CHECK(wait_not_open(x, closed, 1) == 0);
	CHECK(group_info(0, "billing", &info) == 0);
	CHECK(member_flags(&info, x) == (RR_NET_NODE_VOTING | RR_NET_NODE_GROUP_NOT_OPEN));
	rr_server_destroy(srv[x]);
	srv[x] = NULL;
	tick_for(15500);
	CHECK(group_info(0, "billing", &info) == 0 && (info.flags & RR_NET_GROUP_DEGRADED) != 0);
	CHECK(member_flags(&info, x) == RR_NET_NODE_VOTING);
	return 0;
}

/* The node that leads data group 2, or -1 while none or more than one does. */
static int group2_leader(void)
{
	static rr_server_test_group_t t;
	int found = -1;

	for (int i = 0; i < NODES; i++) {
		if (srv[i] != NULL && rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader) {
			if (found >= 0) {
				return -1;
			}

			found = i;
		}
	}

	return found;
}

/* Cut group 2 on its leader until another node leads it. */
static int move_group2(int from, int *to)
{
	static rr_server_test_group_t t;
	uint64_t end = now_ms() + rrt_ms(30000);

	rr_server_test_cut_group(srv[from], 2, true);
	*to = -1;

	while (*to < 0 || *to == from) {
		CHECK(now_ms() < end);
		tick_for(20);
		*to = -1;

		for (int i = 0; i < NODES; i++) {
			if (i != from && rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader) {
				*to = i;
			}
		}
	}

	rr_server_test_cut_group(srv[from], 2, false);

	while (group2_leader() != *to) {
		CHECK(now_ms() < end);
		tick_for(20);
	}

	return 0;
}

/* Until the cluster leader sees this group as the first that the node leads; 0 for none. */
static int wait_leads(int cl, int node, uint32_t want)
{
	uint64_t end = now_ms() + rrt_ms(30000);
	uint32_t group = 0;

	while ((rr_server_member_leads_group(srv[cl], node_id_of(node), &group) ? group : 0) != want) {
		CHECK(now_ms() < end);
		tick_for(20);
	}

	return 0;
}

/* The highest term of the cluster group on a running node: an election raises it. */
static uint64_t cluster_term(void)
{
	uint64_t term = 0;

	for (int i = 0; i < SLOTS; i++) {
		uint64_t t = srv[i] != NULL ? rr_server_term(srv[i], RR_GROUP_CLUSTER_ID) : 0;

		term = t > term ? t : term;
	}

	return term;
}

static const char *remove_status_name(rr_status_t st)
{
	switch (st) {
		case RR_OK:
			return "OK";
		case RR_ERR_DENIED:
			return "DENIED: not the leader";
		case RR_ERR_NOT_FOUND:
			return "NOT_FOUND: not a member";
		case RR_ERR_TIMEOUT:
			return "TIMEOUT: another voting change in progress";
		case RR_ERR_IO:
			return "IO: consensus failed";
		default:
			return "other";
	}
}

#define DROP_PHASES 6

/* Why cluster leader cl did not remove node x: now is the cluster leader at the check. */
static void print_drop_remove(int cl, int now, int x, rr_status_t st, uint64_t term0,
                              const uint64_t *phase_ms)
{
	static const char *const names[DROP_PHASES] = {"transfer",   "move off cl", "leads",
	                                               "move off x", "leads",       "leader check"};
	static rr_server_test_group_t t;
	unsigned long long term = (unsigned long long) cluster_term();

	if (now < 0) {
		fprintf(stderr, "drop: no single ready cluster leader, picked node %d, term %llu -> %llu\n",
		        cl + 1, (unsigned long long) term0, term);
	} else if (now != cl) {
		fprintf(stderr, "drop: cluster leader moved: node %d -> node %d, term %llu -> %llu\n",
		        cl + 1, now + 1, (unsigned long long) term0, term);
	} else {
		fprintf(stderr,
		        "drop: remove of node %d refused by cluster leader node %d: status %d (%s), "
		        "term %llu -> %llu\n",
		        x + 1, cl + 1, (int) st, remove_status_name(st), (unsigned long long) term0, term);
	}

	for (int i = 0; i < SLOTS; i++) {
		if (srv[i] == NULL) {
			continue;
		}

		bool g2 = rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader;

		fprintf(
		    stderr,
		    "  node %d (id %d): cluster leader %d, term %llu, applied %llu; group 2 leader %d\n",
		    i + 1, (int) node_id_of(i), rr_server_is_leader(srv[i], RR_GROUP_CLUSTER_ID),
		    (unsigned long long) rr_server_term(srv[i], RR_GROUP_CLUSTER_ID),
		    (unsigned long long) rr_server_applied_index(srv[i], RR_GROUP_CLUSTER_ID), (int) g2);
	}

	fprintf(stderr, "  ms after the pick, at the end of:");

	for (int p = 0; p < DROP_PHASES; p++) {
		fprintf(stderr, " %s %llu%s", names[p], (unsigned long long) phase_ms[p],
		        p + 1 < DROP_PHASES ? "," : "\n");
	}
}

/*
 * A dropped node never applies its own removal, so it would keep leading a data group: the cluster
 * leader sees the data leader, and it can drop the node once another node leads.
 */
static int test_drop_data_leader(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t bills = 0;
	int leader = -1;
	int x = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &x) == 0);

	int cl = cluster_leader();
	uint64_t term0 = cluster_term();
	uint64_t picked = now_ms();
	uint64_t phase_ms[DROP_PHASES] = {0};

	/* The cluster leader leads the default group, so the other nodes lead group 2 or nothing. */
	CHECK(cl >= 0 && transfer_default(cl) == 0);
	phase_ms[0] = now_ms() - picked;

	if (x == cl) {
		CHECK(move_group2(cl, &x) == 0);
	}

	phase_ms[1] = now_ms() - picked;
	CHECK(wait_leads(cl, x, 2) == 0);
	CHECK(wait_leads(cl, cl, 1) == 0);
	phase_ms[2] = now_ms() - picked;

	int y = -1;

	CHECK(move_group2(x, &y) == 0);
	phase_ms[3] = now_ms() - picked;
	CHECK(wait_leads(cl, x, 0) == 0 && wait_leads(cl, y, y == cl ? 1 : 2) == 0);
	phase_ms[4] = now_ms() - picked;

	int now = cluster_leader();
	rr_status_t st = now == cl ? rr_server_member_remove(srv[cl], node_id_of(x)) : RR_ERR_DENIED;

	phase_ms[5] = now_ms() - picked;

	if (now != cl || st != RR_OK) {
		print_drop_remove(cl, now, x, st, term0, phase_ms);
	}

	CHECK(now == cl && st == RR_OK);

	/* The group's leader follows the removal. The dropped node never hears of it. */
	uint64_t end = now_ms() + rrt_ms(30000);
	int left = 0;

	while (left < NODES - 1) {
		CHECK(now_ms() < end);
		tick_for(20);
		left = 0;

		for (int i = 0; i < NODES; i++) {
			if (i != x && rr_server_test_group(srv[i], 2, &t) == RR_OK &&
			    t.member_count == NODES - 1) {
				left++;
			}
		}
	}

	rr_server_destroy(srv[x]);
	srv[x] = NULL;

	int g2 = -1;

	while ((g2 = group2_leader()) < 0) {
		CHECK(now_ms() < end);
		tick_for(20);
	}

	return commit_in(g2, 2, bills, 1, &index);
}
#endif

/* One ctest per entry: rr_add_case_tests in tests/server/CMakeLists.txt reads the names. */
/* 1 when node i has no folder of group 2 left. */
static int copy_gone(int i)
{
	static const char *const dirs[] = {"txlog/2", "topics/2", "groups/2", "snapshot-in-2"};
	rr_path_kind_t kind;
	char path[96];

	for (size_t k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
		snprintf(path, sizeof(path), ROOT "/n%d/%s", i + 1, dirs[k]);

		if (rr_path_kind(path, &kind) != RR_ERR_NOT_FOUND) {
			return 0;
		}
	}

	return 1;
}

/* Commit one message in group 2 and wait until the founders have applied it. */
static int commit_founders(uint32_t topic_id, uint8_t key, uint64_t *at)
{
	static const uint8_t value[1] = {7};
	uint8_t buf[256];
	rr_txn_msg_t m = {.topic_id = topic_id};
	rr_txn_payload_t p = {1, key, 1000u * key, &m, 1};
	size_t len = 0;
	int g2 = -1;

	for (uint64_t end = now_ms() + rrt_ms(20000); (g2 = group2_leader()) < 0; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_server_test_propose(srv[g2], 2, RR_TXLOG_COMMIT, buf, len, at) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);; sleep_ms(1)) {
		static rr_server_test_group_t t;
		int all = 1;

		CHECK(now_ms() < end && tick_all() == 0);

		for (int i = 0; i < NODES; i++) {
			all = all && rr_server_test_group(srv[i], 2, &t) == RR_OK && t.applied >= *at;
		}

		if (all) {
			return 0;
		}
	}
}

/* Tick until node 4 has applied index in group 2. */
static int wait_joiner_g2(uint64_t index)
{
	static rr_server_test_group_t t;

	for (uint64_t end = now_ms() + rrt_ms(30000);; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);

		if (rr_server_test_group(srv[3], 2, &t) == RR_OK && t.applied >= index) {
			return 0;
		}
	}
}

/* Group 2 lists the founders as voters and node 4 as a learner that has caught up. */
static int unlist_setup(uint32_t *bills, uint64_t *row)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t at = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, bills, &at) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(allow_admin("bills") == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "VVV", row) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(set_group2(*row, "1234", "VVV-", row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(wait_group(1, NODES + 1, &g2) == 0);
	CHECK(commit_in(g2, 2, *bills, 1, &at) == 0);
	return 0;
}

/*
 * Node 4, unlisted by group 2, closes and deletes its copy; the founders go on. Listed again, it
 * copies the group again. A voter in its own Raft view keeps its copy when unlisted.
 */
static int test_group_unlist(void)
{
	static rr_server_test_group_t t;
	static ask_t a;
	uint64_t row = 0;
	uint64_t at = 0;
	uint64_t term = 0;
	uint32_t bills = 0;
	int g2 = -1;

	CHECK(unlist_setup(&bills, &row) == 0);

	/* A cluster change that still lists it: it keeps its copy. */
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	tick_for(500);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && !copy_gone(3));

	watch_start();
	CHECK(set_group2(row, "123", "VVV", &row) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_test_group(srv[3], 2, &t) != RR_ERR_NOT_FOUND || !copy_gone(3); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(atomic_load(&watch_seen[5]) == 1 && atomic_load(&watch_seen[6]) == 0);
	CHECK(commit_founders(bills, 2, &at) == 0);

	/* A request to node 4 goes to the leader of group 2. */
	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(20)) {
		CHECK(now_ms() < end);
		CHECK(ask_begin(&a, 1, "bills") == 0 && ask(3, "admin", &a) == 0);

		if (g2_reported(&g2, &term) == 0 && redirected_to(&a, 1, g2, term)) {
			break;
		}
	}

	/* Listed again, it copies the group, with the message it missed. */
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(wait_joiner_g2(at) == 0);

	/* A row cannot take its vote back yet, so it stays a voter in Raft and keeps its copy. */
	CHECK(set_group2(row, "1234", "VVVV", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_VOTER) == 0);
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(set_group2(row, "123", "VVV", &row) == 0);
	tick_for(2000);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && !copy_gone(3));
	CHECK(atomic_load(&watch_seen[5]) == 1 && atomic_load(&watch_seen[6]) == 1);
	watch_stop();
	return 0;
}

#define G2_META ROOT "/n4/txlog/2/meta.mta"
#define G2_MARKER ROOT "/n4/txlog/2.deleting"

/* Node 4 stops and starts again. */
static int restart_joiner(void)
{
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	return 0;
}

/* 1 when node 4's Raft view of group 2 has it as a voter. */
static int joiner_votes_g2(void)
{
	static rr_server_test_group_t t;

	if (rr_server_test_group(srv[3], 2, &t) != RR_OK) {
		return 0;
	}

	for (size_t i = 0; i < t.member_count; i++) {
		if (t.members[i].id == node_id_of(3)) {
			return t.members[i].voting != 0;
		}
	}

	return 0;
}

static int copy_file(const char *from, const char *to)
{
	static uint8_t buf[64u * 1024u];
	size_t len = 0;
	rr_file_t f;

	CHECK(read_all(from, buf, sizeof(buf), &len) == 0);
	CHECK(rr_file_open(to, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);

	rr_status_t st = rr_file_truncate(&f, 0);

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, buf, len, 0);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	rr_file_close(&f);
	CHECK(st == RR_OK);
	return 0;
}

/* 1 when the saved state of node 4's group 2 has a member list. */
static int g2_members_saved(void)
{
	rr_meta_t m;

	if (rr_meta_load(ROOT "/n4/txlog/2", 2, &m) != RR_OK) {
		return 0;
	}

	size_t count = m.member_count;

	rr_meta_free(&m);
	return count > 0;
}

static int marker_gone(void)
{
	rr_path_kind_t kind;

	return rr_path_kind(G2_MARKER, &kind) == RR_ERR_NOT_FOUND;
}

/*
 * A copy that its row does not list is opened at start, so the tick decides with the Raft view that
 * its log replays, not with a saved one that a crash left behind. A marked delete is finished. A
 * held group stands in for a node that stopped after it applied the row and before its tick.
 */
static int test_group_unlist_start(void)
{
	static rr_server_test_group_t t;
	uint64_t row = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	rr_file_t f;

	CHECK(unlist_setup(&bills, &row) == 0);
	watch_start();
	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(row, "123", "VVV", &row) == 0);
	tick_for(500);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && !copy_gone(3));
	CHECK(restart_joiner() == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !copy_gone(3); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(marker_gone() && atomic_load(&watch_seen[5]) == 1);

	/* Listed again, its saved view says learner. Made a voter, it stops with the old file back. */
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(wait_joiner_g2(0) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !g2_members_saved(); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(copy_file(G2_META, ROOT "/learner.mta") == 0);
	CHECK(set_group2(row, "1234", "VVVV", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_VOTER) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !joiner_votes_g2(); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	rr_server_test_hold_group(srv[3], 2);
	CHECK(set_group2(row, "123", "VVV", &row) == 0);
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(copy_file(ROOT "/learner.mta", G2_META) == 0);
	CHECK(rr_file_unlink(ROOT "/learner.mta") == RR_OK);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	tick_for(2000);

	/* Its applied view still says learner: only its own log has the promotion. */
	CHECK(!copy_gone(3) && rr_server_test_group(srv[3], 2, &t) == RR_OK && !joiner_votes_g2());
	CHECK(atomic_load(&watch_seen[6]) == 1 && atomic_load(&watch_seen[5]) == 1);

	/* With the marker, the start finishes the delete and opens nothing of it. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_file_open(G2_MARKER, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(copy_gone(3) && marker_gone() && atomic_load(&watch_seen[7]) == 1);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_ERR_NOT_FOUND);
	watch_stop();
	CHECK(commit_founders(bills, 3, &at) == 0);
	return 0;
}

/* 1 when node i's Raft view of group 2 has count members, node 4 among them as state says. */
static int g2_view(int i, size_t count, int state)
{
	static rr_server_test_group_t t;
	int now = JOINER_OUT;

	if (rr_server_test_group(srv[i], 2, &t) != RR_OK || t.member_count != count) {
		return 0;
	}

	for (size_t j = 0; j < t.member_count; j++) {
		if (t.members[j].id == node_id_of(3)) {
			now = t.members[j].voting ? JOINER_VOTER : JOINER_LEARNER;
		}
	}

	return now == state;
}

/* Node 3 stops, loses its copy of group 2 and starts: it opens the group with no saved state. */
static int reopen_g2_fresh(void)
{
	static rr_server_test_group_t t;
	rr_file_t f;

	rr_server_destroy(srv[2]);
	srv[2] = NULL;
	CHECK(rr_file_open(ROOT "/n3/txlog/2.deleting", RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_server_create(&cfgs[2], &srv[2]) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_test_group(srv[2], 2, &t) != RR_OK || t.member_count == 0; sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	tick_for(1000);
	return 0;
}

/*
 * A node that opens a group with no saved state takes the group's nodes and votes from the row:
 * not node 4 while it is in the cluster only, and node 4 without a vote once the row lists it so.
 */
static int test_group_fresh_members(void)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t row = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &at) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "VVV", &row) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(transfer_group(2, "billing", 0) == 0 &&
	      transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, 0) == 0);
	CHECK(reopen_g2_fresh() == 0);
	CHECK(g2_view(0, 3, JOINER_OUT) && g2_view(2, 3, JOINER_OUT));

	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(transfer_group(2, "billing", 0) == 0 &&
	      transfer_group(RR_GROUP_CLUSTER_ID, RR_GROUP_CLUSTER_NAME, 0) == 0);
	CHECK(reopen_g2_fresh() == 0);
	CHECK(g2_view(0, 4, JOINER_LEARNER) && g2_view(2, 4, JOINER_LEARNER));
	return 0;
}

static int plant(const char *path)
{
	rr_file_t f;

	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	rr_file_close(&f);
	return 0;
}

#define G2_HELD ROOT "/n4/txlog/2.held"

/*
 * A node that saved a member list of a group has its held mark, also after it lost the folders.
 * The mark goes with a copy that is deleted, and a start finishes a removal that was cut short.
 */
static int test_group_held_mark(void)
{
	static rr_server_test_group_t t;
	uint64_t row = 0;
	uint64_t index = 0;
	uint32_t bills = 0;
	rr_meta_t m;

	CHECK(unlist_setup(&bills, &row) == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(held(i, 1) && held(i, 2));
	}

	/* Node 4 opened the group with no saved state: its first checkpoint with members marks it. */
	for (uint64_t end = now_ms() + rrt_ms(20000); !held(3, 2); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	CHECK(rr_meta_load(ROOT "/n4/txlog/2", 2, &m) == RR_OK);

	size_t saved = m.member_count;

	rr_meta_free(&m);
	CHECK(saved > 0);

	/* A copy with no mark gets it at the start, before any checkpoint. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_file_unlink(G2_HELD) == RR_OK);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(held(3, 2));

	/* The mark outlives the folders, and the group is then not opened. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	rm_tree(ROOT "/n4/txlog/2");
	rm_tree(ROOT "/n4/topics/2");
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(refused(3));

	/* A group with no saved state and no mark is a new copy: the start does not mark it. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_file_unlink(G2_HELD) == RR_OK);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(!held(3, 2));

	/* A saved state with no member list is as lost as none. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_meta_load(ROOT "/n4/txlog/2", 2, &m) == RR_OK);
	m.member_count = 0;

	rr_status_t st = rr_meta_save(ROOT "/n4/txlog/2", &m);

	rr_meta_free(&m);
	CHECK(st == RR_OK && plant(G2_HELD) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_ERR_NOT_FOUND && held(3, 2));
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_file_unlink(G2_HELD) == RR_OK);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && !held(3, 2));

	/* A snapshot install that was cut short is wiped with its mark: the group opens as new. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(plant(G2_HELD) == 0 && rr_file_unlink(G2_META) == RR_OK && plant_marker(2) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(rr_server_test_group(srv[3], 2, &t) == RR_OK && t.applied == 0 && !held(3, 2));

	/* Unlisted, node 4 deletes its copy and the mark. */
	CHECK(set_group2(row, "123", "VVV", &row) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !copy_gone(3) || held(3, 2); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	/* A mark that cannot be removed keeps the delete marker, so the next start tries again. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(plant(G2_MARKER) == 0 && rr_dir_create(G2_HELD) == RR_OK);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(!marker_gone() && held(3, 2));

	/* A delete that stopped after the folders and before the mark is finished at the start. */
	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(rr_dir_remove(G2_HELD) == RR_OK && plant(G2_HELD) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(marker_gone() && !held(3, 2));

	/* Listed again, it is a new copy, marked once it has saved its members. */
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !held(3, 2); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	/* A deleted group leaves no mark, and a start removes one that a cut-short delete left. */
	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_drop(srv[cl], "bills", &index) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     held(0, 2) || held(1, 2) || held(2, 2) || held(3, 2); sleep_ms(1)) {
		CHECK(now_ms() < end && tick_all() == 0);
	}

	rr_server_destroy(srv[3]);
	srv[3] = NULL;
	CHECK(plant(G2_HELD) == 0);
	CHECK(rr_server_create(&cfgs[3], &srv[3]) == RR_OK);
	CHECK(!held(3, 2));

	for (int i = 0; i < SLOTS; i++) {
		CHECK(held(i, 1));
	}

	return 0;
}

/* Wait until every running node has applied group 2 up to index. */
static int wait_group_applied(uint64_t index)
{
	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(5)) {
		static rr_server_test_group_t t;
		int all = 1;

		CHECK(now_ms() < end);

		for (int i = 0; i < SLOTS; i++) {
			all = all && (srv[i] == NULL ||
			              (rr_server_test_group(srv[i], 2, &t) == RR_OK && t.applied >= index));
		}

		if (all) {
			return 0;
		}
	}
}

/* The test extension's count of group 2 events of one kind (0 roll to 4 commit) and role. */
static int role_n(const rr_dl_t *dl, int kind, int role)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_role_count", &fn) != RR_OK) {
		return -1000;
	}

	return ((count_fn) fn)(kind * 4 + role);
}

/*
 * An event of group 2 carries this node's role in group 2, not in the default group: node 4 leads
 * the default group and is a learner of group 2, so each entry of group 2 is seen once by its
 * leader, twice by its followers and once by the learner.
 */
static int test_ext_role(void)
{
	static rr_server_test_group_t t;
	static ask_t a;
	rr_server_topic_spec_t spec = {.name = "bills",
	                               .partition_count = 1,
	                               .group = "billing",
	                               .create_group = true,
	                               .segment_bytes = 256};
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t xs = {.path = EXT_LEADER};
	rr_dl_t dl;
	rr_dl_fn_t pick = NULL;
	uint64_t at = 0;
	uint64_t row = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;

	CHECK(rr_ext_load(&xs, 1, NULL, &ext) == RR_OK);
	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(rr_dl_sym(&dl, "rr_test_ext_role_group", &pick) == RR_OK);
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &bills, &at) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(allow_admin("bills") == 0 && wait_allowed("bills") == 0);
	CHECK(rr_server_test_group(srv[0], 2, &t) == RR_OK);
	CHECK(set_group2(t.row_changed, "123", "VVV", &row) == 0);
	CHECK(wait_leader(&leader) == 0 && make_joiner() == 0 && join_and_promote(leader) == 0);
	CHECK(set_group2(row, "1234", "VVV-", &row) == 0);
	CHECK(wait_group2_members(NODES + 1, JOINER_LEARNER) == 0);
	CHECK(transfer_default(3) == 0);
	CHECK(wait_group(1, NODES + 1, &g2) == 0 && g2 != 3);
	CHECK(((count_fn) pick)(2) == 0);

	for (uint8_t k = 0; k < 12; k++) {
		CHECK(commit_in(g2, 2, bills, (uint8_t) (10u + k), &at) == 0);
	}

	/* Last: commit_in stamps a test commit time that must not be older than the last one. */
	CHECK(ask_publish(&a, 1, "bills", 99) == 0 && ask(g2, "admin", &a) == 0);
	CHECK(a.reply_type == RR_NET_FRAME_PUBLISH_OK);
	CHECK(rr_server_test_group(srv[g2], 2, &t) == RR_OK);
	CHECK(wait_group_applied(t.applied) == 0);

	/* Rolls (kind 0): leader, followers and learner, never no role. */
	int lead = role_n(&dl, 0, 1);

	CHECK(lead >= 1 && role_n(&dl, 0, 0) == 0);
	CHECK(role_n(&dl, 0, 2) == 2 * lead && role_n(&dl, 0, 3) == lead);

	/* Every flush has a role; each kind of member flushed. */
	CHECK(role_n(&dl, 2, 0) == 0 && role_n(&dl, 2, 1) >= 1);
	CHECK(role_n(&dl, 2, 2) >= 1 && role_n(&dl, 2, 3) >= 1);

	/* A publish and its commit are taken by the leader of group 2 only. */
	for (int kind = 3; kind < 5; kind++) {
		CHECK(role_n(&dl, kind, 1) >= 1 && role_n(&dl, kind, 0) == 0);
		CHECK(role_n(&dl, kind, 2) == 0 && role_n(&dl, kind, 3) == 0);
	}

	CHECK(((count_fn) pick)(-1) == 0);
	rr_ext_unload(ext);
	rr_dl_close(&dl);
	return 0;
}

/* The topic id of the newest file of partition 0 of a topic folder on node i, 0 for none. */
static uint32_t folder_topic_id(int i, const char *name)
{
	char path[128];
	uint32_t id = 0;

	snprintf(path, sizeof(path), ROOT "/n%d/topics/1/%s/00000/00000000000000000000.prt", i + 1,
	         name);
	return rr_segment_peek_topic_id(path, &id) == RR_OK ? id : 0;
}

/*
 * A follower whose writers are held applies a drop without them: its folder stays until they pass
 * the drop. A topic made again under the name meanwhile waits on that follower until the drop
 * ends, so every node ends with the new topic's files only and no tombstone.
 */
static int topic_drop_follower_held(void)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 2, .segment_bytes = 256};
	uint32_t id = 0;
	uint64_t last = 0;
	uint64_t drop = 0;
	int leader = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&spec, &id, &last) == 0 && id == 1);
	CHECK(wait_applied(last, 15000) == 0);

	for (uint8_t k = 0; k < 8; k++) {
		CHECK(commit_msg(leader, id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);

	int f = (leader + 1) % NODES;

	rr_server_test_writer_hold(srv[f], true);
	CHECK(commit_msg(leader, id, 50, 500, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);

	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_drop(srv[cl], "orders", &drop) == RR_OK);
	CHECK(wait_topic(id, &drop) == 0);
	tick_for(500);
	CHECK(!folder_gone(f, "orders") && folder_gone(f, ".dropped-1"));

	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_topic_create(srv[cl], &spec, &id, &last) == RR_OK && id == 2);
	tick_for(500);
	CHECK(!rr_server_topic_settled(srv[f], last, id) && folder_gone(f, ".dropped-1"));
	rr_server_test_writer_hold(srv[f], false);
	CHECK(wait_topic(id, &last) == 0);
	CHECK(all_have_topic("orders", 2) == 0);
	CHECK(commit_msg(leader, id, 60, 600, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	tick_for(500);

	for (int i = 0; i < NODES; i++) {
		uint64_t records = 0;

		CHECK(folder_topic_id(i, "orders") == 2 && folder_gone(i, ".dropped-1"));
		CHECK(topic_records(i, "orders", &records) == 0 && records == 1);
	}

	return 0;
}

/* Step until every running node but f settled the topic change at index, f excluded. */
static int settle_except(int f, uint64_t index, uint32_t id)
{
	uint64_t end = now_ms() + rrt_ms(20000);
	int all = 0;

	while (!all) {
		CHECK(now_ms() < end && step() == 0);
		all = 1;

		for (int i = 0; i < NODES; i++) {
			if (i != f && srv[i] != NULL && !rr_server_topic_settled(srv[i], index, id)) {
				all = 0;
			}
		}
	}

	return 0;
}

/* Step until node f settled the topic change at index. */
static int settle_on(int f, uint64_t index, uint32_t id)
{
	for (uint64_t end = now_ms() + rrt_ms(30000); !rr_server_topic_settled(srv[f], index, id);) {
		CHECK(now_ms() < end && step() == 0);
	}

	return 0;
}

/*
 * The default group has "orders" and "keep" with messages. Node *f, a follower, stops the drop of
 * "orders" at halt; then "orders" is made again: the other nodes attach it, *f holds the attach.
 */
static int recreate_setup(uint32_t halt, int *f, uint32_t *id, uint64_t *create, int *l)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	rr_server_topic_spec_t keep = {.name = "keep", .partition_count = 1};
	uint64_t last = 0;
	uint64_t drop = 0;
	uint32_t kid = 0;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(l) == 0);
	CHECK(new_topic(&spec, id, &last) == 0 && new_topic(&keep, &kid, &last) == 0);

	for (uint8_t k = 0; k < 4; k++) {
		CHECK(commit_msg(*l, *id, k, 100u + k, &last) == 0);
	}

	CHECK(wait_applied(last, 15000) == 0);
	*f = (*l + 1) % NODES;
	rr_server_test_drop_halt(srv[*f], halt);

	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_drop(srv[cl], "orders", &drop) == RR_OK);
	CHECK(wait_topic(*id, &drop) == 0);
	tick_for(500);
	CHECK(!folder_gone(*f, ".dropped-1"));
	watch_start();
	cl = cluster_leader();
	CHECK(cl >= 0 && rr_server_topic_create(srv[cl], &spec, id, create) == RR_OK);
	CHECK(settle_except(*f, *create, *id) == 0);

	/* Only *f logs the hold, and it may reach the attach after the others settled it. */
	for (uint64_t end = guard_ms() + rrt_ms(20000); !seen(W_HOLD_START, 1);) {
		CHECK(guard_ms() < end && step() == 0);
	}

	CHECK(!rr_server_topic_settled(srv[*f], *create, *id));
	return 0;
}

/*
 * A follower holds the attach of a topic made again while the drop of its namesake is not done
 * there: it syncs the entries after it and applies none, takes no lead once held for 1 s, and
 * catches up once the tombstone goes. Its checkpoint is past the drop and nothing is new, so only
 * the release deletes the tombstone.
 */
static int test_recreate_held_on_a_follower(void)
{
	static rr_server_test_group_t t;
	static ask_t a;
	rr_net_leader_transfer_t m = {.request_id = 91};
	uint32_t id = 0;
	uint32_t kid = 0;
	uint64_t create = 0;
	uint64_t last = 0;
	int l = -1;
	int f = -1;

	hold_clock();
	CHECK(recreate_setup(3, &f, &id, &create, &l) == 0);
	CHECK(rr_server_topic_find(srv[l], "keep", &kid) == RR_OK);

	for (uint8_t k = 0; k < 4; k++) {
		CHECK(commit_except(l, 1, kid, (uint8_t) (20u + k), f, &last) == 0);
	}

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_test_group(srv[f], 1, &t) != RR_OK || t.synced < last;) {
		CHECK(now_ms() < end && step() == 0);
	}

	CHECK(t.applied < last && !rr_server_topic_settled(srv[f], create, id));
	tick_for(1500);

	/* Held for more than 1 s: a transfer to it ends in no election. */
	m.port = ports[f];
	snprintf(m.host, sizeof(m.host), "127.0.0.1");
	snprintf(m.group, sizeof(m.group), "default");
	a.type = RR_NET_FRAME_LEADER_TRANSFER;
	CHECK(rr_net_leader_transfer_encode(&m, a.body, &a.len) == RR_OK);
	CHECK(ask(l, "admin", &a) == 0);

	/* A leader that holds hands the group off again within 1 s: watch every step. */
	for (int n = 0; n < 3000; n++) {
		CHECK(step() == 0 && !rr_server_is_leader(srv[f], RR_GROUP_DEFAULT_ID));
	}

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_checkpoint_index(srv[f], 1) != rr_server_applied_index(srv[f], 1);) {
		CHECK(now_ms() < end && step() == 0);
	}

	CHECK(!folder_gone(f, ".dropped-1"));
	rr_server_test_drop_halt(srv[f], 0);
	CHECK(settle_on(f, create, id) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     rr_server_applied_index(srv[f], RR_GROUP_DEFAULT_ID) < last;) {
		CHECK(now_ms() < end && step() == 0);
	}

	CHECK(folder_gone(f, ".dropped-1"));
	watch_stop();
	CHECK(seen(W_HOLD_ERROR, 1) && seen(W_HOLD_END, 1));
	CHECK(atomic_load(&watch_seen[W_HOLD_STALE]) == 0);
	return 0;
}

/*
 * A follower that crashes while it holds the attach replays the drop and the attach, holds again,
 * and ends with the same topic as the others.
 */
static int test_recreate_held_over_a_restart(void)
{
	uint32_t id = 0;
	uint64_t create = 0;
	uint64_t last = 0;
	int l = -1;
	int f = -1;

	hold_clock();
	CHECK(recreate_setup(2, &f, &id, &create, &l) == 0);
	tick_for(200);

	int starts = atomic_load(&watch_seen[W_HOLD_START]);

	/* A clean stop saves past the drop, and the start then sweeps the tombstone. */
	rr_server_test_crash_close(srv[f]);
	srv[f] = NULL;
	CHECK(rr_server_create(&cfgs[f], &srv[f]) == RR_OK);
	rr_server_test_drop_halt(srv[f], 2);

	for (uint64_t end = now_ms() + rrt_ms(20000); !seen(W_HOLD_START, (uint64_t) starts + 1u);) {
		CHECK(now_ms() < end && step() == 0);
	}

	tick_for(1000);
	CHECK(!rr_server_topic_settled(srv[f], create, id) && !folder_gone(f, ".dropped-1"));
	rr_server_test_drop_halt(srv[f], 0);
	CHECK(settle_on(f, create, id) == 0);
	CHECK(wait_leader(&l) == 0 && commit_msg(l, id, 9, 900, &last) == 0);
	CHECK(wait_applied(last, 15000) == 0);
	tick_for(500);
	watch_stop();
	CHECK(folder_gone(f, ".dropped-1") && folder_topic_id(f, "orders") == id);
	CHECK(all_have_topic("orders", id) == 0);
	return 0;
}

/*
 * The lead moves to a node that holds the attach: after 1 s it hands the group on, logs an ERROR
 * each second while it holds, and clears with an INFO once the tombstone goes.
 */
static int test_recreate_hold_hands_off(void)
{
	uint32_t id = 0;
	uint64_t create = 0;
	uint64_t at = 0;
	int l = -1;
	int f = -1;
	int nl = -1;

	hold_clock();
	CHECK(recreate_setup(3, &f, &id, &create, &l) == 0);

	/* Each step moves a held clock by 1 ms. */
	uint64_t from = clock_held ? steps : now_ms();

	CHECK(transfer_default(f) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     leader_count(&nl) != 1 || nl == f || !seen(33, 1);) {
		CHECK(now_ms() < end && step() == 0);
	}

	CHECK(rr_server_topic_settled(srv[nl], create, id));
	tick_for(2500);
	CHECK(!rr_server_topic_settled(srv[f], create, id));
	rr_server_test_drop_halt(srv[f], 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !seen(W_HOLD_END, 1);) {
		CHECK(now_ms() < end && step() == 0);
	}

	uint64_t held_s = ((clock_held ? steps : now_ms()) - from) / 1000u;
	int errors = atomic_load(&watch_seen[W_HOLD_ERROR]);

	CHECK(settle_on(f, create, id) == 0);
	CHECK(wait_leader(&nl) == 0 && commit_msg(nl, id, 9, 900, &at) == 0);
	CHECK(wait_applied(at, 15000) == 0);
	watch_stop();
	CHECK(errors >= 2 && (uint64_t) errors + 1u >= held_s && (uint64_t) errors <= held_s + 1u);
	CHECK(atomic_load(&watch_seen[W_HOLD_STALE]) == 0);
	return 0;
}

/*
 * A data group fails with RR_ERR_CORRUPT on one node while its writers are held: it waits there
 * for its checkpoint. A delete of the group through the cluster group closes it first and removes
 * its files; the node goes on serving.
 */
static int failed_close_then_group_delete(void)
{
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	rr_server_topic_spec_t plain = {.name = "plain", .partition_count = 1};
	uint64_t index = 0;
	uint64_t at = 0;
	uint32_t bills = 0;
	uint32_t plain_id = 0;
	int leader = -1;
	int g2 = -1;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);
	CHECK(new_topic(&plain, &plain_id, &index) == 0);
	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);

	int x = (g2 + 1) % NODES;

	watch_start();
	rr_server_test_writer_hold(srv[x], true);
	CHECK(commit_group(g2, bills, 2) == 0);
	rr_server_test_fail_group_status(srv[x], 2, RR_ERR_CORRUPT);
	tick_for(1500);
	CHECK(seen(W_CLOSE_WAIT, 1) && atomic_load(&watch_seen[W_CLOSED_2]) == 0 && group_files(x));

	int cl = cluster_leader();

	CHECK(cl >= 0 && rr_server_topic_drop(srv[cl], "bills", &index) == RR_OK);

	for (uint64_t end = now_ms() + rrt_ms(20000);
	     group_files(0) || group_files(1) || group_files(2);) {
		CHECK(now_ms() < end && step() == 0);
	}

	/* Every node closed its copy, x while its writers are still held. */
	CHECK(atomic_load(&watch_seen[W_CLOSED_2]) == NODES);
	rr_server_test_writer_hold(srv[x], false);
	tick_for(500);
	CHECK(wait_leader(&leader) == 0 && commit_in(leader, 1, plain_id, 3, &at) == 0);
	watch_stop();
	return 0;
}

/* A case again with writer threads: each partition's runs go to its writer. */
static int with_writers(uint32_t n, int (*fn)(void))
{
	writer_threads = n;

	int st = fn();

	writer_threads = 0;
	return st;
}

static int test_failed_close_then_group_delete(void)
{
	return with_writers(2, failed_close_then_group_delete);
}

/* Propose n one-message entries in group 2 with no tick between them: one tick decides them all. */
static int propose_burst(int leader, uint32_t topic_id, uint8_t first_key, uint8_t n, uint64_t *at)
{
	static const uint8_t value[1] = {7};

	for (uint8_t i = 0; i < n; i++) {
		uint8_t key = (uint8_t) (first_key + i);
		uint8_t buf[256];
		rr_txn_msg_t m = {.topic_id = topic_id};
		rr_txn_payload_t p = {1, key, 1000u * key, &m, 1};
		size_t len = 0;

		memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
		m.rec.value = value;
		m.rec.value_len = 1;
		CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
		CHECK(rr_server_test_propose(srv[leader], 2, RR_TXLOG_COMMIT, buf, len, at) == RR_OK);
	}

	return 0;
}

/* The running node that leads group 2, once one does. */
static int wait_group2_leader(int *leader)
{
	for (uint64_t end = now_ms() + rrt_ms(20000);; tick_for(5)) {
		static rr_server_test_group_t t;

		CHECK(now_ms() < end);

		for (int i = 0; i < SLOTS; i++) {
			if (srv[i] != NULL && rr_server_test_group(srv[i], 2, &t) == RR_OK && t.leader) {
				*leader = i;
				return 0;
			}
		}
	}
}

/*
 * Group 2 has stores with a ring of 4 entries, and bursts of 40 are decided: every node stores
 * most of them from its log. The leader stops in the middle of a burst, another node leads and the
 * old one comes back: every node ends with the same entries written and the same partition file.
 */
static int cold_leader_change(void)
{
	static uint8_t files[NODES][64u * 1024u];
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint64_t last = 0;
	uint32_t bills = 0;
	int leader = -1;
	int g2 = -1;
	bool written = false;

	hold_clock();
	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&leader) == 0);

	for (int i = 0; i < NODES; i++) {
		rr_server_test_store_ring(srv[i], 4);
	}

	CHECK(new_topic(&spec, &bills, &index) == 0);
	CHECK(wait_group(1, NODES, &g2) == 0);
	CHECK(commit_group(g2, bills, 1) == 0);
	watch_start();
	CHECK(propose_burst(g2, bills, 2, 40, &last) == 0);
	CHECK(wait_group_applied(last) == 0);
	CHECK(atomic_load(&watch_seen[W_COLD_BEHIND]) == NODES);

	/* The leader goes with a burst proposed and not yet decided by all. */
	int old = g2;

	CHECK(propose_burst(g2, bills, 42, 40, &last) == 0);
	tick_for(2);
	rr_server_destroy(srv[old]);
	srv[old] = NULL;
	CHECK(wait_group2_leader(&g2) == 0 && g2 != old);
	CHECK(propose_burst(g2, bills, 82, 40, &last) == 0);
	CHECK(wait_group_applied(last) == 0);
	CHECK(rr_server_create(&cfgs[old], &srv[old]) == RR_OK);
	rr_server_test_store_ring(srv[old], 4);
	CHECK(propose_burst(g2, bills, 122, 40, &last) == 0);
	CHECK(wait_group_applied(last) == 0);

	for (uint64_t end = now_ms() + rrt_ms(20000); !written; tick_for(5)) {
		CHECK(now_ms() < end);
		written = true;

		for (int i = 0; i < NODES; i++) {
			written = written && rr_server_written_index(srv[i], 2) >= last;
		}
	}

	watch_stop();
	CHECK(atomic_load(&watch_seen[W_FINAL_FAILED]) == 0);

	size_t lens[NODES] = {0};

	for (int i = 0; i < NODES; i++) {
		char path[RR_PATH_MAX];

		snprintf(path, sizeof(path), ROOT "/n%d/topics/2/bills/00000/%020d.prt", i + 1, 0);
		CHECK(read_all(path, files[i], sizeof(files[i]), &lens[i]) == 0);
		CHECK(lens[i] > 0 && lens[i] == lens[0] && memcmp(files[i], files[0], lens[0]) == 0);
	}

	return 0;
}

static int test_cold_leader_change(void)
{
	return with_writers(2, cold_leader_change);
}

/*
 * Propose one entry of a transaction in the default group through its leader, stamped by a clock
 * that is ahead_us ahead. An ABORT decides the entry prepared; the other kinds carry one message.
 */
static int propose_ahead(int leader, uint8_t kind, uint32_t topic_id, uint8_t key,
                         uint64_t prepared, uint64_t ahead_us, uint64_t *at)
{
	static const uint8_t value[1] = {7};
	static const uint8_t owner[RR_PRINCIPAL_HASH_BYTES] = {1};
	uint8_t plain[256];
	uint8_t buf[sizeof(plain) + RR_PRINCIPAL_HASH_BYTES];
	rr_txn_msg_t m = {.topic_id = topic_id};
	rr_txn_payload_t p = {.producer_id = 1, .txn_seq = key, .msgs = &m, .msg_count = 1};
	size_t len = 0;

	memset(m.rec.idem_key, key, RR_IDEM_KEY_BYTES);
	m.rec.value = value;
	m.rec.value_len = 1;
	CHECK(rr_clock_realtime_us(&p.commit_ts_us) == RR_OK);
	p.commit_ts_us += ahead_us;
	CHECK(rr_txn_payload_encode(&p, plain, sizeof(plain), &len) == RR_OK);

	if (kind == RR_TXLOG_PREPARE) {
		size_t head = rr_txn_prepare_head_encode(buf, 1, 1, key, p.commit_ts_us, owner);

		len -= RR_TXN_PAYLOAD_FIXED_BYTES;
		memcpy(buf + head, plain + RR_TXN_PAYLOAD_FIXED_BYTES, len);
		len += head;
	} else if (kind == RR_TXLOG_ABORT) {
		rr_txn_decision_encode(buf, 1, key, p.commit_ts_us, prepared);
		len = RR_TXN_DECISION_BYTES;
	} else {
		memcpy(buf, plain, len);
	}

	CHECK(rr_server_test_propose(srv[leader], RR_GROUP_DEFAULT_ID, kind, buf, len, at) == RR_OK);
	return 0;
}

/* The founders that have the default group's entries up to index in their segment files. */
static int founders_written(uint64_t index, long ms)
{
	int n = 0;

	for (uint64_t end = now_ms() + rrt_ms((uint64_t) ms); n < NODES && now_ms() < end;) {
		tick_for(5);
		n = 0;

		for (int i = 0; i < NODES; i++) {
			n += rr_server_written_index(srv[i], RR_GROUP_DEFAULT_ID) >= index;
		}
	}

	return n;
}

/*
 * The clock of one leader is 60 s ahead. The next leader has the right time, and its commit to the
 * same partition is still written on every node.
 */
static int test_commit_time_new_leader(void)
{
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	uint64_t at = 0;
	uint32_t id = 0;
	int a = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&a) == 0);
	CHECK(new_topic(&spec, &id, &at) == 0);
	CHECK(allow_admin("orders") == 0);

	int b = (a + 1) % NODES;

	/* With clocks that agree, the lead moves to b and back and each commit is written. */
	CHECK(propose_ahead(a, RR_TXLOG_COMMIT, id, 1, 0, 0, &at) == 0 &&
	      founders_written(at, 15000) == NODES);
	CHECK(transfer_default(b) == 0);
	CHECK(commit_msg(b, id, 2, 2, &at) == 0 && founders_written(at, 15000) == NODES);
	CHECK(transfer_default(a) == 0);

	CHECK(propose_ahead(a, RR_TXLOG_COMMIT, id, 3, 0, 60000000u, &at) == 0);
	CHECK(founders_written(at, 15000) == NODES);
	CHECK(transfer_default(b) == 0);
	CHECK(commit_msg(b, id, 4, 4, &at) == 0);

	int written = founders_written(at, 10000);

	if (written != NODES) {
		fprintf(stderr, "the commit of the new leader (index %llu) is written on %d of %d nodes\n",
		        (unsigned long long) at, written, NODES);
	}

	CHECK(written == NODES);

	/* The log writer can take an entry twice: its older time does not pull the next back. */
	CHECK(propose_ahead(b, RR_TXLOG_PREPARE, id, 5, 0, 0, &at) == 0);
	CHECK(commit_msg(b, id, 6, 6, &at) == 0 && founders_written(at, 10000) == NODES);
	return 0;
}

/* The times of the transaction entries first..last in the closed log of node i only go up. */
static int log_times_rise(int i, uint64_t first, uint64_t last)
{
	static uint8_t buf[65536];
	char dir[64];
	rr_txlog_reader_t *r = NULL;
	uint64_t before = 0;
	int seen_kinds = 0;

	snprintf(dir, sizeof(dir), ROOT "/n%d/txlog/1", i + 1);
	CHECK(rr_txlog_reader_open(dir, RR_GROUP_DEFAULT_ID, NULL, &r) == RR_OK);

	for (uint64_t at = first; at <= last; at++) {
		rr_txlog_entry_t e;
		rr_txn_reader_t t;
		size_t used = 0;

		CHECK(rr_txlog_reader_read(r, at, buf, sizeof(buf), &used, &e) == RR_OK);

		if (e.kind != RR_TXLOG_PREPARE && e.kind != RR_TXLOG_COMMIT && e.kind != RR_TXLOG_ABORT) {
			continue;
		}

		CHECK(rr_txn_reader_open(e.payload, e.payload_len, &t) == RR_OK);

		if (t.commit_ts_us <= before) {
			fprintf(stderr, "node %d: the time of entry %llu (kind %d) is %llu us below the last\n",
			        i + 1, (unsigned long long) at, (int) e.kind,
			        (unsigned long long) (before - t.commit_ts_us));
		}

		CHECK(t.commit_ts_us > before);
		before = t.commit_ts_us;
		seen_kinds |= 1 << e.kind;
	}

	rr_txlog_reader_close(r);
	CHECK(seen_kinds == (1 << RR_TXLOG_PREPARE | 1 << RR_TXLOG_COMMIT | 1 << RR_TXLOG_ABORT));
	return 0;
}

/* Every founder stops without a checkpoint and starts again: it loads its log after the last one.
 */
static int crash_restart_all(uint64_t index)
{
	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_checkpoint_index(srv[i], RR_GROUP_DEFAULT_ID) < index);
		rr_server_test_crash_close(srv[i]);
		srv[i] = NULL;
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	return 0;
}

/*
 * Each kind of entry with a time, stamped by a clock that is ahead, is the last one in the log when
 * the lead moves or every node restarts. The next commit still gets a later time.
 */
static int commit_time_kinds(bool restart)
{
	static const uint8_t kinds[] = {RR_TXLOG_PREPARE, RR_TXLOG_ABORT, RR_TXLOG_COMMIT};
	rr_server_topic_spec_t spec = {.name = "orders", .partition_count = 1};
	uint64_t at = 0;
	uint64_t first = 0;
	uint32_t id = 0;
	int a = -1;

	CHECK(new_ports() == 0 && start_all() == 0 && wait_leader(&a) == 0);
	CHECK(new_topic(&spec, &id, &at) == 0);
	CHECK(allow_admin("orders") == 0);

	for (size_t k = 0; k < sizeof(kinds); k++) {
		uint64_t ahead_us = (k + 1u) * 60000000ull;

		CHECK(propose_ahead(a, kinds[k], id, (uint8_t) (k + 1u), first, ahead_us, &at) == 0);
		first = k == 0 ? at : first;
		CHECK(wait_applied(at, 15000) == 0);

		if (restart) {
			CHECK(crash_restart_all(at) == 0 && wait_leader(&a) == 0);
		} else {
			a = (a + 1) % NODES;
			CHECK(transfer_default(a) == 0);
		}

		CHECK(commit_msg(a, id, (uint8_t) (k + 11u), k + 11u, &at) == 0);
		CHECK(founders_written(at, 15000) == NODES);
	}

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
		CHECK(log_times_rise(i, first, at) == 0);
	}

	return 0;
}

static int test_commit_time_new_leader_kinds(void)
{
	return commit_time_kinds(false);
}

static int test_commit_time_restart_kinds(void)
{
	checkpoint_ms = 3600000;

	int rc = commit_time_kinds(true);

	checkpoint_ms = 0;
	return rc;
}

static int test_cluster_writers_3(void)
{
	return with_writers(3, test_cluster);
}

static int test_checkpoint_spread_writers_3(void)
{
	return with_writers(3, test_checkpoint_spread);
}

static int test_retention_writers_1(void)
{
	return with_writers(1, test_retention);
}

static int test_retention_follower_held(void)
{
	return with_writers(2, retention_follower_held);
}

static int test_retention_leader_held(void)
{
	return with_writers(2, retention_leader_held);
}

static int test_topic_drop_writers_3(void)
{
	return with_writers(3, test_topic_drop);
}

static int test_topic_drop_follower_held(void)
{
	return with_writers(2, topic_drop_follower_held);
}

static int test_data_segment_stall_leader(void)
{
	return with_writers(2, segment_stall_leader);
}

static int test_data_segment_stall_vote(void)
{
	return with_writers(2, segment_stall_vote);
}

static const rrt_case_t cases[] = {
    RRT_CASE(cluster),
    RRT_CASE(late_founder),
    RRT_HOOK_CASE(second_group),
    RRT_HOOK_CASE(group_copy_behind_floor),
    RRT_HOOK_CASE(kept_group_vote),
    RRT_HOOK_CASE(lost_group_vote),
    RRT_HOOK_CASE(lost_default_group),
    RRT_HOOK_CASE(lost_default_no_mark),
    RRT_HOOK_CASE(found_commit_cut),
    RRT_HOOK_CASE(committed_conflict),
    RRT_HOOK_CASE(committed_conflict_live),
    RRT_HOOK_CASE(committed_conflict_crash),
    RRT_HOOK_CASE(data_committed_conflict),
    RRT_HOOK_CASE(data_committed_conflict_crash),
    RRT_HOOK_CASE(data_group_fail),
    RRT_HOOK_CASE(data_log_fail_leader),
    RRT_HOOK_CASE(data_log_fail_follower),
    RRT_HOOK_CASE(data_log_full),
    RRT_HOOK_CASE(data_log_full_leader),
    RRT_HOOK_CASE(data_log_full_vote),
    RRT_HOOK_CASE(data_segment_stall_leader),
    RRT_HOOK_CASE(data_segment_stall_vote),
    RRT_HOOK_CASE(cluster_log_fail),
    RRT_HOOK_CASE(cluster_log_full),
    RRT_HOOK_CASE(data_log_full_pool),
    RRT_HOOK_CASE(lost_cluster_group),
    RRT_HOOK_CASE(lost_cluster_no_mark),
    RRT_HOOK_CASE(vote_file_lost),
    RRT_HOOK_CASE(cluster_vote_file_lost),
    RRT_HOOK_CASE(group_delete),
    RRT_HOOK_CASE(checkpoint_spread),
    RRT_HOOK_CASE(checkpoint_spread_writers_3),
    RRT_CASE(cluster_writers_3),
    RRT_CASE(retention_writers_1),
    RRT_HOOK_CASE(retention_follower_held),
    RRT_HOOK_CASE(retention_leader_held),
    RRT_CASE(topic_drop_writers_3),
    RRT_HOOK_CASE(topic_drop_follower_held),
    RRT_HOOK_CASE(recreate_held_on_a_follower),
    RRT_HOOK_CASE(recreate_held_over_a_restart),
    RRT_HOOK_CASE(recreate_hold_hands_off),
    RRT_HOOK_CASE(failed_close_then_group_delete),
    RRT_HOOK_CASE(cold_leader_change),
    RRT_HOOK_CASE(commit_time_new_leader),
    RRT_HOOK_CASE(commit_time_new_leader_kinds),
    RRT_HOOK_CASE(commit_time_restart_kinds),
    RRT_HOOK_CASE(group_members),
    RRT_HOOK_CASE(stale_copy),
    RRT_HOOK_CASE(stale_copy_learner),
    RRT_HOOK_CASE(stale_copy_guard),
    RRT_HOOK_CASE(stale_cluster),
    RRT_HOOK_CASE(stale_cluster_guard),
    RRT_HOOK_CASE(fence_after_node_changes),
    RRT_HOOK_CASE(group_elsewhere),
    RRT_CASE(drop_needs_consent),
    RRT_HOOK_CASE(founding_window),
    RRT_HOOK_CASE(group_elsewhere_read),
    RRT_HOOK_CASE(subscribe_behind),
    RRT_HOOK_CASE(subscribe_cut),
    RRT_HOOK_CASE(subscribe_alone),
    RRT_HOOK_CASE(subscribe_lagging_topic),
    RRT_HOOK_CASE(change_late),
    RRT_HOOK_CASE(topic_admin_lagging),
    RRT_HOOK_CASE(revoke_on_follower),
    RRT_HOOK_CASE(subscribe_after_seek),
    RRT_HOOK_CASE(seek_applied_late),
    RRT_HOOK_CASE(set_under_owner),
    RRT_HOOK_CASE(start_behind_owner_elsewhere),
    RRT_HOOK_CASE(subscribe_latest),
    RRT_HOOK_CASE(group_elsewhere_admin),
    RRT_HOOK_CASE(group_elsewhere_dry),
    RRT_HOOK_CASE(default_group_closed),
    RRT_HOOK_CASE(led_order),
    RRT_HOOK_CASE(group_not_open),
    RRT_HOOK_CASE(drop_data_leader),
    RRT_HOOK_CASE(group_unlist),
    RRT_HOOK_CASE(group_unlist_start),
    RRT_HOOK_CASE(ext_role),
    RRT_HOOK_CASE(group_fresh_members),
    RRT_HOOK_CASE(group_held_mark),
    RRT_CASE(pinning),
    RRT_CASE(small_pool),
    RRT_CASE(membership),
    RRT_CASE(wiped_voter),
    RRT_CASE(auto_promote),
    RRT_CASE(follow_crash),
    RRT_HOOK_CASE(cluster_cut),
    RRT_HOOK_CASE(stale_topic_table),
    RRT_HOOK_CASE(join_cluster_snapshot),
    RRT_HOOK_CASE(cluster_install_failure_keeps_floor),
    RRT_HOOK_CASE(wiped_cluster_voter),
    RRT_HOOK_CASE(fragments_hold_election),
    RRT_HOOK_CASE(stale_member_table),
    RRT_HOOK_CASE(join_after_pending_drop),
    RRT_CASE(forming_restart),
    RRT_CASE(forming_moved),
    RRT_HOOK_CASE(founding_list),
    RRT_HOOK_CASE(founding_held),
    RRT_HOOK_CASE(stale_member_backlog),
    RRT_CASE(join_snapshot),
    RRT_HOOK_CASE(checkpoint_writers_held),
    RRT_HOOK_CASE(join_snapshot_writers_held),
    RRT_HOOK_CASE(join_snapshot_after_drop),
    RRT_HOOK_CASE(checkpoint_keeps_new_term),
    RRT_HOOK_CASE(vote_kept_over_a_crash),
    RRT_CASE(cursors),
    RRT_CASE(local_cursor_restart),
    RRT_CASE(cursor_frame_dropped),
    RRT_CASE(lease_handoff),
    RRT_CASE(lease_owner_death),
    RRT_CASE(cursor_flush_in_flight),
    RRT_CASE(lease_self_fence),
    RRT_CASE(lease_seek_race),
    RRT_CASE(lease_leader_owner_death),
    RRT_CASE(lease_lone_owner_death),
    RRT_CASE(lease_stall_handoff),
    RRT_CASE(prepare_failover),
    RRT_CASE(retention),
    RRT_HOOK_CASE(retention_damaged_file),
    RRT_HOOK_CASE(retention_damaged_edges),
    RRT_HOOK_CASE(retention_pinned_file),
    RRT_HOOK_CASE(retention_lost_partition),
    RRT_CASE(topic_drop),
    RRT_CASE(topic_alter),
    RRT_CASE(topic_ext),
    RRT_CASE(ext_loaded),
    RRT_CASE(node_health),
    RRT_CASE(node_reports),
    RRT_CASE(ext_precheck),
    RRT_CASE(ext_new_leader),
    RRT_CASE(pipeline_mixed_order),
    RRT_CASE(pipeline_twait_txn),
    RRT_CASE(pipeline_budget),
    RRT_CASE(pipeline_budget_wake),
    RRT_CASE(join_state),
    RRT_CASE(join_restart),
    RRT_CASE(join_open_prepared),
    RRT_CASE(join_open_prepared_abort),
    RRT_CASE(join_interrupted),
    RRT_CASE(join_other_filesystem),
    RRT_CASE(join_retention),
    RRT_CASE(join_keys),
};

/* Every case starts on these, as test_cluster would have left them for the cases after it. */
static uint16_t first_ports[NODES];

static int pick_ports(void)
{
	for (int i = 0; i < NODES; i++) {
		first_ports[i] = rrt_port_reserve();
		CHECK(first_ports[i] != 0);
	}

	return 0;
}

/* The ports a case took go back to the port helper, so no case may keep one. */
static void reset_ports(void)
{
	memset(ports, 0, sizeof(ports));
	memcpy(ports, first_ports, sizeof(first_ports));
}

/* 1 when the server clock stands still: a case left it held for the cases after it. */
static int clock_left_held(void)
{
	uint64_t before = 0;
	uint64_t after = 0;

	CHECK(rr_server_test_clock_us(&before) == RR_OK);
	sleep_ms(2);
	CHECK(rr_server_test_clock_us(&after) == RR_OK);

	if (after == before) {
		fprintf(stderr, "the case left the server clock held\n");
	}

	CHECK(after != before);
	return 0;
}

static int reset_nodes(void)
{
#ifdef RR_TEST_HOOKS
	rr_server_test_hold_founding(false);
#endif
	rr_server_test_clock_hold(false);
	clock_held = false;

	if (atomic_exchange(&lost_watch, false)) {
		rr_log_set_level(RR_LOG_ERROR);
	}

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	clean_nodes();
	reset_ports();
	return clock_left_held() || stall_fault;
}

int main(int argc, char **argv)
{
	size_t count = sizeof(cases) / sizeof(cases[0]);
	size_t selected;
	rrt_ca_t ca;
	int rc = rrt_cases_select(cases, count, argc, argv, &selected);

	if (rc >= 0) {
		return rc;
	}

	rr_log_set_level(RR_LOG_ERROR);
	/* Set once before any node thread: the sink may not change while threads log. */
	rr_log_set_sink(watch_sink, NULL);
	real_clock = rrt_real_clock();
	stalling = rrt_stall(&stall);
	clean();
	rc = make_pki(&ca) || pick_ports();
	reset_ports();

	if (rc == 0) {
		rc = rrt_cases_run(cases, count, selected, reset_nodes);
		rrt_ca_free(&ca);
	}

	for (int i = 0; i < SLOTS; i++) {
		rr_server_destroy(srv[i]);
	}

	if (getenv("RR_TEST_KEEP") == NULL) {
		for (int i = 1; i <= SLOTS; i++) {
			char path[64];

			snprintf(path, sizeof(path), ROOT "/node%d.crt", i);
			rr_file_unlink(path);
			snprintf(path, sizeof(path), ROOT "/node%d.key", i);
			rr_file_unlink(path);
		}

		rr_file_unlink(ROOT "/ca.crt");
		clean();
	}

	if (stalling) {
		fprintf(stderr, "stalls injected: %u of %llu ms\n", stalls, (unsigned long long) stall.ms);
	}

	if (rc == 0) {
		puts("server_cluster: ok");
	}

	return rc;
}
