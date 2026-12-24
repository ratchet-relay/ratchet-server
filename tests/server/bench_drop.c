/* SPDX-License-Identifier: AGPL-3.0-only */

#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"
#include "testpki.h"
#include "testport.h"

/*
 * Topic drop and retention detach cost: how long the ticks of a node run while a filled topic is
 * dropped or cut by retention, the publish latency of a topic in the same group and in another
 * group meanwhile, the time until the files are gone, and the files and memory held. One node runs
 * in this process; this thread ticks it, so a tick's duration is the time the Raft thread spends.
 * Built without RR_TEST_HOOKS: the writer threads then run, as in production.
 */

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "bench_drop.data"
#define ADMIN "spiffe://rr.test/admin"
#define WAIT_MS 60000u
#define GONE_WAIT_MS 600000u
#define REQUEST_MS 120000u
#define FILES_SCAN 65536
#define SIZES_MAX 8u
#define FILL_BYTES 16384u
#define MESSAGE_MAX (2u * FILL_BYTES)
#define LOAD_BYTES 1024u
#define SLOW_TICK_US 100u
#define TICKS_MAX (1u << 20)
#define LATENCY_MAX (1u << 21)
#define POLL_MS 2u
#define SETTLE_STEP_MS 500u
#define SETTLE_MAX_MS 120000u
#define BUSY_RAMP_MS 2000u
#define BACKLOG_EVERY_US 20000u
#define TXLOG_NAME "bench_drop.txlog"

enum { PHASE_IDLE = 0, PHASE_ON = 1 };

typedef struct {
	uint64_t sizes[SIZES_MAX];
	size_t size_count;
	uint32_t writers;
	uint32_t partitions;
	uint32_t files;
	uint32_t rate;
	uint64_t base_ms;
	uint64_t tail_ms;
	uint32_t rounds;
	bool drop;
	bool detach;
	bool busy;
	const char *txlog_root; /* NULL: the log goes in ROOT */
} options_t;

static options_t opt = {.sizes = {64ull << 20, 1ull << 30, 8ull << 30},
                        .size_count = 3,
                        .writers = 2,
                        .partitions = 64,
                        .files = 16,
                        .rate = 500,
                        .base_ms = 5000,
                        .tail_ms = 2000,
                        .rounds = 1,
                        .drop = true,
                        .detach = true};

static rr_config_t cfg;
static rr_server_t *srv;
static uint16_t port;

/* Ticks: written by the ticking thread while the phase is on, read by the driver once it is off. */
static _Atomic int phase;
static _Atomic uint64_t phase_req;
static _Atomic uint64_t phase_ack;
static _Atomic bool stop_ticking;
static uint64_t tick_count;
static uint64_t tick_ge_1ms;
static uint64_t tick_ge_10ms;
static uint64_t tick_sum_ge_1ms_us;
static uint64_t tick_max_us;
static uint32_t tick_slow[TICKS_MAX];
static size_t tick_slow_count;

/* Publish latencies of one load thread, tagged with the window they started in. */
typedef struct {
	uint32_t window;
	uint32_t us;
} sample_t;

typedef struct {
	const char *topic;
	uint8_t tag;
	rr_thread_t thread;
	sample_t *samples;
	_Atomic size_t count;
	_Atomic uint64_t failed;
	int rc;
} load_t;

static _Atomic uint32_t window;
static uint32_t window_next; /* the driver thread only */
static _Atomic bool stop_load;
static load_t loads[2] = {{.topic = "b", .tag = 1}, {.topic = "c", .tag = 2}};

/*
 * Busy mode: one more publisher keeps max_in_flight messages of FILL_BYTES in flight to a topic of
 * the dropped topic's group, so the writers of that group have queued runs during the windows.
 */
static _Atomic bool busy_on;
static _Atomic bool busy_idle = true;
static _Atomic bool stop_busy;
static _Atomic uint64_t busy_acked;
static _Atomic uint64_t busy_failed;
static _Atomic uint64_t busy_backlog_max; /* reset by the driver at each window start */
static char busy_topic[32];               /* written by the driver while busy_on is false */
static char txlog_dir[512];
static int busy_rc;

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

static void sleep_us(uint64_t us)
{
	struct timespec ts = {(time_t) (us / 1000000u), (long) (us % 1000000u) * 1000L};

	nanosleep(&ts, NULL);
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

/* out = a "/" b; false when it does not fit. */
static bool join(char *out, size_t cap, const char *a, const char *b)
{
	int n = snprintf(out, cap, "%s/%s", a, b);

	return n > 0 && (size_t) n < cap;
}

static bool exists(const char *path)
{
	rr_path_kind_t kind;

	return rr_path_kind(path, &kind) == RR_OK;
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

static uint64_t mem_used(void)
{
	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);
	return s.used_bytes;
}

static int make_config(const rrt_ca_t *ca)
{
	rr_global_config_t *g = &cfg.global;

	rr_config_defaults(&cfg);
	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), ROOT "/node1.crt");
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), ROOT "/node1.key");
	CHECK(rrt_issue_node(ca, "127.0.0.1", port, g->tls_cert_path, g->tls_key_path) == 0);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), ROOT "/ca.crt");
	snprintf(g->admin_principal, sizeof(g->admin_principal), "%s", ADMIN);
	snprintf(g->datadir, sizeof(g->datadir), ROOT "/n1");
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), "%s", txlog_dir);
	snprintf(g->data_dir, sizeof(g->data_dir), ROOT "/n1/topics");
	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = port;
	g->listener = true;
	g->max_connections = 16;
	g->encryption_enabled = false;
	g->writer_threads = opt.writers;
	g->retention_check_interval_ms = 1000;
	g->segment_bytes_min = 64u * 1024u;
	cfg.topic_defaults.encryption_enabled = false;
	g->server_role = RR_ROLE_STANDALONE;
	return 0;
}

/* One tick, kept in the window while the phase is on. */
static int tick(void)
{
	bool on_before = atomic_load_explicit(&phase, memory_order_relaxed) == PHASE_ON;
	uint64_t start = now_us();
	rr_status_t st = rr_server_tick(srv);
	uint64_t took = now_us() - start;

	if (st != RR_OK) {
		fprintf(stderr, "tick failed, status %d\n", (int) st);
		return 1;
	}

	uint64_t req = atomic_load_explicit(&phase_req, memory_order_acquire);

	/* A tick that the window close waited on belongs to the window. */
	if (on_before || atomic_load_explicit(&phase, memory_order_relaxed) == PHASE_ON) {
		tick_count++;
		tick_ge_1ms += took >= 1000u;
		tick_ge_10ms += took >= 10000u;
		tick_sum_ge_1ms_us += took >= 1000u ? took : 0;
		tick_max_us = took > tick_max_us ? took : tick_max_us;

		if (took >= SLOW_TICK_US && tick_slow_count < TICKS_MAX) {
			tick_slow[tick_slow_count++] = took > UINT32_MAX ? UINT32_MAX : (uint32_t) took;
		}
	}

	atomic_store_explicit(&phase_ack, req, memory_order_release);

	/* rrd waits for work between ticks: a short sleep after an empty tick keeps this close. */
	if (took < 20u) {
		sleep_us(50);
	}

	return 0;
}

/* Switch the tick window on or off; returns once the ticking thread has seen it. */
static void set_phase(int p)
{
	atomic_store_explicit(&phase, p, memory_order_relaxed);
	uint64_t req = atomic_fetch_add_explicit(&phase_req, 1, memory_order_acq_rel) + 1;

	while (atomic_load_explicit(&phase_ack, memory_order_acquire) < req &&
	       !atomic_load_explicit(&stop_ticking, memory_order_relaxed)) {
		sleep_us(200);
	}
}

static void reset_ticks(void)
{
	tick_count = 0;
	tick_ge_1ms = 0;
	tick_ge_10ms = 0;
	tick_sum_ge_1ms_us = 0;
	tick_slow_count = 0;
	tick_max_us = 0;
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *) a;
	uint32_t y = *(const uint32_t *) b;

	return (x > y) - (x < y);
}

/* Percentile of the window's ticks, or 0 when it is below SLOW_TICK_US. */
static uint32_t tick_pct(double pct)
{
	if (tick_count == 0) {
		return 0;
	}

	uint64_t rank = (uint64_t) ((double) tick_count * pct / 100.0);
	uint64_t fast = tick_count - tick_slow_count;

	if (rank < fast) {
		return 0;
	}

	uint64_t i = rank - fast;

	return tick_slow[i < tick_slow_count ? i : tick_slow_count - 1];
}

static void print_us(const char *name, uint32_t us)
{
	if (us == 0) {
		printf(" %s=<%u", name, SLOW_TICK_US);
	} else {
		printf(" %s=%u", name, us);
	}
}

static void print_ticks(void)
{
	qsort(tick_slow, tick_slow_count, sizeof(tick_slow[0]), cmp_u32);
	print_us("tick_p99_us", tick_pct(99.0));
	print_us("tick_p999_us", tick_pct(99.9));
	printf(" tick_max_us=%llu ticks=%llu ge1ms=%llu ge10ms=%llu sum_ge1ms_ms=%llu",
	       (unsigned long long) tick_max_us, (unsigned long long) tick_count,
	       (unsigned long long) tick_ge_1ms, (unsigned long long) tick_ge_10ms,
	       (unsigned long long) (tick_sum_ge_1ms_us / 1000u));
}

static int open_conn(rrc_conn_t **out)
{
	rrc_options_t *o = NULL;

	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", port) == RRC_OK);
	CHECK(rrc_options_set_tls(o, ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt") == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, REQUEST_MS) == RRC_OK);

	rrc_status_t st = rrc_connect(o, out);

	rrc_options_free(o);
	CHECK(st == RRC_OK);
	return 0;
}

static void make_id(uint8_t id[RRC_ID_BYTES], uint8_t tag, uint64_t n)
{
	memset(id, 0, RRC_ID_BYTES);
	id[0] = tag;

	for (int i = 0; i < 8; i++) {
		id[8 + i] = (uint8_t) (n >> (8 * i));
	}
}

/* Publish one message, again while the topic, its group or the grant is not ready yet. */
static int publish_ready(rrc_conn_t *c, const char *topic, uint8_t tag, uint64_t n)
{
	static const uint8_t value[LOAD_BYTES];
	uint8_t id[RRC_ID_BYTES];
	uint64_t end = now_ms() + WAIT_MS;

	make_id(id, tag, n);

	for (;;) {
		rrc_status_t st =
		    rrc_publish(c, topic, id, &n, sizeof(n), value, sizeof(value), NULL, 0, NULL);

		if (st == RRC_OK) {
			return 0;
		}

		int err = rrc_last_server_error(c);

		if (st != RRC_ERR_SERVER ||
		    !(rrc_not_taken(st, err) || err == RRC_SRV_UNKNOWN_TOPIC || err == RRC_SRV_DENIED)) {
			fprintf(stderr, "publish to %s: %s, server error %d\n", topic, rrc_strerror(st), err);
			return 1;
		}

		CHECK(now_ms() < end);
		sleep_us(100000);
	}
}

static void *load_main(void *arg)
{
	static const uint8_t value[LOAD_BYTES];
	load_t *l = arg;
	rrc_conn_t *c = NULL;
	uint64_t gap = 1000000u / opt.rate;
	uint64_t next = now_us();

	l->rc = open_conn(&c);

	for (uint64_t n = 1u << 20; l->rc == 0 && !atomic_load(&stop_load); n++) {
		uint8_t id[RRC_ID_BYTES];
		uint32_t w = atomic_load_explicit(&window, memory_order_relaxed);
		uint64_t start = now_us();

		make_id(id, l->tag, n);

		rrc_status_t st =
		    rrc_publish(c, l->topic, id, &n, sizeof(n), value, sizeof(value), NULL, 0, NULL);
		uint64_t took = now_us() - start;

		if (st != RRC_OK) {
			atomic_fetch_add(&l->failed, 1);
		}

		size_t i = atomic_load_explicit(&l->count, memory_order_relaxed);

		if (w != 0 && i < LATENCY_MAX) {
			l->samples[i] = (sample_t) {w, took > UINT32_MAX ? UINT32_MAX : (uint32_t) took};
			atomic_store_explicit(&l->count, i + 1, memory_order_release);
		}

		/* A late publish skips the slots it missed: the rate never bursts to catch up. */
		next += gap;
		uint64_t now = now_us();

		if (next > now) {
			sleep_us(next - now);
		} else {
			next = now;
		}
	}

	rrc_close(c);
	return NULL;
}

static void busy_answer(const rrc_publish_done_t *d)
{
	if (d != NULL && d->status == RRC_OK) {
		atomic_fetch_add_explicit(&busy_acked, 1, memory_order_relaxed);
	} else if (d != NULL) {
		atomic_fetch_add_explicit(&busy_failed, 1, memory_order_relaxed);
	}
}

/*
 * Messages of the busy topic that are acknowledged, so in the log, but not yet visible: the writers
 * have not written them, or the apply has not reached them. acked counts the publish_ready message.
 */
static void sample_backlog(rrc_conn_t *list_conn, uint64_t acked)
{
	rrc_topic_list_t *list = NULL;

	if (rrc_topic_list(list_conn, busy_topic, &list) != RRC_OK) {
		atomic_fetch_add_explicit(&busy_failed, 1, memory_order_relaxed);
		return;
	}

	uint64_t visible = rrc_topic_list_count(list) == 1 ? rrc_topic_list_at(list, 0)->messages : 0;
	uint64_t backlog = acked > visible ? acked - visible : 0;
	uint64_t cur = atomic_load_explicit(&busy_backlog_max, memory_order_relaxed);

	rrc_topic_list_free(list);

	while (backlog > cur &&
	       !atomic_compare_exchange_weak_explicit(&busy_backlog_max, &cur, backlog,
	                                              memory_order_relaxed, memory_order_relaxed)) {
	}
}

static void *busy_main(void *arg)
{
	static const uint8_t value[FILL_BYTES];
	rrc_conn_t *c = NULL;
	rrc_conn_t *list_conn = NULL;
	uint64_t n = 0;
	uint64_t acked = 0;
	uint64_t next_sample = 0;

	RR_UNUSED(arg);
	busy_rc = open_conn(&c);
	busy_rc = busy_rc == 0 ? open_conn(&list_conn) : busy_rc;

	while (busy_rc == 0 && !atomic_load(&stop_busy)) {
		const rrc_publish_done_t *d = NULL;

		if (!atomic_load_explicit(&busy_on, memory_order_acquire)) {
			while (rrc_publish_pending(c) > 0 && rrc_publish_poll(c, 1000, &d) == RRC_OK) {
				busy_answer(d);
			}

			acked = 1;
			atomic_store_explicit(&busy_idle, true, memory_order_release);
			sleep_us(1000);
			continue;
		}

		uint64_t now = now_us();

		if (now >= next_sample) {
			sample_backlog(list_conn, acked);
			next_sample = now + BACKLOG_EVERY_US;
		}

		rrc_status_t st = RRC_OK;

		while (st == RRC_OK) {
			uint8_t id[RRC_ID_BYTES];

			make_id(id, 5, n);
			st = rrc_publish_send(c, busy_topic, id, &n, sizeof(n), value, sizeof(value), NULL, 0,
			                      n);

			if (st == RRC_OK) {
				n++;
			}
		}

		if (st != RRC_ERR_FULL) {
			atomic_fetch_add_explicit(&busy_failed, 1, memory_order_relaxed);
		}

		if (rrc_publish_poll(c, 1, &d) == RRC_OK) {
			busy_answer(d);

			if (d != NULL && d->status == RRC_OK) {
				acked++;
			}
		}
	}

	rrc_close(list_conn);
	rrc_close(c);
	return NULL;
}

static int cmp_lat(const void *a, const void *b)
{
	return cmp_u32(a, b);
}

static void print_latency(const load_t *l, uint32_t w)
{
	static uint32_t lat[LATENCY_MAX];
	size_t count = atomic_load_explicit(&l->count, memory_order_acquire);
	size_t n = 0;

	for (size_t i = 0; i < count; i++) {
		if (l->samples[i].window == w) {
			lat[n++] = l->samples[i].us;
		}
	}

	if (n == 0) {
		printf(" %s_n=0", l->topic);
		return;
	}

	qsort(lat, n, sizeof(lat[0]), cmp_lat);
	printf(" %s_n=%zu %s_p50_us=%u %s_p99_us=%u %s_max_us=%u", l->topic, n, l->topic, lat[n / 2],
	       l->topic, lat[(size_t) ((double) n * 0.99)], l->topic, lat[n - 1]);
}

static int create_topic(rrc_conn_t *c, const char *name, const char *group, int create_group,
                        uint32_t partitions, uint64_t segment_bytes, uint32_t *topic_id)
{
	rrc_topic_options_t *o = NULL;
	const rrc_topic_created_t *made = NULL;

	CHECK(rrc_topic_options_new(&o) == RRC_OK);
	CHECK(rrc_topic_options_set_group(o, group, create_group) == RRC_OK);
	CHECK(rrc_topic_options_set_partitions(o, partitions) == RRC_OK);
	CHECK(rrc_topic_options_set_max_message_bytes(o, MESSAGE_MAX) == RRC_OK);

	if (segment_bytes != 0) {
		CHECK(rrc_topic_options_set_segment_bytes(o, segment_bytes) == RRC_OK);
	}

	uint64_t end = now_ms() + WAIT_MS;
	rrc_status_t st = rrc_topic_create(c, name, o, &made);

	while (st == RRC_ERR_SERVER && rrc_not_taken(st, rrc_last_server_error(c)) && now_ms() < end) {
		sleep_us(100000);
		st = rrc_topic_create(c, name, o, &made);
	}

	rrc_topic_options_free(o);

	if (st != RRC_OK) {
		fprintf(stderr, "create %s: %s, server error %d\n", name, rrc_strerror(st),
		        rrc_last_server_error(c));
		return 1;
	}

	if (topic_id != NULL) {
		*topic_id = made->topic_id;
	}

	return 0;
}

/* Make the busy topic of one case and start the busy publisher on it. */
static int busy_begin(rrc_conn_t *c, const char *op, uint64_t size, uint32_t round,
                      uint64_t *id_next)
{
	if (!opt.busy) {
		return 0;
	}

	snprintf(busy_topic, sizeof(busy_topic), "h%s%llu.%u", op, (unsigned long long) (size >> 20),
	         round);
	CHECK(create_topic(c, busy_topic, "g1", 0, opt.partitions, 0, NULL) == 0);
	CHECK(publish_ready(c, busy_topic, 6, (*id_next)++) == 0);
	atomic_store_explicit(&busy_idle, false, memory_order_relaxed);
	atomic_store_explicit(&busy_on, true, memory_order_release);
	sleep_us(BUSY_RAMP_MS * 1000u);
	return 0;
}

/*
 * Drop name on c, or on a connection of its own when c is NULL: the server cuts one silent for
 * 3 x client_keepalive_ms, and a stall can keep the bench's connection silent that long. A failure
 * prints both statuses.
 */
static int drop_topic(rrc_conn_t *c, const char *name)
{
	rrc_conn_t *own = NULL;
	const rrc_topic_drop_info_t *info = NULL;

	if (c == NULL) {
		CHECK(open_conn(&own) == 0);
		c = own;
	}

	uint64_t start = now_ms();
	rrc_status_t st = rrc_topic_drop(c, name, 0, 0, &info);
	int code = rrc_last_server_error(c);

	if (own != NULL) {
		rrc_close(own);
	}

	if (st != RRC_OK) {
		fprintf(stderr, "drop %s failed after %llu ms: %s, server error %d (%s)\n", name,
		        (unsigned long long) (now_ms() - start), rrc_strerror(st), code,
		        rrc_server_strerror(code));
		return 1;
	}

	return 0;
}

/* Stop the busy publisher, wait for its answers, and drop its topic. */
static int busy_end(void)
{
	if (!opt.busy) {
		return 0;
	}

	uint64_t end = now_ms() + WAIT_MS;

	atomic_store_explicit(&busy_on, false, memory_order_relaxed);

	while (!atomic_load_explicit(&busy_idle, memory_order_acquire)) {
		CHECK(now_ms() < end);
		sleep_us(1000);
	}

	CHECK(atomic_load(&busy_failed) == 0);
	CHECK(drop_topic(NULL, busy_topic) == 0);
	return 0;
}

typedef struct {
	uint64_t acked;
	uint64_t us;
} busy_mark_t;

static busy_mark_t busy_mark(void)
{
	return (busy_mark_t) {atomic_load_explicit(&busy_acked, memory_order_relaxed), now_us()};
}

static void print_busy(busy_mark_t from, busy_mark_t to)
{
	if (opt.busy && to.us > from.us) {
		uint64_t backlog = atomic_load_explicit(&busy_backlog_max, memory_order_relaxed);

		printf(" h_msgs_s=%.0f h_backlog_max=%llu h_backlog_mb=%.1f",
		       (double) (to.acked - from.acked) * 1e6 / (double) (to.us - from.us),
		       (unsigned long long) backlog, (double) (backlog * FILL_BYTES) / (1024.0 * 1024.0));
	}
}

/* Publish bytes of FILL_BYTES messages to the topic, many in flight. */
static int fill(rrc_conn_t *c, const char *topic, uint64_t bytes, uint64_t *id_next)
{
	static const uint8_t value[FILL_BYTES];
	uint64_t count = (bytes + FILL_BYTES - 1u) / FILL_BYTES;
	uint64_t sent = 0;
	uint64_t done = 0;

	CHECK(publish_ready(c, topic, 3, (*id_next)++) == 0);

	while (done < count) {
		while (sent < count) {
			uint8_t id[RRC_ID_BYTES];
			uint64_t n = *id_next;

			make_id(id, 3, n);

			rrc_status_t st =
			    rrc_publish_send(c, topic, id, &n, sizeof(n), value, sizeof(value), NULL, 0, n);

			if (st == RRC_ERR_FULL) {
				break;
			}

			CHECK(st == RRC_OK);
			(*id_next)++;
			sent++;
		}

		const rrc_publish_done_t *d = NULL;

		CHECK(rrc_publish_poll(c, 1000, &d) == RRC_OK);

		if (d != NULL) {
			if (d->status != RRC_OK) {
				fprintf(stderr, "fill publish: %s, server error %d\n", rrc_strerror(d->status),
				        d->server_error);
				return 1;
			}

			done++;
		}
	}

	return 0;
}

typedef struct {
	const char *name;
	char *out;
	size_t cap;
	bool found;
} find_t;

static rr_status_t find_visit(const char *name, void *ctx)
{
	find_t *f = ctx;
	char dir[512];
	char path[1024];

	if (!f->found && join(dir, sizeof(dir), cfg.global.data_dir, name) &&
	    join(path, sizeof(path), dir, f->name) && exists(path)) {
		f->found = join(f->out, f->cap, cfg.global.data_dir, name);
	}

	return RR_OK;
}

/* The folder of the group that holds the topic. */
static int group_dir(const char *topic, char *out, size_t cap)
{
	find_t f = {.name = topic, .out = out, .cap = cap};

	CHECK(rr_dir_list(cfg.global.data_dir, find_visit, &f) == RR_OK && f.found);
	return 0;
}

typedef struct {
	const char *dir;
	uint64_t files;
} count_t;

static rr_status_t count_seg(const char *name, void *ctx)
{
	count_t *c = ctx;
	size_t len = strlen(name);

	c->files += len > 4u && strcmp(name + len - 4u, ".prt") == 0;
	return RR_OK;
}

static rr_status_t count_part(const char *name, void *ctx)
{
	count_t *c = ctx;
	char path[512];

	if (join(path, sizeof(path), c->dir, name)) {
		rr_dir_list(path, count_seg, c);
	}

	return RR_OK;
}

/* Segment files of a topic folder. */
static uint64_t segments(const char *dir)
{
	count_t c = {.dir = dir};

	rr_dir_list(dir, count_part, &c);
	return c.files;
}

typedef struct {
	uint64_t files_max;
	uint64_t mem_max;
} held_t;

static void held_sample(held_t *h)
{
	uint64_t files = open_files();
	uint64_t mem = mem_used();

	h->files_max = files > h->files_max ? files : h->files_max;
	h->mem_max = mem > h->mem_max ? mem : h->mem_max;
}

/* A window of the base load with no operation, measured as the operation is. */
static uint32_t base_window(uint32_t *w)
{
	*w = ++window_next;
	reset_ticks();
	atomic_store(&window, *w);
	set_phase(PHASE_ON);
	sleep_us(opt.base_ms * 1000u);
	set_phase(PHASE_IDLE);
	atomic_store(&window, 0);
	return *w;
}

static void print_head(const char *op, uint64_t size, uint32_t round, const char *what)
{
	uint64_t us = 0;
	struct tm tm;
	char ts[32] = "unknown";

	rr_clock_realtime_us(&us);

	time_t sec = (time_t) (us / 1000000u);

	if (gmtime_r(&sec, &tm) != NULL) {
		strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tm);
	}

	printf("%sZ %s size_mb=%llu round=%u %s", ts, op, (unsigned long long) (size >> 20), round,
	       what);
}

/*
 * Wait until a whole step of ticks has none of 1 ms or more, so the base window does not hold the
 * writeback and checkpoints that the fill left. Returns the wait; *quiet is false at the limit.
 */
static uint64_t settle(bool *quiet)
{
	uint64_t start = now_ms();

	*quiet = false;

	while (!*quiet && now_ms() - start < SETTLE_MAX_MS) {
		reset_ticks();
		set_phase(PHASE_ON);
		sleep_us(SETTLE_STEP_MS * 1000u);
		set_phase(PHASE_IDLE);
		*quiet = tick_ge_1ms == 0;
	}

	return now_ms() - start;
}

static int run_drop(rrc_conn_t *c, uint64_t size, uint32_t round, uint64_t *id_next)
{
	char name[32];
	char gdir[400];
	char tdir[512];
	char tomb[512];
	uint32_t topic_id = 0;
	uint64_t seg = size / ((uint64_t) opt.partitions * opt.files);

	seg = seg < cfg.global.segment_bytes_min ? cfg.global.segment_bytes_min : seg;
	snprintf(name, sizeof(name), "a%llu.%u", (unsigned long long) (size >> 20), round);
	CHECK(create_topic(c, name, "g1", 0, opt.partitions, seg, &topic_id) == 0);
	CHECK(fill(c, name, size, id_next) == 0);
	CHECK(group_dir(name, gdir, sizeof(gdir)) == 0);
	char tomb_name[32];

	snprintf(tomb_name, sizeof(tomb_name), ".dropped-%u", (unsigned) topic_id);
	CHECK(join(tdir, sizeof(tdir), gdir, name) && join(tomb, sizeof(tomb), gdir, tomb_name));

	uint64_t files_before = segments(tdir);

	bool quiet = false;
	uint64_t settled_ms = settle(&quiet);
	held_t base = {0};
	uint32_t w = 0;

	CHECK(busy_begin(c, "d", size, round, id_next) == 0);
	held_sample(&base);

	atomic_store_explicit(&busy_backlog_max, 0, memory_order_relaxed);

	busy_mark_t b0 = busy_mark();

	base_window(&w);

	busy_mark_t b1 = busy_mark();

	print_head("drop", size, round, "window=base");
	print_ticks();
	print_latency(&loads[0], w);
	print_latency(&loads[1], w);
	print_busy(b0, b1);
	printf(" files=%llu mem_mb=%llu settled_ms=%llu quiet=%d\n",
	       (unsigned long long) base.files_max, (unsigned long long) (base.mem_max >> 20),
	       (unsigned long long) settled_ms, (int) quiet);

	held_t held = {0};

	w = ++window_next;
	reset_ticks();
	atomic_store(&window, w);
	set_phase(PHASE_ON);

	atomic_store_explicit(&busy_backlog_max, 0, memory_order_relaxed);

	busy_mark_t o0 = busy_mark();
	uint64_t start = now_us();

	CHECK(drop_topic(c, name) == 0);

	uint64_t returned = now_us() - start;
	uint64_t end = now_ms() + GONE_WAIT_MS;

	held_sample(&held);

	while (exists(tdir) || exists(tomb)) {
		held_sample(&held);
		CHECK(now_ms() < end);
		sleep_us(POLL_MS * 1000u);
	}

	uint64_t gone = now_us() - start;

	sleep_us(opt.tail_ms * 1000u);

	busy_mark_t o1 = busy_mark();

	set_phase(PHASE_IDLE);
	atomic_store(&window, 0);
	CHECK(busy_end() == 0);
	print_head("drop", size, round, "window=op");
	print_ticks();
	print_latency(&loads[0], w);
	print_latency(&loads[1], w);
	print_busy(o0, o1);
	printf(" files=%llu mem_mb=%llu segments=%llu return_ms=%.1f gone_ms=%.1f\n",
	       (unsigned long long) held.files_max, (unsigned long long) (held.mem_max >> 20),
	       (unsigned long long) files_before, (double) returned / 1000.0, (double) gone / 1000.0);
	fflush(stdout);
	return 0;
}

static int topic_version(rrc_conn_t *c, const char *name, uint32_t *version)
{
	rrc_topic_list_t *list = NULL;

	CHECK(rrc_topic_list(c, name, &list) == RRC_OK);

	int ok = rrc_topic_list_count(list) == 1;

	if (ok) {
		*version = rrc_topic_list_at(list, 0)->settings_version;
	}

	rrc_topic_list_free(list);
	CHECK(ok);
	return 0;
}

static int run_detach(rrc_conn_t *c, uint64_t size, uint32_t round, uint64_t *id_next)
{
	char name[32];
	char gdir[400];
	char tdir[512];
	uint32_t version = 0;
	uint64_t seg = size / ((uint64_t) opt.partitions * opt.files);

	seg = seg < cfg.global.segment_bytes_min ? cfg.global.segment_bytes_min : seg;
	snprintf(name, sizeof(name), "r%llu.%u", (unsigned long long) (size >> 20), round);
	CHECK(create_topic(c, name, "g1", 0, opt.partitions, seg, NULL) == 0);
	CHECK(fill(c, name, size, id_next) == 0);
	CHECK(group_dir(name, gdir, sizeof(gdir)) == 0);
	CHECK(join(tdir, sizeof(tdir), gdir, name));

	uint64_t files_before = segments(tdir);

	bool quiet = false;
	uint64_t settled_ms = settle(&quiet);
	held_t base = {0};
	uint32_t w = 0;

	CHECK(busy_begin(c, "d", size, round, id_next) == 0);
	held_sample(&base);

	atomic_store_explicit(&busy_backlog_max, 0, memory_order_relaxed);

	busy_mark_t b0 = busy_mark();

	base_window(&w);

	busy_mark_t b1 = busy_mark();

	print_head("detach", size, round, "window=base");
	print_ticks();
	print_latency(&loads[0], w);
	print_latency(&loads[1], w);
	print_busy(b0, b1);
	printf(" files=%llu mem_mb=%llu settled_ms=%llu quiet=%d\n",
	       (unsigned long long) base.files_max, (unsigned long long) (base.mem_max >> 20),
	       (unsigned long long) settled_ms, (int) quiet);

	rrc_topic_change_t *change = NULL;
	const rrc_topic_alter_info_t *info = NULL;
	held_t held = {0};

	CHECK(topic_version(c, name, &version) == 0);
	CHECK(rrc_topic_change_new(&change) == RRC_OK);
	CHECK(rrc_topic_change_set_expected_version(change, version) == RRC_OK);
	CHECK(rrc_topic_change_set_retention_ms(change, 1000) == RRC_OK);
	w = ++window_next;
	reset_ticks();
	atomic_store(&window, w);
	set_phase(PHASE_ON);

	atomic_store_explicit(&busy_backlog_max, 0, memory_order_relaxed);

	busy_mark_t o0 = busy_mark();
	uint64_t start = now_us();
	rrc_status_t st = rrc_topic_alter(c, name, change, 0, 1, &info);

	rrc_topic_change_free(change);
	CHECK(st == RRC_OK);

	uint64_t first = 0;
	uint64_t left = files_before;
	uint64_t end = now_ms() + GONE_WAIT_MS;

	/* The retention pass keeps the open segment of each partition. */
	while (left > opt.partitions) {
		held_sample(&held);
		CHECK(now_ms() < end);
		sleep_us(POLL_MS * 1000u);
		left = segments(tdir);
		first = first == 0 && left < files_before ? now_us() - start : first;
	}

	uint64_t cut = now_us() - start;

	sleep_us(opt.tail_ms * 1000u);

	busy_mark_t o1 = busy_mark();

	set_phase(PHASE_IDLE);
	atomic_store(&window, 0);
	CHECK(busy_end() == 0);
	print_head("detach", size, round, "window=op");
	print_ticks();
	print_latency(&loads[0], w);
	print_latency(&loads[1], w);
	print_busy(o0, o1);
	printf(" files=%llu mem_mb=%llu segments=%llu first_ms=%.1f cut_ms=%.1f\n",
	       (unsigned long long) held.files_max, (unsigned long long) (held.mem_max >> 20),
	       (unsigned long long) files_before, (double) first / 1000.0, (double) cut / 1000.0);
	fflush(stdout);

	CHECK(drop_topic(NULL, name) == 0);
	return 0;
}

static int grant_publish(rrc_conn_t *c)
{
	rrc_acl_list_t *list = NULL;
	rrc_acl_batch_t *batch = NULL;
	const rrc_acl_changed_t *changed = NULL;
	uint64_t version = 0;

	CHECK(rrc_acl_list(c, NULL, &list, &version) == RRC_OK);
	rrc_acl_list_free(list);
	CHECK(rrc_acl_batch_new(&batch) == RRC_OK);

	rrc_status_t st = rrc_acl_batch_add(batch, RRC_ACL_ADD, ADMIN, "*", RRC_ACL_PUBLISH);

	st = st == RRC_OK ? rrc_acl_change(c, version, batch, &changed) : st;
	rrc_acl_batch_free(batch);
	CHECK(st == RRC_OK);
	return 0;
}

typedef int (*round_fn)(rrc_conn_t *c, uint64_t size, uint32_t round, uint64_t *id_next);

/* A round on its own connection: a stalled round leaves an older one silent until it is cut. */
static int run_round(round_fn run, uint64_t size, uint32_t round, uint64_t *id_next)
{
	rrc_conn_t *c = NULL;

	CHECK(open_conn(&c) == 0);

	int rc = run(c, size, round, id_next);

	rrc_close(c);
	return rc;
}

static int drive(void)
{
	rrc_conn_t *c = NULL;
	uint64_t id_next = 1;
	int rc = 0;

	CHECK(open_conn(&c) == 0);
	CHECK(grant_publish(c) == 0);
	CHECK(create_topic(c, "b", "g1", 1, 1, 0, NULL) == 0);
	CHECK(create_topic(c, "c", "g2", 1, 1, 0, NULL) == 0);
	CHECK(publish_ready(c, "b", 4, id_next++) == 0);
	CHECK(publish_ready(c, "c", 4, id_next++) == 0);

	for (size_t i = 0; i < 2; i++) {
		CHECK(rr_thread_create(&loads[i].thread, load_main, &loads[i]) == RR_OK);
	}

	rr_thread_t busy = {0};

	CHECK(!opt.busy || rr_thread_create(&busy, busy_main, NULL) == RR_OK);

	for (size_t s = 0; s < opt.size_count && rc == 0; s++) {
		for (uint32_t r = 1; r <= opt.rounds && rc == 0; r++) {
			rc = opt.drop ? run_round(run_drop, opt.sizes[s], r, &id_next) : 0;
			rc = rc == 0 && opt.detach ? run_round(run_detach, opt.sizes[s], r, &id_next) : rc;
		}
	}

	atomic_store(&stop_load, true);
	atomic_store(&stop_busy, true);

	if (opt.busy) {
		CHECK(rr_thread_join(&busy, NULL) == RR_OK);
		rc = rc != 0 ? rc : busy_rc;
	}

	for (size_t i = 0; i < 2; i++) {
		CHECK(rr_thread_join(&loads[i].thread, NULL) == RR_OK);
		rc = rc != 0 ? rc : loads[i].rc;
		printf("load %s failed=%llu\n", loads[i].topic,
		       (unsigned long long) atomic_load(&loads[i].failed));
	}

	rrc_close(c);
	return rc;
}

static void *drive_main(void *arg)
{
	int *rc = arg;

	*rc = drive();
	atomic_store(&stop_ticking, true);
	return NULL;
}

static int run(void)
{
	rrt_ca_t ca;
	int rc = 1;

	if (opt.txlog_root != NULL) {
		CHECK(join(txlog_dir, sizeof(txlog_dir), opt.txlog_root, TXLOG_NAME));
		rm_tree(txlog_dir);
	} else {
		snprintf(txlog_dir, sizeof(txlog_dir), ROOT "/n1/txlog");
	}

	rm_tree(ROOT);
	CHECK(rr_dir_create(ROOT) == RR_OK);
	CHECK(rr_dir_create(ROOT "/n1") == RR_OK);
	CHECK(rrt_ca_create(&ca, "rr bench drop ca") == 0);
	port = rrt_port_reserve();

	if (port != 0 && rrt_ca_write(&ca, ROOT "/ca.crt") == 0 &&
	    rrt_issue(&ca, ADMIN, ROOT "/admin.crt", ROOT "/admin.key") == 0) {
		rc = make_config(&ca);
	}

	rrt_ca_free(&ca);
	CHECK(rc == 0);

	for (size_t i = 0; i < 2; i++) {
		loads[i].samples = rr_alloc(RR_MEM_MISC, LATENCY_MAX * sizeof(sample_t));
		CHECK(loads[i].samples != NULL);
	}

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);

	rr_thread_t driver;
	int drive_rc = 1;

	CHECK(rr_thread_create(&driver, drive_main, &drive_rc) == RR_OK);

	int tick_rc = 0;

	while (!atomic_load(&stop_ticking) && tick_rc == 0) {
		tick_rc = tick();
	}

	if (tick_rc != 0) {
		atomic_store(&stop_ticking, true);
		atomic_store(&stop_load, true);
		rr_server_stop(srv);
	}

	CHECK(rr_thread_join(&driver, NULL) == RR_OK);
	rr_server_destroy(srv);

	for (size_t i = 0; i < 2; i++) {
		rr_free(loads[i].samples);
	}

	if (getenv("RR_TEST_KEEP") == NULL) {
		rm_tree(ROOT);
		rm_tree(txlog_dir);
	}

	CHECK(tick_rc == 0 && drive_rc == 0);
	return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
	char *end = NULL;
	unsigned long long v = strtoull(s, &end, 10);

	if (*s < '0' || *s > '9') {
		return -1;
	}

	if (*end == 'M' && end[1] == '\0') {
		v <<= 20;
	} else if (*end == 'G' && end[1] == '\0') {
		v <<= 30;
	} else if (*end != '\0') {
		return -1;
	}

	*out = v;
	return 0;
}

static int parse_u32(const char *s, uint32_t *out, uint32_t lo, uint32_t hi)
{
	uint64_t v = 0;

	if (parse_u64(s, &v) != 0 || v < lo || v > hi) {
		return -1;
	}

	*out = (uint32_t) v;
	return 0;
}

static int parse_sizes(const char *s)
{
	char buf[128];
	int bad = 0;

	snprintf(buf, sizeof(buf), "%s", s);
	opt.size_count = 0;

	for (char *p = strtok(buf, ","); p != NULL && !bad; p = strtok(NULL, ",")) {
		bad = opt.size_count == SIZES_MAX || parse_u64(p, &opt.sizes[opt.size_count]) != 0 ||
		      opt.sizes[opt.size_count] < (1u << 20);
		opt.size_count++;
	}

	return bad || opt.size_count == 0 ? -1 : 0;
}

static void usage(void)
{
	fprintf(
	    stderr,
	    "usage: bench_drop [--sizes=LIST] [--writers=N] [--partitions=N] [--files=N]\n"
	    "                  [--rate=N] [--base-ms=N] [--tail-ms=N] [--rounds=N] [--only=OP]\n"
	    "                  [--busy] [--txlog-dir=PATH]\n"
	    "  --sizes=LIST     bytes of the dropped topic, with M or G, separated by commas\n"
	    "                   (default 64M,1G,8G)\n"
	    "  --writers=N      writer_threads, 1 to 64 (default 2)\n"
	    "  --partitions=N   partitions of the dropped topic, 1 to 1024 (default 64)\n"
	    "  --files=N        segment files per partition the size is cut into (default 16)\n"
	    "  --rate=N         publishes per second to each load topic, 1 to 10000 (default 500)\n"
	    "  --base-ms=N      the window without an operation (default 5000)\n"
	    "  --tail-ms=N      the window kept after the files are gone (default 2000)\n"
	    "  --rounds=N       rounds per size (default 1)\n"
	    "  --only=OP        drop or detach (default both)\n"
	    "  --busy           keep a topic of the dropped topic's group publishing at full speed\n"
	    "                   during the windows, so its writers have queued runs\n"
	    "  --txlog-dir=PATH put the log in PATH/" TXLOG_NAME " (made and removed here),\n"
	    "                   for a log on another disk than the segment files\n");
}

int main(int argc, char **argv)
{
	for (int a = 1; a < argc; a++) {
		const char *arg = argv[a];
		int bad = 0;

		if (strncmp(arg, "--sizes=", 8) == 0) {
			bad = parse_sizes(arg + 8);
		} else if (strncmp(arg, "--writers=", 10) == 0) {
			bad = parse_u32(arg + 10, &opt.writers, 1, 64);
		} else if (strncmp(arg, "--partitions=", 13) == 0) {
			bad = parse_u32(arg + 13, &opt.partitions, 1, 1024);
		} else if (strncmp(arg, "--files=", 8) == 0) {
			bad = parse_u32(arg + 8, &opt.files, 1, 1024);
		} else if (strncmp(arg, "--rate=", 7) == 0) {
			bad = parse_u32(arg + 7, &opt.rate, 1, 10000);
		} else if (strncmp(arg, "--base-ms=", 10) == 0) {
			bad = parse_u64(arg + 10, &opt.base_ms) != 0 || opt.base_ms == 0;
		} else if (strncmp(arg, "--tail-ms=", 10) == 0) {
			bad = parse_u64(arg + 10, &opt.tail_ms);
		} else if (strncmp(arg, "--rounds=", 9) == 0) {
			bad = parse_u32(arg + 9, &opt.rounds, 1, 100);
		} else if (strcmp(arg, "--only=drop") == 0) {
			opt.detach = false;
		} else if (strcmp(arg, "--only=detach") == 0) {
			opt.drop = false;
		} else if (strcmp(arg, "--busy") == 0) {
			opt.busy = true;
		} else if (strncmp(arg, "--txlog-dir=", 12) == 0) {
			opt.txlog_root = arg + 12;
			bad = *opt.txlog_root == '\0';
		} else {
			bad = 1;
		}

		if (bad) {
			usage();
			return 2;
		}
	}

#ifdef RR_TEST_HOOKS
	fprintf(stderr, "bench_drop: built with RR_TEST_HOOKS, where the ticking thread writes the "
	                "queued runs; build it with -DRR_TEST_HOOKS=OFF\n");
	return 1;
#endif

	rr_log_set_level(RR_LOG_ERROR);
	printf("1 standalone node in this process, ticked on one thread, encryption off, "
	       "writer_threads %u, "
	       "%u partitions, %u files per partition, %u publishes/s of %u bytes to b (same group) "
	       "and c (other group).\n",
	       opt.writers, opt.partitions, opt.files, opt.rate, LOAD_BYTES);
	fflush(stdout);
	return run();
}
