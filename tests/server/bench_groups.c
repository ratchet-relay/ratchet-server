/* SPDX-License-Identifier: AGPL-3.0-only */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/setting_payload.h"
#include "ratchet/format/txlog_entry.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/platform/socket.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "testfound.h"
#include "testpki.h"

/*
 * Group cost: tick time, CPU, memory and files of idle groups, and the time until every group has
 * a leader again after a node dies. Three nodes run in this process on one thread.
 */

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "bench_groups.data"
#define ADMIN "spiffe://rr.test/admin"
#define NODES 3
#define GROUPS_MAX 64u
#define SAMPLES_MAX (1u << 18)
#define WAIT_MS 60000u
#define FILES_SCAN 65536

/* The Raft library defaults: the server does not set them. */
#define REQUEST_TIMEOUT_MS 200u
#define ELECTION_TIMEOUT_MS 1000u

static rr_config_t cfgs[NODES];
static rr_server_t *srv[NODES];
static uint16_t ports[NODES];
static uint64_t founded_ms[NODES];

/* Tick durations in microseconds, per node, for the phase being measured. */
static uint32_t samples[NODES][SAMPLES_MAX];
static size_t sample_count[NODES];
static bool sampling;

/* The slowest tick of the phase, and the syncs of the process while it ran. */
static uint64_t slowest_us;
static uint64_t slowest_syncs;
static uint64_t phase_syncs0;

static uint64_t syncs_now(void)
{
#ifdef RR_BENCH
	rr_io_stats_t io;

	rr_io_stats_get(&io);
	return io.sync_calls;
#else
	return 0;
#endif
}

static uint64_t now_us(void)
{
	uint64_t us = 0;

	rr_clock_monotonic_us(&us);
	return us;
}

static uint64_t now_ms(void)
{
	return now_us() / 1000u;
}

static void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

static uint16_t free_port(void)
{
	rr_socket_t s;
	uint16_t port = 0;

	if (rr_socket_listen("127.0.0.1", 0, &s) == RR_OK) {
		rr_socket_port(&s, &port);
		rr_socket_close(&s);
	}

	return port;
}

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

static void rm_tree(const char *path)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_remove(path);
	}
}

/* Open descriptors of the process. */
static unsigned open_files(void)
{
	unsigned n = 0;

	for (int fd = 0; fd < FILES_SCAN; fd++) {
		n += fcntl(fd, F_GETFD) != -1;
	}

	return n;
}

static int make_config(const rrt_ca_t *ca, int i)
{
	rr_config_t *c = &cfgs[i];
	rr_global_config_t *g = &c->global;

	rr_config_defaults(c);
	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), ROOT "/node%d.crt", i + 1);
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), ROOT "/node%d.key", i + 1);
	CHECK(rrt_issue_node(ca, "127.0.0.1", ports[i], g->tls_cert_path, g->tls_key_path) == 0);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), ROOT "/ca.crt");
	snprintf(g->admin_principal, sizeof(g->admin_principal), "%s", ADMIN);
	snprintf(g->datadir, sizeof(g->datadir), ROOT "/n%d", i + 1);
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), ROOT "/n%d/txlog", i + 1);
	snprintf(g->data_dir, sizeof(g->data_dir), ROOT "/n%d/topics", i + 1);
	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = ports[i];
	g->listener = true;
	g->max_connections = 16;
	g->encryption_enabled = false;
	c->topic_defaults.encryption_enabled = false;
	g->server_role = RR_ROLE_CLUSTERED;
	return 0;
}

/* Tick one node and keep its duration while sampling. */
static int tick_one(int i)
{
	uint64_t syncs = syncs_now();
	uint64_t start = now_us();
	rr_status_t st = rr_server_tick(srv[i]);
	uint64_t took = now_us() - start;

	if (sampling && took > slowest_us) {
		slowest_us = took;
		slowest_syncs = syncs_now() - syncs;
	}

	if (st != RR_OK) {
		fprintf(stderr, "node %d tick failed, status %d\n", i + 1, (int) st);
		return 1;
	}

	if (sampling && sample_count[i] < SAMPLES_MAX) {
		samples[i][sample_count[i]++] = took > UINT32_MAX ? UINT32_MAX : (uint32_t) took;
	}

	/* A founded node is destroyed and created again after a short grace, as rrd does. */
	if (rr_server_founded(srv[i])) {
		if (founded_ms[i] == 0) {
			founded_ms[i] = now_ms();
		} else if (now_ms() - founded_ms[i] >= 300u) {
			founded_ms[i] = 0;
			rr_server_destroy(srv[i]);
			srv[i] = NULL;
			CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		}
	}

	return 0;
}

static int tick_all(void)
{
	for (int i = 0; i < NODES; i++) {
		if (srv[i] != NULL) {
			CHECK(tick_one(i) == 0);
		}
	}

	sleep_ms(1);
	return 0;
}

static int found(void)
{
	rrt_found_t *f = NULL;
	uint64_t end = now_ms() + WAIT_MS;
	int done = 0;
	int rc = 1;
	int pending = 1;

	CHECK(rrt_found_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports, NODES, 3,
	                      &f) == 0);

	while (now_ms() < end && !(done && pending == 0)) {
		CHECK(tick_all() == 0);
		done = done || rrt_found_poll(f, &rc);
		pending = 0;

		for (int i = 0; i < NODES; i++) {
			pending += srv[i] != NULL && rr_server_founded(srv[i]);
		}
	}

	rrt_found_free(f);
	CHECK(done && rc == 0 && pending == 0);
	return 0;
}

static int cluster_leader(void)
{
	for (int i = 0; i < NODES; i++) {
		if (srv[i] != NULL && rr_server_cluster_is_leader(srv[i])) {
			return i;
		}
	}

	return -1;
}

/* The node that leads the group (0 is the cluster group), or -1. Every running node has it open. */
static int group_leader(uint32_t group, bool *open)
{
	static rr_server_test_group_t t;
	int leader = -1;

	*open = true;

	if (group == 0) {
		return cluster_leader();
	}

	for (int i = 0; i < NODES; i++) {
		if (srv[i] == NULL) {
			continue;
		}

		if (rr_server_test_group(srv[i], group, &t) != RR_OK) {
			*open = false;
		} else if (t.leader) {
			leader = i;
		}
	}

	return leader;
}

/* Tick until every group from 0 to groups has a leader and is open on every running node. */
static int wait_all_leaders(uint32_t groups)
{
	uint64_t end = now_ms() + WAIT_MS;

	for (;;) {
		bool all = true;

		for (uint32_t g = 0; g <= groups && all; g++) {
			bool open = false;

			all = group_leader(g, &open) >= 0 && open;
		}

		if (all) {
			return 0;
		}

		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
	}
}

static int set_max_groups(uint64_t value)
{
	rr_setting_change_t c = {.key = RR_NET_SETTING_MAX_GROUPS, .value = value};
	uint8_t buf[RR_SETTING_PAYLOAD_BYTES];
	uint64_t index = 0;
	uint64_t end = now_ms() + WAIT_MS;
	int cl = cluster_leader();

	CHECK(cl >= 0);
	CHECK(rr_setting_encode(&c, buf) == RR_OK);
	CHECK(rr_server_test_propose(srv[cl], 0, RR_TXLOG_SETTING, buf, sizeof(buf), &index) == RR_OK);

	while (rr_server_cluster_applied_index(srv[cl]) < index) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);
	}

	return 0;
}

/* Topic t1 in the default group, and t<k> in a new group of its own for k from 2 to groups. */
static int make_topics(uint32_t groups)
{
	for (uint32_t k = 1; k <= groups; k++) {
		char name[32];
		char group[32];
		rr_server_topic_spec_t spec = {.name = name, .partition_count = 1};
		uint64_t end = now_ms() + WAIT_MS;
		uint64_t index = 0;
		uint32_t id = 0;
		rr_status_t st = RR_ERR_EXT_MISSING;

		snprintf(name, sizeof(name), "t%u", k);
		snprintf(group, sizeof(group), "g%u", k);

		if (k > 1) {
			spec.group = group;
			spec.create_group = true;
		}

		while (st != RR_OK) {
			int cl = cluster_leader();

			CHECK(now_ms() < end);
			st = cl >= 0 ? rr_server_topic_create(srv[cl], &spec, &id, &index) : RR_ERR_DENIED;
			if (st != RR_OK && st != RR_ERR_EXT_MISSING && st != RR_ERR_DENIED &&
			    st != RR_ERR_TIMEOUT) {
				fprintf(stderr, "create of %s failed, status %d\n", name, (int) st);
				return 1;
			}

			CHECK(tick_all() == 0);
		}

		for (bool settled = false; !settled;) {
			settled = true;

			for (int i = 0; i < NODES; i++) {
				settled = settled && rr_server_topic_settled(srv[i], index, id);
			}

			CHECK(now_ms() < end);
			CHECK(tick_all() == 0);
		}
	}

	return 0;
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *) a;
	uint32_t y = *(const uint32_t *) b;

	return (x > y) - (x < y);
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *) a;
	uint64_t y = *(const uint64_t *) b;

	return (x > y) - (x < y);
}

typedef struct ticks {
	uint32_t p50;
	uint32_t p99;
	uint32_t max;
	size_t count;
} ticks_t;

static ticks_t tick_stats(int i)
{
	ticks_t t = {0, 0, 0, sample_count[i]};

	if (t.count > 0) {
		qsort(samples[i], t.count, sizeof(uint32_t), cmp_u32);
		t.p50 = samples[i][t.count / 2u];
		t.p99 = samples[i][(t.count * 99u) / 100u];
		t.max = samples[i][t.count - 1u];
	}

	return t;
}

static void start_sampling(void)
{
	memset(sample_count, 0, sizeof(sample_count));
	slowest_us = 0;
	slowest_syncs = 0;
	phase_syncs0 = syncs_now();
	sampling = true;
}

/* The worst p99 over the nodes and phases of one run. */
static uint32_t worst_p99;

static void print_ticks(const char *phase, uint32_t groups)
{
	for (int i = 0; i < NODES; i++) {
		if (sample_count[i] == 0) {
			continue;
		}

		ticks_t t = tick_stats(i);

		printf("groups=%u %s node%d: ticks %zu, tick p50 %u us, p99 %u us, max %u us\n", groups,
		       phase, i + 1, t.count, t.p50, t.p99, t.max);

		if (t.p99 > worst_p99) {
			worst_p99 = t.p99;
		}
	}

#ifdef RR_BENCH
	printf("groups=%u %s: syncs %llu in the phase; slowest tick %llu us with %llu syncs in the "
	       "process while it ran\n",
	       groups, phase, (unsigned long long) (syncs_now() - phase_syncs0),
	       (unsigned long long) slowest_us, (unsigned long long) slowest_syncs);
#endif
}

/* The cost of one term and vote save, which writes the whole meta.mta of a group. */
static int probe_meta_save(void)
{
	static rr_meta_t m;
	const char *dir = ROOT "/probe";
	uint64_t total = 0;
	uint64_t worst = 0;
	uint64_t syncs = syncs_now();
	int saves = 20;

	rm_tree(ROOT);
	CHECK(rr_dir_create_all(dir) == RR_OK);
	rr_meta_init(&m, 2);

	for (int k = 0; k < saves; k++) {
		uint64_t start = now_us();

		m.term = (uint64_t) k + 1u;
		CHECK(rr_meta_save(dir, &m) == RR_OK);

		uint64_t took = now_us() - start;

		total += took;
		worst = took > worst ? took : worst;
	}

	rr_meta_free(&m);
	rm_tree(ROOT);
	printf("rr_meta_save of an empty group: mean %llu us, max %llu us, syncs per save %.1f%s\n",
	       (unsigned long long) (total / (uint64_t) saves), (unsigned long long) worst,
	       (double) (syncs_now() - syncs) / saves,
	       syncs_now() == 0 ? " (counted only with RR_BENCH)" : "");
	return 0;
}

static int measure_idle(uint32_t groups, uint64_t idle_ms)
{
	rr_mem_stats_t mem;
	uint64_t user0 = 0;
	uint64_t sys0 = 0;
	uint64_t user1 = 0;
	uint64_t sys1 = 0;

	CHECK(rr_clock_cpu_us(&user0, &sys0) == RR_OK);

	uint64_t start = now_ms();

	start_sampling();

	while (now_ms() - start < idle_ms) {
		CHECK(tick_all() == 0);
	}

	sampling = false;
	CHECK(rr_clock_cpu_us(&user1, &sys1) == RR_OK);

	uint64_t wall_ms = now_ms() - start;

	rr_mem_get_total_stats(&mem);
	print_ticks("idle", groups);

	/* Shared by the three nodes, so divided by 3: an approximation. */
	printf("groups=%u idle per node: cpu %.2f%% of a core (user %.2f%%, sys %.2f%%), "
	       "rr_alloc %.0f KB, open files %.1f\n",
	       groups, (double) (user1 - user0 + sys1 - sys0) / 10.0 / (double) wall_ms / NODES,
	       (double) (user1 - user0) / 10.0 / (double) wall_ms / NODES,
	       (double) (sys1 - sys0) / 10.0 / (double) wall_ms / NODES,
	       (double) mem.used_bytes / 1024.0 / NODES, (double) open_files() / NODES);
	return 0;
}

/* The worst time from a node death until a group that lost its leader had a new one. */
static uint64_t worst_failover_ms;

static int measure_failover(uint32_t groups, int round)
{
	static uint64_t took[GROUPS_MAX + 1u];
	bool lost[GROUPS_MAX + 1u];
	int led[NODES] = {0};
	int victim = 0;

	for (uint32_t g = 0; g <= groups; g++) {
		bool open = false;
		int l = group_leader(g, &open);

		CHECK(l >= 0);
		led[l]++;
	}

	for (int i = 1; i < NODES; i++) {
		victim = led[i] > led[victim] ? i : victim;
	}

	for (uint32_t g = 0; g <= groups; g++) {
		bool open = false;

		lost[g] = group_leader(g, &open) == victim;
		took[g] = 0;
	}

	rr_server_destroy(srv[victim]);
	srv[victim] = NULL;

	uint64_t start = now_us();
	uint64_t end = now_ms() + WAIT_MS;
	size_t waiting = (size_t) led[victim];

	start_sampling();

	while (waiting > 0) {
		CHECK(now_ms() < end);
		CHECK(tick_all() == 0);

		for (uint32_t g = 0; g <= groups; g++) {
			bool open = false;

			if (lost[g] && took[g] == 0 && group_leader(g, &open) >= 0) {
				took[g] = (now_us() - start) / 1000u + 1u;
				waiting--;
			}
		}
	}

	sampling = false;

	static uint64_t sorted[GROUPS_MAX + 1u];
	size_t n = 0;

	for (uint32_t g = 0; g <= groups; g++) {
		if (lost[g]) {
			sorted[n++] = took[g];
		}
	}

	qsort(sorted, n, sizeof(uint64_t), cmp_u64);
	printf("groups=%u failover round %d: node%d led %d of %u groups (cluster group included), "
	       "new leaders after median %llu ms, max %llu ms\n",
	       groups, round, victim + 1, led[victim], groups + 1u, (unsigned long long) sorted[n / 2u],
	       (unsigned long long) sorted[n - 1u]);

	if (sorted[n - 1u] > worst_failover_ms) {
		worst_failover_ms = sorted[n - 1u];
	}

	char phase[32];

	snprintf(phase, sizeof(phase), "failover %d", round);
	print_ticks(phase, groups);

	/* The node comes back and catches up before the next round. */
	CHECK(rr_server_create(&cfgs[victim], &srv[victim]) == RR_OK);
	return wait_all_leaders(groups);
}

/* The decision rule in start-cluster.md V4f-4, a guess set by the owner. */
static void print_rule(uint32_t groups)
{
	bool slow_tick = worst_p99 > REQUEST_TIMEOUT_MS * 100u;
	bool slow_failover = worst_failover_ms > 2u * ELECTION_TIMEOUT_MS;

	printf("groups=%u rule: worst tick p99 %u us (limit %u us): %s; worst failover %llu ms "
	       "(limit %u ms): %s\n",
	       groups, worst_p99, REQUEST_TIMEOUT_MS * 100u, slow_tick ? "OVER" : "ok",
	       (unsigned long long) worst_failover_ms, 2u * ELECTION_TIMEOUT_MS,
	       slow_failover ? "OVER" : "ok");
}

static int run(uint32_t groups, uint64_t idle_ms, int rounds)
{
	rrt_ca_t ca;
	int rc = 1;

	rm_tree(ROOT);
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr bench groups ca") == 0);

	if (rrt_ca_write(&ca, ROOT "/ca.crt") == 0 &&
	    rrt_issue(&ca, ADMIN, ROOT "/admin.crt", ROOT "/admin.key") == 0) {
		rc = 0;

		for (int i = 0; i < NODES && rc == 0; i++) {
			char dir[64];

			ports[i] = free_port();
			snprintf(dir, sizeof(dir), ROOT "/n%d", i + 1);
			rc = ports[i] != 0 && rr_dir_create(dir) == RR_OK ? make_config(&ca, i) : 1;
		}
	}

	rrt_ca_free(&ca);
	CHECK(rc == 0);

	for (int i = 0; i < NODES; i++) {
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
	}

	worst_p99 = 0;
	worst_failover_ms = 0;
	CHECK(found() == 0);
	CHECK(wait_all_leaders(1) == 0);

	if (groups > RR_NET_MAX_GROUPS_DEFAULT) {
		CHECK(set_max_groups(GROUPS_MAX) == 0);
	}

	CHECK(make_topics(groups) == 0);
	CHECK(wait_all_leaders(groups) == 0);
	CHECK(measure_idle(groups, idle_ms) == 0);

	for (int r = 1; r <= rounds; r++) {
		CHECK(measure_failover(groups, r) == 0);
	}

	print_rule(groups);

	for (int i = 0; i < NODES; i++) {
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}

	if (getenv("RR_TEST_KEEP") == NULL) {
		rm_tree(ROOT);
	}

	return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
	char *end = NULL;
	unsigned long long v = strtoull(s, &end, 10);

	if (*s < '0' || *s > '9' || *end != '\0') {
		return -1;
	}

	*out = v;
	return 0;
}

static void usage(void)
{
	fprintf(stderr, "usage: bench_groups [--groups=LIST] [--idle-ms=N] [--rounds=N]\n"
	                "  --groups=LIST  data group counts, separated by commas, at most 64\n"
	                "                 (default 1,10,50)\n"
	                "  --idle-ms=N    idle window in milliseconds (default 10000)\n"
	                "  --rounds=N     node deaths per group count (default 3)\n");
}

int main(int argc, char **argv)
{
	uint64_t list[16] = {1, 10, 50};
	size_t list_count = 3;
	uint64_t idle_ms = 10000;
	uint64_t rounds = 3;

	for (int a = 1; a < argc; a++) {
		const char *arg = argv[a];
		int bad = 0;

		if (strncmp(arg, "--groups=", 9) == 0) {
			char buf[128];

			snprintf(buf, sizeof(buf), "%s", arg + 9);
			list_count = 0;

			for (char *p = strtok(buf, ","); p != NULL && !bad; p = strtok(NULL, ",")) {
				bad = list_count == 16 || parse_u64(p, &list[list_count]) != 0 ||
				      list[list_count] == 0 || list[list_count] > GROUPS_MAX;
				list_count++;
			}

			bad = bad || list_count == 0;
		} else if (strncmp(arg, "--idle-ms=", 10) == 0) {
			bad = parse_u64(arg + 10, &idle_ms) != 0 || idle_ms == 0;
		} else if (strncmp(arg, "--rounds=", 9) == 0) {
			bad = parse_u64(arg + 9, &rounds) != 0 || rounds == 0 || rounds > 100;
		} else {
			bad = 1;
		}

		if (bad) {
			usage();
			return 2;
		}
	}

	rr_log_set_level(RR_LOG_ERROR);
	printf("3 nodes in one process on one thread, encryption off, request timeout %u ms, "
	       "election timeout %u ms.\n"
	       "A slow tick of one node delays the other two, so failover times are an upper bound.\n",
	       REQUEST_TIMEOUT_MS, ELECTION_TIMEOUT_MS);

	CHECK(probe_meta_save() == 0);

	for (size_t k = 0; k < list_count; k++) {
		CHECK(run((uint32_t) list[k], idle_ms, (int) rounds) == 0);
	}

	return 0;
}
