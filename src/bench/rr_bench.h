/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_BENCH_TOOL_H
#define RR_BENCH_TOOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/config/config.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/status.h"
#include "ratchet/format/record.h"
#include "ratchet/platform/io_stats.h"
#include "ratchet/platform/sysinfo.h"
#include "ratchet/server/server.h"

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

/* What replicate adds to a report. Zero for the other commands. */
typedef struct bench_repl_report {
	uint64_t frames; /* node-connection frames sent, fragments included */
	uint64_t frame_bytes;
	uint64_t fragments;
	uint64_t queue_peak;   /* the most bytes one send queue held since the process started */
	uint64_t bench_cpu_us; /* the thread that ticks every node, its spin included */
	uint64_t commits;      /* transactions timed from the propose until the leader applied it */
	uint64_t commit_total_us;
	uint64_t commit_max_us;
	uint64_t threads_max; /* of the process while the run went on */
	uint64_t ctx_voluntary;
	uint64_t ctx_involuntary;
} bench_repl_report_t;

/* What connect adds to a report. Zero for the other commands. */
typedef struct bench_conn_report {
	uint64_t connections; /* threads, each with one connection at a time */
	uint64_t attempts;    /* connects started */
	uint64_t errors;      /* connects that failed */
	uint64_t held;        /* with --hold: connections open together until the end */
} bench_conn_report_t;

/* What publish adds to a report. Zero for the other commands. */
typedef struct bench_pub_report {
	uint64_t connections;  /* threads, each with one connection */
	uint64_t requests;     /* publishes, or transactions with --txn, sent */
	uint64_t errors;       /* requests that failed or got no reply */
	uint64_t conflicts;    /* messages whose id the topic already held: none in a sound run */
	uint64_t redirects;    /* REDIRECT replies after the start: the leader moved */
	uint64_t window_full;  /* sends that waited because --inflight requests had no reply */
	uint64_t drain_us;     /* with --ack=none: the longest closing publish, send to reply */
	uint64_t batch;        /* messages per request */
	uint64_t txn;          /* 1 with --txn */
	uint64_t ack_none;     /* 1 with --ack=none */
	uint64_t message_size; /* bytes of each value */
	uint64_t library;      /* 1 with --client=library; "client" in the record */
} bench_pub_report_t;

/* What consume adds to a report. Zero for the other commands. */
typedef struct bench_cons_report {
	uint64_t connections; /* threads, each with one consumer of its own subscription name */
	uint64_t ack_every;   /* messages received before an acknowledgment, at a batch end */
	uint64_t batch_max;   /* messages per batch asked of the server; 0: its default */
	uint64_t batch_bytes; /* bytes per batch asked of the server; 0: its default */
	uint64_t batches;
	uint64_t acks;
	uint64_t value_bytes;
	uint64_t backlog;     /* messages committed before the run started: not timed */
	uint64_t sources;     /* publish connections seen, the most of any one consumer */
	uint64_t redelivered; /* messages the server flagged as sent before */
	/* Each count below fails the run. */
	uint64_t topic_gaps;    /* topic sequences skipped */
	uint64_t topic_repeats; /* messages at or below the topic sequence before them */
	uint64_t time_back;     /* messages committed before the message before them */
	uint64_t txn_breaks;    /* a transaction that starts before the one before it ended */
	uint64_t foreign;       /* values without the publish header, or an id that does not match */
	uint64_t source_gaps;   /* sequences of a publish connection skipped */
	uint64_t source_back;   /* messages at or below the sequence of their connection before */
	uint64_t sources_full;  /* messages of a publish connection the source table had no room for */
	uint64_t ended;         /* consumers whose subscription the server ended */
	uint64_t lost;          /* consumers whose connection failed */
	uint64_t stalls;        /* consumers that got no message for --idle before their count */
} bench_cons_report_t;

/* Below BENCH_HIST_LINEAR us each value has its own bucket; each power of two above has 128. */
#define BENCH_HIST_SUB_BITS 7u
#define BENCH_HIST_LINEAR (2u << BENCH_HIST_SUB_BITS)
#define BENCH_HIST_TOP_BITS 26u
#define BENCH_HIST_TOP (UINT64_C(1) << BENCH_HIST_TOP_BITS)
#define BENCH_HIST_BUCKETS                                                                         \
	(BENCH_HIST_LINEAR +                                                                           \
	 (BENCH_HIST_TOP_BITS - BENCH_HIST_SUB_BITS - 1u) * (1u << BENCH_HIST_SUB_BITS))

_Static_assert(BENCH_HIST_BUCKETS == 2560u, "256 single buckets and 18 ranges of 128");

/* Latencies in us. A bucket is at most 1/128 of its lower bound wide. */
typedef struct bench_hist {
	uint64_t count; /* every value, the overflow included */
	uint64_t min;
	uint64_t max;
	uint64_t sum;
	uint64_t overflow; /* values of BENCH_HIST_TOP or more: they are in no bucket */
	uint64_t buckets[BENCH_HIST_BUCKETS];
} bench_hist_t;

void bench_hist_record(bench_hist_t *h, uint64_t us);

/* The bucket of a value below BENCH_HIST_TOP, and the lowest value of a bucket. */
uint32_t bench_hist_index(uint64_t us);
uint64_t bench_hist_lower(uint32_t index);

/* Add b to a. RR_ERR_LIMIT, and a unchanged, when a sum does not fit in 64 bits. */
rr_status_t bench_hist_add(bench_hist_t *a, const bench_hist_t *b);

/*
 * The value at or below which ppm parts per million of the values lie: the lower bound of its
 * bucket, never below min. max for 1,000,000 or a rank in the overflow, 0 when there is no value.
 */
uint64_t bench_hist_percentile(const bench_hist_t *h, uint32_t ppm);

/* Latency lines of one interval each, as JSON, while a run goes on. */
typedef struct bench_interval {
	FILE *out;         /* NULL: no lines */
	uint64_t every_us; /* above 0 when out is set */
	uint64_t start_us;
	uint64_t due_us;
	uint64_t errors;   /* of the interval that runs */
	bench_hist_t hist; /* of the interval that runs */
} bench_interval_t;

#define BENCH_INTERVAL_MIN_MS 100u
#define BENCH_INTERVAL_MAX_MS (3600u * 1000u)

void bench_interval_start(bench_interval_t *iv, FILE *out, uint64_t every_us, uint64_t now_us);

/* One line when an interval ended by now_us. */
void bench_interval_tick(bench_interval_t *iv, uint64_t now_us);

/* The line of the last interval, when it holds a value or an error. */
void bench_interval_end(bench_interval_t *iv, uint64_t now_us);

/* Count a failed operation in the interval that runs. */
void bench_interval_error(bench_interval_t *iv);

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
	bench_repl_report_t repl;
	bench_conn_report_t conn;
	bench_pub_report_t pub;
	bench_cons_report_t cons;
	/* Of each transaction, connect or publish request, or of each consumed message from commit. */
	bench_hist_t latency;
	bench_hist_t e2e;      /* consume: of each message, from the planned send time of its publish */
	uint64_t cold_entries; /* apply --cold=on: entries the store read from the log */
	uint64_t cold_episodes; /* apply --cold=on: times the store began to read from the log */
} bench_report_t;

void bench_report_add(bench_report_t *r, const bench_sample_t *before, const bench_sample_t *after);

/* Record the latency of one transaction in the report and, when lines are on, in the interval. */
void bench_report_latency(bench_report_t *r, bench_interval_t *iv, uint64_t us);

/* The totals and the amounts per message. Timings are marked as such: they vary between runs. */
void bench_report_print(FILE *out, const char *name, const bench_report_t *r);

typedef struct bench_commit {
	const char *dir; /* work folder: missing or empty */
	uint64_t count;  /* messages */
	uint64_t seed;
	uint64_t interval_us; /* 0: no interval lines */
	FILE *interval_out;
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
	const char *dir;  /* work folder: missing or empty */
	uint64_t count;   /* messages; 0 means all of the fixture */
	uint32_t writers; /* writer threads of the apply; 0 writes on the apply thread */
	bool store;       /* the store half of the apply runs on its own thread */
	bool cold;        /* a store thread that reads every entry from the log again */
} bench_apply_t;

/*
 * Apply the COMMIT entries of the fixture's log to new segments in dir, one per partition, then
 * sync them. Only the apply step and the final sync are measured, not the reads of the log.
 */
rr_status_t bench_apply_run(const bench_apply_t *a, bench_report_t *r);

#define BENCH_NODES_MIN 3u
#define BENCH_NODES_MAX 5u
#define BENCH_INFLIGHT_MAX 256u

/* The identity of the admin certificate that founds the cluster. tools/bench_certs.sh makes it. */
#define BENCH_ADMIN_ID "spiffe://rr-bench.test/admin"

/*
 * certs holds nodes-ca.pem, clients-ca.pem, admin.crt and admin.key, and node-PORT.crt and
 * node-PORT.key for each port, as tools/bench_certs.sh makes them.
 */
typedef struct bench_replicate {
	const char *dir;   /* work folder: missing or empty */
	const char *certs; /* certificate folder */
	uint16_t ports[BENCH_NODES_MAX];
	uint32_t followers; /* the cluster has 1 + followers nodes */
	uint64_t count;     /* messages */
	uint64_t seed;
	uint32_t message_bytes;
	uint32_t batch;
	uint32_t inflight;             /* transactions proposed and not yet applied on the leader */
	uint64_t max_inflight_appends; /* cluster setting; 0 keeps its default */
	uint64_t max_frame_bytes;      /* cluster setting; 0 keeps its default */
	uint64_t interval_us;          /* 0: no interval lines */
	FILE *interval_out;
} bench_replicate_t;

void bench_replicate_defaults(bench_replicate_t *c);

/* Prints the first bad value to stderr and returns RR_ERR_INVALID. */
rr_status_t bench_replicate_check(const bench_replicate_t *c);

/* The nodes of a cluster in this process. The bench thread owns it and ticks every node. */
typedef struct bench_cluster {
	rr_config_t cfgs[BENCH_NODES_MAX];
	rr_server_t *srv[BENCH_NODES_MAX];
	uint64_t founded_us[BENCH_NODES_MAX]; /* when a node said it was founded, 0 before */
	uint32_t nodes;
	uint32_t voters; /* the first voters nodes; the others are learners */
	char admin_cert[RR_PATH_MAX];
	char admin_key[RR_PATH_MAX];
	char node_ca[RR_PATH_MAX];
} bench_cluster_t;

/*
 * Make the work folder, start every node, found the cluster and create the topic of the run in the
 * default group. Prints the reason of a failure. Stop the cluster even when this fails.
 */
rr_status_t bench_cluster_start(bench_cluster_t *cl, const bench_replicate_t *c,
                                uint32_t *topic_id);

/* Tick every node once. A founded node is created again after a grace. */
rr_status_t bench_cluster_tick(bench_cluster_t *cl);

/* The node that leads the group, or -1. */
int bench_cluster_leader(const bench_cluster_t *cl, uint32_t group_id);

void bench_cluster_stop(bench_cluster_t *cl);

/* Where a run ended. */
typedef struct bench_replicate_end {
	uint64_t last_index;  /* of the default group, after the last commit */
	uint64_t applied_min; /* the lowest applied index of the default group over every node */
	uint32_t voters;
	uint32_t learners;
} bench_replicate_end_t;

/*
 * Found a cluster of 1 + c->followers nodes in this process, all ticked on the calling thread,
 * commit c->count messages on the leader of the default group and tick until every node applied
 * the last one. RR_ERR_TIMEOUT when a node stops making progress. Prints the reason of a failure.
 */
rr_status_t bench_replicate_run(const bench_replicate_t *c, bench_report_t *r,
                                bench_replicate_end_t *end);

/* A guess: one thread per connection, so more threads than this belong in several processes. */
#define BENCH_CONNECTIONS_MAX 1024u
/* A guess: far above the connects per second that one host can make. */
#define BENCH_RATE_MAX 1000000u
/* A guess: the longest soak run planned is a day. */
#define BENCH_DURATION_MAX_MS (24u * 3600u * 1000u)

/* The node and the TLS files of a client run, from which the run builds its rrc_options_t. */
typedef struct bench_node {
	const char *host;
	const char *cert_file;
	const char *key_file;
	const char *ca_file;
	const char *server_id; /* NULL checks only the chain */
	uint32_t timeout_ms;   /* 0 means the library's default */
	uint16_t port;
} bench_node_t;

/* An options object for n: RR_ERR_NOMEM, or RR_ERR_INVALID for a value the library refuses. */
rr_status_t bench_node_options(const bench_node_t *n, rrc_options_t **out);

/*
 * Connect to one node and close again, or hold the connections. The latency of a connect is the
 * time of rrc_connect: the client's TLS setup, the handshake and the hello. With a rate it counts
 * from the planned start, so a connect that starts late shows the delay.
 */
typedef struct bench_connect {
	bench_node_t conn;    /* the node and the TLS files */
	uint32_t connections; /* threads, each with one connection at a time */
	uint64_t rate;        /* connects per second over every thread; 0: each thread at once again */
	uint64_t count;       /* connects in all; 0 when the run has a duration */
	uint64_t duration_us; /* 0 when the run has a count */
	bool hold;            /* each thread opens one connection and keeps it for duration_us */
	uint64_t interval_us; /* 0: no interval lines */
	FILE *interval_out;
} bench_connect_t;

void bench_connect_defaults(bench_connect_t *c);

/* Prints the first bad value to stderr and returns RR_ERR_INVALID. */
rr_status_t bench_connect_check(const bench_connect_t *c);

typedef struct bench_connect_run bench_connect_run_t;

/*
 * Start the threads of a run. The caller then calls bench_connect_poll until it returns true, and
 * may tick servers of this process in between, then bench_connect_finish. RR_ERR_NOMEM, or the
 * status of a thread that did not start; the threads that started are stopped and joined.
 */
rr_status_t bench_connect_start(const bench_connect_t *c, bench_connect_run_t **out);

/* Writes the interval lines that are due. True when every thread ended. */
bool bench_connect_poll(bench_connect_run_t *run);

/* Join the threads, fill r and free the run. */
rr_status_t bench_connect_finish(bench_connect_run_t *run, bench_report_t *r);

/* The value of a publish starts with this header, so that a consumer can check every message. */
#define BENCH_PUB_MARKER "RRB1"
#define BENCH_PUB_HEADER_BYTES 32u
/* RR_NET_PUBLISH_COUNT_MAX: the most messages one PUBLISH frame carries. */
#define BENCH_PUB_BATCH_MAX 512u
#define BENCH_PUB_INFLIGHT_MAX 256u
/* A guess: far above what one host sends. */
#define BENCH_PUB_RATE_MAX 100000000u
/* A guess: the send buffers of every connection together, one frame each. */
#define BENCH_PUB_SEND_MEM_MAX (UINT64_C(1) << 30)
/* The sequence of a connection takes 6 bytes of the message id. */
#define BENCH_PUB_SEQ_MAX (UINT64_C(1) << 48)

/*
 * Publish to one topic over client connections, one thread each, sending without waiting for the
 * replies. The latency of a request counts from its planned send time to its reply: PUBLISH_OK, or
 * COMMIT_OK with txn. The server reads the next request of a connection only after it answered the
 * one before, so a rate above what one connection commits queues and shows as latency.
 */
typedef struct bench_publish {
	bench_node_t conn;    /* the node and the TLS files */
	const char *topic;    /* must exist */
	uint32_t connections; /* threads, each with one connection */
	uint64_t rate;        /* messages per second over every connection; 0: closed loop */
	uint32_t inflight;    /* requests of a connection that await a reply */
	uint64_t count;       /* messages in all, rounded up to whole requests; 0 with a duration */
	uint64_t duration_us; /* 0 when the run has a count */
	uint32_t message_bytes;
	uint32_t batch; /* messages per request; above 1 only with txn */
	bool txn;       /* BEGIN, PUBLISH, COMMIT for each request */
	bool ack_none;  /* no reply for each publish; a closing publish with a reply */
	bool library;   /* through rrc_publish_send and rrc_publish_poll, not frames of its own */
	uint64_t seed;
	uint64_t run_id;      /* in every message id; 0: random at the start */
	uint64_t interval_us; /* 0: no interval lines */
	FILE *interval_out;
} bench_publish_t;

void bench_publish_defaults(bench_publish_t *c);

/* RR_ERR_INVALID, with the reason on stderr, when the options do not go together. */
rr_status_t bench_publish_check(const bench_publish_t *c);

typedef struct bench_publish_run bench_publish_run_t;

/*
 * Connect every thread and find the leader of the topic. The caller then calls bench_publish_poll
 * until it returns true, and may tick servers of this process in between, then
 * bench_publish_finish. A connection that fails at the start fails the run.
 */
rr_status_t bench_publish_start(const bench_publish_t *c, bench_publish_run_t **out);

/* Writes the interval lines that are due. True when every thread ended. */
bool bench_publish_poll(bench_publish_run_t *run);

/* Joins the threads, fills r and frees run. */
rr_status_t bench_publish_finish(bench_publish_run_t *run, bench_report_t *r);

/* A guess: 4 publish processes of BENCH_CONNECTIONS_MAX connections each. */
#define BENCH_CONS_SOURCES_MAX 4096u
/* A guess: far above the server's default window of 1000 unacknowledged messages. */
#define BENCH_CONS_ACK_EVERY_MAX 65536u
#define BENCH_CONS_IDLE_MIN_MS 100u
#define BENCH_CONS_IDLE_MAX_MS (3600u * 1000u)
/* RRC_SUB_NAME_MAX less "-1023", the index of the last consumer. */
#define BENCH_CONS_PREFIX_MAX 122u

/* One publish connection: the run id and connection of the publish header. */
typedef struct bench_source {
	uint64_t run_id;
	uint64_t next_seq; /* the sequence expected of its next message */
	uint32_t conn;
	bool used;
} bench_source_t;

/* The checks of one consumer, which owns it. */
typedef struct bench_cons_check {
	bench_cons_report_t counts; /* the counts of the checks; the rest stays 0 */
	bench_source_t *sources;    /* BENCH_CONS_SOURCES_MAX slots */
	uint32_t source_count;
	uint64_t last_seq;
	uint64_t last_commit_us;
	bool any;    /* a message came: last_seq and last_commit_us hold */
	bool in_txn; /* the message before did not end its transaction */
} bench_cons_check_t;

/* RR_ERR_NOMEM when the source table cannot be allocated. */
rr_status_t bench_cons_check_init(bench_cons_check_t *k);

void bench_cons_check_free(bench_cons_check_t *k);

/*
 * Check one message against the ones before it and count what is wrong. Returns true, with the
 * planned send time of its publish in *planned_wall_us, when the value holds a sound header.
 */
bool bench_cons_check_message(bench_cons_check_t *k, const rrc_message_t *m,
                              uint64_t *planned_wall_us);

/* The sum of the counts that fail a run. */
uint64_t bench_cons_failures(const bench_cons_report_t *c);

/*
 * Consume a topic with one thread per consumer, each under a subscription name of its own, so
 * every consumer reads the whole topic from the first message the topic keeps. A message committed
 * after the start is timed from its commit (latency) and from its planned send (e2e); one
 * committed before is backlog. Each message is checked; bench_cons_failures counts what failed.
 */
typedef struct bench_consume {
	bench_node_t conn;    /* the node and the TLS files */
	const char *topic;    /* must exist */
	const char *prefix;   /* subscription names are prefix-i; NULL: rr_bench-<run id>-i */
	uint32_t connections; /* threads, each with one consumer */
	uint64_t count;       /* messages per consumer; 0 with a duration */
	uint64_t duration_us; /* 0 when the run has a count */
	uint32_t ack_every;   /* acknowledge at the end of a batch once this many came unacked */
	uint32_t batch_max;   /* 0: the server default */
	uint32_t batch_bytes; /* 0: the server default */
	uint64_t idle_us;     /* with a count, a consumer that gets nothing this long fails */
	uint64_t run_id;      /* in the default names; 0: random at the start */
	uint64_t interval_us; /* 0: no interval lines */
	FILE *interval_out;
} bench_consume_t;

void bench_consume_defaults(bench_consume_t *c);

/* RR_ERR_INVALID, with the reason on stderr, when the options do not go together. */
rr_status_t bench_consume_check(const bench_consume_t *c);

typedef struct bench_consume_run bench_consume_run_t;

/*
 * Open every consumer. The caller then calls bench_consume_poll until it returns true, and may
 * tick servers of this process in between, then bench_consume_finish. A consumer that cannot
 * open fails the run.
 */
rr_status_t bench_consume_start(const bench_consume_t *c, bench_consume_run_t **out);

/* Writes the interval lines that are due. True when every thread ended. */
bool bench_consume_poll(bench_consume_run_t *run);

/* Joins the threads, fills r and frees run. */
rr_status_t bench_consume_finish(bench_consume_run_t *run, bench_report_t *r);

/* a / b <= c / d, exactly, with no rounding. b and d are above 0. */
bool bench_frac_le(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* Digits with an optional point and at most decimals_max decimals, as num / scale. */
rr_status_t bench_decimal_parse(const char *s, unsigned decimals_max, uint64_t *num,
                                uint64_t *scale);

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
/* A full histogram takes 2,560 bucket pairs of at most 33 bytes: 84.5 KB. A record has two. */
#define BENCH_RECORD_MAX (256u * 1024u)
#define BENCH_ARGS_MAX (8u * 1024u)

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
	char args[BENCH_ARGS_MAX];
	uint64_t merged; /* runs the record holds: 1 for a plain run */
} bench_record_t;

/* Write a record that holds rec's facts and report as they are, with these budgets. */
rr_status_t bench_record_save(const char *path, const bench_record_t *rec,
                              const bench_budget_t *budgets, size_t budget_count);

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
	BENCH_METRIC_FRAMES,
	BENCH_METRIC_FRAME_BYTES,
	BENCH_METRIC_FRAGMENTS,
	BENCH_METRIC_REST_CPU,
	BENCH_METRIC_QUEUE_PEAK,
	BENCH_METRIC_COMMIT_MEAN,
	BENCH_METRIC_COMMIT_MAX,
	BENCH_METRIC_P50,
	BENCH_METRIC_P99,
	BENCH_METRIC_P999,
	BENCH_METRIC_LATENCY_MAX,
	BENCH_METRIC_COUNT
} bench_metric_t;

const char *bench_metric_name(int metric);

/* True for a metric that is a value of the whole run, not a sum: compare does not divide it. */
bool bench_metric_per_run(int metric);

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

#define BENCH_MERGE_MAX 64u

/*
 * RR_ERR_INVALID when next cannot join the runs of first: another command, git, build, compiler,
 * sanitizers, durability, platform or machine, a replicate run, or a latency overflow. Prints the
 * key and both values to err.
 */
rr_status_t bench_merge_check(const bench_record_t *first, const bench_record_t *next, FILE *err);

/*
 * Add next to acc as a run that went on at the same time: counts, CPU and latencies add up, the
 * elapsed time is the longer one. RR_ERR_LIMIT, and acc unchanged, when a sum passes 64 bits.
 */
rr_status_t bench_merge_add(bench_record_t *acc, const bench_record_t *next);

/* argv[0] is the name of the subcommand. Each returns a CLI_EXIT_* code. */
int bench_make_fixture(int argc, char **argv);
int bench_commit(int argc, char **argv);
int bench_apply(int argc, char **argv);
int bench_replicate(int argc, char **argv);
int bench_connect(int argc, char **argv);
int bench_publish(int argc, char **argv);
int bench_consume(int argc, char **argv);
int bench_compare(int argc, char **argv);
int bench_merge(int argc, char **argv);

#endif
