/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cli_common.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
#include "rr_bench.h"

enum {
	OPT_BATCH = CLI_OPT_FIRST_FREE,
	OPT_ENCRYPTION,
	OPT_FSYNC,
	OPT_BUDGET,
	OPT_METRIC,
	OPT_THRESHOLD,
	OPT_DATA_SIZE,
	OPT_PARTITIONS,
	OPT_SEGMENT_SIZE,
	OPT_CERTS,
	OPT_PORTS,
	OPT_FOLLOWERS,
	OPT_INFLIGHT,
	OPT_MAX_INFLIGHT_APPENDS,
	OPT_MAX_FRAME_BYTES,
	OPT_INTERVAL,
	OPT_CONNECTIONS,
	OPT_RATE,
	OPT_DURATION,
	OPT_HOLD,
	OPT_TOPIC,
	OPT_TXN,
	OPT_ACK,
	OPT_SUBSCRIPTION,
	OPT_ACK_EVERY,
	OPT_BATCH_MAX,
	OPT_BATCH_BYTES,
	OPT_IDLE,
	OPT_WRITERS,
	OPT_STORE,
	OPT_COLD,
	OPT_CLIENT
};

/* The options that every measured command takes. */
typedef struct run_opts {
	const char *output;
	const bench_profile_t *profile;
	bench_budget_t budgets[BENCH_BUDGETS_MAX];
	bool from_profile[BENCH_BUDGETS_MAX];
	size_t budget_count;
} run_opts_t;

typedef struct commit_opts {
	bench_commit_t c;
	run_opts_t run;
} commit_opts_t;

typedef struct apply_opts {
	bench_apply_t a;
	run_opts_t run;
} apply_opts_t;

typedef struct replicate_opts {
	bench_replicate_t c;
	run_opts_t run;
} replicate_opts_t;

typedef struct connect_opts {
	bench_connect_t c;
	cli_conn_opts_t conn;
	run_opts_t run;
} connect_opts_t;

typedef struct publish_opts {
	bench_publish_t c;
	cli_conn_opts_t conn;
	run_opts_t run;
} publish_opts_t;

typedef struct consume_opts {
	bench_consume_t c;
	cli_conn_opts_t conn;
	run_opts_t run;
} consume_opts_t;

typedef struct merge_opts {
	const char *output;
} merge_opts_t;

typedef struct compare_opts {
	bool sel[BENCH_METRIC_COUNT];
	bench_threshold_t threshold;
	bool has_threshold;
} compare_opts_t;

/*
 * Returns 1 when the code is a run option, 0 when not, -1 for a bad value. A budget flag replaces
 * a profile budget of the same key.
 */
static int take_run(run_opts_t *r, int code, const char *arg, bool from_profile)
{
	if (code == 'o') {
		r->output = arg;
		return arg[0] == '\0' ? -1 : 1;
	}

	if (code != OPT_BUDGET) {
		return 0;
	}

	if (r->budget_count == BENCH_BUDGETS_MAX) {
		return -1;
	}

	bench_budget_t *b = &r->budgets[r->budget_count];

	if (bench_budget_parse(arg, b) != RR_OK) {
		return -1;
	}

	for (size_t i = 0; i < r->budget_count; i++) {
		if (r->budgets[i].key != b->key) {
			continue;
		}

		if (from_profile || !r->from_profile[i]) {
			return -1;
		}

		r->budgets[i] = *b;
		r->from_profile[i] = false;
		return 1;
	}

	r->from_profile[r->budget_count++] = from_profile;
	return 1;
}

/* Print the report and the budgets, write the record. Returns the exit code. */
static int finish(const char *title, const char *command, int argc, char **argv, bool durable,
                  const run_opts_t *opts, const bench_report_t *r)
{
	bench_run_t run = {.command = command,
	                   .argc = argc - 1,
	                   .argv = argv + 1,
	                   .profile = opts->profile,
	                   .durable = durable,
	                   .budgets = opts->budgets,
	                   .budget_count = opts->budget_count};

	bench_report_print(stdout, title, r);

	bool pass = bench_budget_print(stdout, opts->budgets, opts->budget_count, r);

	if (opts->output != NULL) {
		rr_status_t st = bench_record_write(opts->output, &run, r);

		if (st != RR_OK) {
			fprintf(stderr, "rr_bench: cannot write the run record, status %d (--output = %s)\n",
			        (int) st, opts->output);
			return CLI_EXIT_FAIL;
		}
	}

	if (r->latency.overflow > 0) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " transactions took %" PRIu64
		        " us or more, beyond the latency histogram\n",
		        r->latency.overflow, (uint64_t) BENCH_HIST_TOP);
		return CLI_EXIT_FAIL;
	}

	return pass ? CLI_EXIT_OK : CLI_EXIT_DEGRADED;
}

static void fixture_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench make-fixture --dir=PATH [options]\n"
	             "\n"
	             "Builds a data folder with one topic for the other benchmarks. The same seed\n"
	             "gives the same messages.\n"
	             "\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -d, --dir=PATH           folder to make. It must be missing or empty\n"
	             "      --data-size=SIZE     message values in all (default 1GB)\n"
	             "  -z, --message-size=SIZE  value of each message, at most 8MB (default 1KB)\n"
	             "      --partitions=N       partitions of the topic, at most 64 (default 2)\n"
	             "      --segment-size=SIZE  segment size, at least 16MB (default 1GB)\n"
	             "      --batch=N            messages per transaction, fewer when they pass\n"
	             "                           16MB, at most 10000 (default 100)\n"
	             "  -S, --seed=N             seed of the messages (default 1)\n"
	             "      --encryption=on|off  encrypt the files (default on)\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "A profile is an INI file with one [make_fixture] section of long option\n"
	             "names, - written as _ (data_size = 64MB). Lines of at most 256 bytes, at\n"
	             "most 16 KB in all.\n");
}

static void commit_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench commit --dir=PATH [options]\n"
	             "\n"
	             "Appends transactions to a new log and syncs after each one. Measures the\n"
	             "append and the sync, not the encoding of the transactions.\n"
	             "\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -d, --dir=PATH           work folder. It must be missing or empty\n"
	             "  -n, --count=N            messages (default 100000)\n"
	             "  -z, --message-size=SIZE  value of each message, at most 8MB (default 1KB)\n"
	             "      --batch=N            messages per transaction, fewer when they pass\n"
	             "                           16MB, at most 10000 (default 100)\n"
	             "  -S, --seed=N             seed of the messages (default 1)\n"
	             "      --encryption=on|off  encrypt the log (default on)\n"
	             "      --fsync=on|off       sync after each transaction (default on). off is\n"
	             "                           not durable\n"
	             "      --interval=DURATION  print a JSON latency line for each interval of\n"
	             "                           DURATION, 100ms to 1h (default: none)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "      --budget=KEY=LIMIT   fail with exit 6 when a count per message passes\n"
	             "                           LIMIT. KEY is allocs, alloc-bytes, reads,\n"
	             "                           read-bytes, writes, write-bytes or syncs, with\n"
	             "                           -per-msg: --budget=allocs-per-msg=0. Repeatable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "A profile is an INI file with one [commit] section of long option names,\n"
	             "- written as _ (message_size = 1KB), and an optional [budgets] section\n"
	             "(allocs_per_msg = 0). Lines of at most 256 bytes, at most 16 KB in all.\n"
	             "\n"
	             "The report and the record hold the latency of each transaction: buckets of\n"
	             "at most 1/128 of their value, up to 67 s; a longer one fails the run.\n"
	             "Interval lines go to stdout, each one JSON object that starts with\n"
	             "{\"t_ms\": the time since the start, then count, errors, p50_us, p99_us and\n"
	             "max_us of that interval.\n"
	             "\n"
	             "The git hash in the run record is read when CMake configures the build.\n");
}

static void apply_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench apply --fixture=PATH --dir=PATH [options]\n"
	             "\n"
	             "Applies the log of a fixture to new segments, then syncs them. The topic has\n"
	             "the fixture's definition, as on a server: each partition file rolls at the\n"
	             "fixture's segment size, and a roll syncs the full file and its folder.\n"
	             "Measures the apply step, the rolls and the sync, not the reads of the log.\n"
	             "The fixture does not change.\n"
	             "\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -f, --fixture=PATH       fixture made by rr_bench make-fixture\n"
	             "  -d, --dir=PATH           work folder. It must be missing or empty\n"
	             "  -n, --count=N            messages, rounded up to whole transactions\n"
	             "                           (default all)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "      --writers=N          writer threads for the segment writes, 0 to 64\n"
	             "                           (default 0: the apply thread writes them). Time,\n"
	             "                           CPU and allocs leave out the log reads, and with\n"
	             "                           them what the writers did during a read\n"
	             "      --store=on|off       store the decided entries on their own thread, as\n"
	             "                           a server does (default off: the apply thread\n"
	             "                           stores them)\n"
	             "      --cold=on|off        store on a thread that reads every entry from the\n"
	             "                           log again, as the store of a group that is\n"
	             "                           behind does; the run prints how many it read\n"
	             "                           (default off)\n"
	             "      --budget=KEY=LIMIT   fail with exit 6 when a count per message passes\n"
	             "                           LIMIT. KEY is allocs, alloc-bytes, reads,\n"
	             "                           read-bytes, writes, write-bytes or syncs, with\n"
	             "                           -per-msg: --budget=allocs-per-msg=0. Repeatable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "A profile is an INI file with one [apply] section of long option names,\n"
	             "- written as _ (count = 1000), and an optional [budgets] section\n"
	             "(allocs_per_msg = 0). Lines of at most 256 bytes, at most 16 KB in all.\n"
	             "\n"
	             "The git hash in the run record is read when CMake configures the build.\n");
}

static void replicate_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench replicate --dir=PATH --certs=DIR --ports=LIST [options]\n"
	             "\n"
	             "Founds a cluster of 1 + N nodes in this process, all ticked on one thread,\n"
	             "and commits messages on the leader of the default group until every node\n"
	             "applied them. The node connections are real TCP and TLS on 127.0.0.1.\n"
	             "Measures replication: frames and bytes sent between nodes, commit time on\n"
	             "the leader, CPU of the ticking thread and of the rest of the process.\n"
	             "\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -d, --dir=PATH           work folder for the nodes. It must be missing or\n"
	             "                           empty\n"
	             "      --certs=DIR          certificates made by tools/bench_certs.sh for the\n"
	             "                           same ports\n"
	             "      --ports=LIST         one port per node, separated by commas\n"
	             "      --followers=N        nodes besides the leader, 2 to 4 (default 2).\n"
	             "                           3 or 4 nodes have 3 voters, 5 nodes have 5\n"
	             "  -n, --count=N            messages (default 10000)\n"
	             "  -z, --message-size=SIZE  value of each message, at most 8MB (default 1KB)\n"
	             "      --batch=N            messages per transaction, fewer when they pass\n"
	             "                           16MB, at most 10000 (default 1)\n"
	             "      --inflight=N         transactions proposed and not yet applied on the\n"
	             "                           leader, 1 to 256 (default 1)\n"
	             "      --max-inflight-appends=N\n"
	             "                           cluster setting given at founding, 1 to 1024\n"
	             "                           (default: the cluster default)\n"
	             "      --max-frame-bytes=SIZE\n"
	             "                           cluster setting given at founding, 64KB to 8MB\n"
	             "                           (default: the cluster default)\n"
	             "  -S, --seed=N             seed of the messages (default 1)\n"
	             "      --interval=DURATION  print a JSON latency line for each interval of\n"
	             "                           DURATION, 100ms to 1h (default: none)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "      --budget=KEY=LIMIT   fail with exit 6 when a count per message passes\n"
	             "                           LIMIT. KEY is allocs, alloc-bytes, reads,\n"
	             "                           read-bytes, writes, write-bytes or syncs, with\n"
	             "                           -per-msg: --budget=allocs-per-msg=0. Repeatable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "Files are not encrypted. Counts are of every node in the process. Frame bytes\n"
	             "are before TLS. Timings vary between runs. The latency of a transaction is\n"
	             "from the propose until the leader applied it; interval lines go to stdout\n"
	             "as for rr_bench commit.\n"
	             "\n"
	             "A profile is an INI file with one [replicate] section of long option names,\n"
	             "- written as _ (message_size = 1KB), and an optional [budgets] section\n"
	             "(allocs_per_msg = 0). Lines of at most 256 bytes, at most 16 KB in all.\n");
}

static void connect_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench connect --cert=FILE --key=FILE --ca=FILE [options]\n"
	             "\n"
	             "Opens client connections to one node and closes them again, or holds them\n"
	             "open. Each thread has one connection at a time. Measures the time of a\n"
	             "connect: the client's TLS setup, the TLS handshake and the hello.\n"
	             "\n"
	             "  -H, --host=HOST          node to call (default 127.0.0.1)\n"
	             "  -p, --port=PORT          client port of the node (default 7443)\n"
	             "  -c, --cert=FILE          client certificate, PEM\n"
	             "  -k, --key=FILE           key of the client certificate, PEM\n"
	             "  -A, --ca=FILE            CA that signed the server certificates, PEM\n"
	             "  -s, --server-id=ID       SPIFFE ID the server must present (default: check\n"
	             "                           the chain only)\n"
	             "  -t, --timeout=SECONDS    limit for each connect (default 10)\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "      --connections=N      threads, 1 to 1024 (default 1)\n"
	             "      --rate=N             connects per second over every thread, at most\n"
	             "                           1000000 (default: each thread connects again at\n"
	             "                           once)\n"
	             "  -n, --count=N            connects in all (default 1000)\n"
	             "      --duration=DURATION  run this long instead of a count, at most 24h.\n"
	             "                           Of --count and --duration the later one counts\n"
	             "      --hold=on|off        on: each thread opens one connection and keeps it\n"
	             "                           open until --duration ends (default off)\n"
	             "      --interval=DURATION  print a JSON latency line for each interval of\n"
	             "                           DURATION, 100ms to 1h (default: none)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "With --rate a connect counts from its planned start, so a late start shows\n"
	             "as latency. Any failed connect makes the run exit 1, after the report.\n"
	             "Client profiles (rr_* --profile=NAME) are not read: give the TLS files.\n"
	             "The allocation counts include librr_client's, which rr_bench links in.\n"
	             "With --hold, read the memory of the node to see its cost per connection.\n"
	             "\n"
	             "A profile is an INI file with one [connect] section of long option names,\n"
	             "- written as _ (server_id = spiffe://a/b). Lines of at most 256 bytes, at\n"
	             "most 16 KB in all.\n");
}

static void publish_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench publish --topic=NAME --cert=FILE --key=FILE --ca=FILE [options]\n"
	             "\n"
	             "Publishes to a topic that exists, over client connections, one thread\n"
	             "each. A thread sends what is due without waiting for the replies, up to\n"
	             "--inflight requests that await one. Each connection first finds the leader\n"
	             "of the topic with a BEGIN and a ROLLBACK, which write nothing; the run starts\n"
	             "when every connection is ready.\n"
	             "\n"
	             "  -H, --host=HOST          node to call (default 127.0.0.1)\n"
	             "  -p, --port=PORT          client port of the node (default 7443)\n"
	             "  -c, --cert=FILE          client certificate, PEM\n"
	             "  -k, --key=FILE           key of the client certificate, PEM\n"
	             "  -A, --ca=FILE            CA that signed the server certificates, PEM\n"
	             "  -s, --server-id=ID       SPIFFE ID the server must present (default: check\n"
	             "                           the chain only)\n"
	             "  -t, --timeout=SECONDS    limit for a connect, and for a reply once the\n"
	             "                           connection has heard nothing (default 10)\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "      --topic=NAME         topic to publish to\n"
	             "      --connections=N      threads, 1 to 1024 (default 1)\n"
	             "      --rate=N             messages per second over every connection, at\n"
	             "                           most 100000000 (default: each connection sends\n"
	             "                           as soon as its window has room)\n"
	             "      --inflight=N         requests of a connection that await a reply, 1\n"
	             "                           to 256 (default 16)\n"
	             "  -n, --count=N            messages in all, rounded up to whole requests\n"
	             "                           (default 10000)\n"
	             "      --duration=DURATION  run this long instead of a count, at most 24h.\n"
	             "                           Of --count and --duration the later one counts\n"
	             "  -z, --message-size=SIZE  value of each message, 32 bytes to 8MB (default\n"
	             "                           1KB)\n"
	             "      --txn=on|off         on: each request is BEGIN, PUBLISH, COMMIT\n"
	             "                           (default off: a publish alone, one message)\n"
	             "      --batch=N            messages per transaction, 1 to 512, above 1 only\n"
	             "                           with --txn=on (default 1)\n"
	             "      --ack=commit|none    none: a publish alone gets no reply; not with\n"
	             "                           --txn=on (default commit)\n"
	             "      --client=frames|library\n"
	             "                           library: send through librr_client's\n"
	             "                           rrc_publish_send and rrc_publish_poll, one\n"
	             "                           message per request; not with --txn=on or\n"
	             "                           --ack=none, and --inflight at most the node's\n"
	             "                           client_max_in_flight (default frames: rr_bench\n"
	             "                           builds the frames)\n"
	             "  -S, --seed=N             seed of the message values (default 1)\n"
	             "      --interval=DURATION  print a JSON latency line for each interval of\n"
	             "                           DURATION, 100ms to 1h (default: none)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "      --budget=KEY=LIMIT   fail with exit 6 when a count per message passes\n"
	             "                           LIMIT. KEY is allocs, alloc-bytes, reads,\n"
	             "                           read-bytes, writes, write-bytes or syncs, with\n"
	             "                           -per-msg: --budget=allocs-per-msg=0. Repeatable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n");
	fputs("\n"
	      "The latency of a request counts from its planned send time to its reply:\n"
	      "PUBLISH_OK, or COMMIT_OK with --txn=on. With --ack=none it ends when the\n"
	      "request is written, and each connection ends with one publish that has a\n"
	      "reply (drain): a refused message without a reply is not seen by the run.\n"
	      "\n"
	      "The node answers the requests of one connection one at a time, each after\n"
	      "its commit: one connection publishes about 1 / commit time requests per\n"
	      "second. A higher rate on it queues and shows as latency. Use more\n"
	      "--connections before reading a growing tail as a slow node.\n"
	      "\n"
	      "Any failed request, a REDIRECT during the run (the leader moved) and a\n"
	      "message id the topic already held make the run exit 1, after the report.\n"
	      "A message id holds a random run id, the connection and its sequence. Each\n"
	      "value starts with a 32-byte header: RRB1, the run id, the connection, the\n"
	      "sequence and the planned send time in us since 1970, little-endian.\n"
	      "Client profiles (rr_* --profile=NAME) are not read: give the TLS files.\n"
	      "The allocation counts include librr_client's, which rr_bench links in.\n"
	      "\n"
	      "A profile is an INI file with one [publish] section of long option names,\n"
	      "- written as _ (message_size = 1KB), and an optional [budgets] section\n"
	      "(allocs_per_msg = 0). Lines of at most 256 bytes, at most 16 KB in all.\n",
	      out);
}

static void consume_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench consume --topic=NAME --cert=FILE --key=FILE --ca=FILE [options]\n"
	             "\n"
	             "Consumes a topic that exists, one consumer per thread, each under a\n"
	             "subscription name of its own, so every consumer reads the whole topic. A new\n"
	             "name starts at the first message the topic keeps. The run starts when every\n"
	             "consumer is open.\n"
	             "\n"
	             "  -H, --host=HOST          node to call (default 127.0.0.1)\n"
	             "  -p, --port=PORT          client port of the node (default 7443)\n"
	             "  -c, --cert=FILE          client certificate, PEM\n"
	             "  -k, --key=FILE           key of the client certificate, PEM\n"
	             "  -A, --ca=FILE            CA that signed the server certificates, PEM\n"
	             "  -s, --server-id=ID       SPIFFE ID the server must present (default: check\n"
	             "                           the chain only)\n"
	             "  -t, --timeout=SECONDS    limit for opening a consumer (default 10)\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "      --topic=NAME         topic to consume\n"
	             "      --subscription=NAME  the names are NAME-0, NAME-1 ..., at most 122\n"
	             "                           bytes (default: rr_bench-RUNID, new each run). A\n"
	             "                           name used before resumes after its last ack\n"
	             "      --connections=N      consumers, 1 to 1024 (default 1)\n"
	             "  -n, --count=N            messages per consumer (default 10000)\n"
	             "      --duration=DURATION  run this long instead of a count, at most 24h.\n"
	             "                           Of --count and --duration the later one counts\n"
	             "      --ack-every=N        acknowledge at the end of the batch that brings N\n"
	             "                           or more unacknowledged messages, 1 to 65536\n"
	             "                           (default 1: every batch). Above the server's\n"
	             "                           [consume] window_messages the delivery stops\n"
	             "      --batch-max=N        messages per batch, 0 to 4096 (default 0: the\n"
	             "                           server's)\n"
	             "      --batch-bytes=SIZE   bytes per batch, 0 or 4KB to 8MB (default 0: the\n"
	             "                           server's)\n"
	             "      --idle=DURATION      with --count, a consumer that gets no message\n"
	             "                           this long fails the run, 100ms to 1h (default\n"
	             "                           10s)\n"
	             "      --interval=DURATION  print a JSON latency line for each interval of\n"
	             "                           DURATION, 100ms to 1h (default: none)\n"
	             "  -o, --output=FILE        write the run record as JSON to FILE\n"
	             "      --budget=KEY=LIMIT   fail with exit 6 when a count per message passes\n"
	             "                           LIMIT. KEY is allocs, alloc-bytes, reads,\n"
	             "                           read-bytes, writes, write-bytes or syncs, with\n"
	             "                           -per-msg: --budget=allocs-per-msg=0. Repeatable\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n");
	fputs("\n"
	      "A message committed after the start is timed from its commit time to its\n"
	      "arrival (latency), and from the planned send time in its rr_bench publish\n"
	      "header (e2e). Both read the wall clock of the node and of rr_bench: they hold\n"
	      "only when both run on one host. A message committed before the start is\n"
	      "backlog and is not timed. Interval lines count the timed messages.\n"
	      "\n"
	      "Each consumer checks every message: the topic sequence rises by one, commit\n"
	      "times do not fall, transactions do not overlap, the value starts with the\n"
	      "header of rr_bench publish and matches the message id, and the sequence of\n"
	      "each publish connection rises by one. Any break, a subscription the server\n"
	      "ends, a lost connection and a stall make the run exit 1, after the report.\n"
	      "Run it on a steady cluster: a leader change ends the consumers.\n"
	      "Client profiles (rr_* --profile=NAME) are not read: give the TLS files.\n"
	      "The allocation counts include librr_client's, which rr_bench links in.\n"
	      "\n"
	      "A profile is an INI file with one [consume] section of long option names,\n"
	      "- written as _ (ack_every = 10), and an optional [budgets] section\n"
	      "(allocs_per_msg = 0). Lines of at most 256 bytes, at most 16 KB in all.\n",
	      out);
}

static void compare_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench compare [options] OLD.json NEW.json\n"
	             "\n"
	             "Compares two run records of the same command, per message. Refuses records\n"
	             "of another platform, machine or command, and warns when other facts of the\n"
	             "runs differ. Reads only records that rr_bench --output wrote. A record has\n"
	             "no checksum: it is a text file for developers.\n"
	             "\n"
	             "      --metric=LIST        metrics to compare, separated by commas: allocs,\n"
	             "                           alloc-bytes, reads, read-bytes, writes,\n"
	             "                           write-bytes, syncs, elapsed, user, sys, frames,\n"
	             "                           frame-bytes, fragments, rest-cpu, queue-peak,\n"
	             "                           commit-mean, commit-max, p50, p99, p999,\n"
	             "                           latency-max (default: the exact counts, allocs\n"
	             "                           to syncs). queue-peak, the commit times and the\n"
	             "                           latencies are per run, not per message\n"
	             "      --threshold=PCT      fail with exit 6 when a metric per message rises\n"
	             "                           by more than PCT percent, up to 2 decimals. Any\n"
	             "                           rise from 0 fails. Timings vary between runs\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "A profile is an INI file with one [compare] section of long option names\n"
	             "(metric = allocs,syncs). Lines of at most 256 bytes, at most 16 KB in all.\n");
}

static void merge_usage(FILE *out)
{
	fprintf(out, "usage: rr_bench merge [options] RECORD RECORD...\n"
	             "\n"
	             "Merges 2 to 64 run records of runs that went on at the same time, from\n"
	             "several processes or hosts, into one: counts, CPU and latencies add up, the\n"
	             "elapsed time is the longest one. Refuses records of another command, git,\n"
	             "build, compiler, sanitizers, durability, platform or machine, replicate\n"
	             "records and records with a latency overflow. rr_bench compare reads the\n"
	             "result.\n"
	             "\n"
	             "  -o, --output=FILE        write the merged record as JSON to FILE\n"
	             "  -P, --profile=FILE       read options from an INI profile; a flag\n"
	             "                           overrides a key of it\n"
	             "  -h, --help               show this help\n"
	             "  -v, --version            show the version\n"
	             "\n"
	             "A profile is an INI file with one [merge] section of long option names\n"
	             "(output = all.json). Lines of at most 256 bytes, at most 16 KB in all.\n");
}

static int take_interval(const char *arg, uint64_t *out)
{
	uint64_t ms = 0;

	if (cli_parse_duration_ms(arg, &ms) != 0 || ms < BENCH_INTERVAL_MIN_MS ||
	    ms > BENCH_INTERVAL_MAX_MS) {
		return -1;
	}

	*out = ms * 1000u;
	return 0;
}

static int on_off(const char *arg, bool *out)
{
	*out = strcmp(arg, "on") == 0;
	return *out || strcmp(arg, "off") == 0 ? 0 : -1;
}

static int take_u32(int (*parse)(const char *, uint64_t *), const char *arg, uint32_t *out)
{
	uint64_t v = 0;

	if (parse(arg, &v) != 0 || v > UINT32_MAX) {
		return -1;
	}

	*out = (uint32_t) v;
	return 0;
}

static int take_commit(bench_commit_t *c, int code, const char *arg)
{
	switch (code) {
		case 'd':
			c->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'n':
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case 'S':
			return cli_parse_u64(arg, &c->seed);
		case 'z':
			return take_u32(cli_parse_size, arg, &c->message_bytes) != 0 || c->message_bytes == 0 ||
			               c->message_bytes > (8u << 20)
			           ? -1
					   : 0;
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &c->batch) != 0 || c->batch == 0 ||
			               c->batch > 10000u
			           ? -1
					   : 0;
		case OPT_ENCRYPTION:
			return on_off(arg, &c->encryption);
		case OPT_FSYNC:
			return on_off(arg, &c->fsync);
		case OPT_INTERVAL:
			return take_interval(arg, &c->interval_us);
		default:
			return -1;
	}
}

/* "7001,7002,7003" into ports, and zero after the last. */
static int take_ports(const char *arg, uint16_t ports[BENCH_NODES_MAX])
{
	char one[8];
	size_t n = 0;

	memset(ports, 0, sizeof(uint16_t) * BENCH_NODES_MAX);

	for (const char *p = arg;; n++) {
		const char *comma = strchr(p, ',');
		size_t len = comma == NULL ? strlen(p) : (size_t) (comma - p);
		uint64_t v = 0;

		if (n == BENCH_NODES_MAX || len == 0 || len >= sizeof(one)) {
			return -1;
		}

		memcpy(one, p, len);
		one[len] = '\0';

		if (cli_parse_u64(one, &v) != 0 || v == 0 || v > UINT16_MAX) {
			return -1;
		}

		for (size_t i = 0; i < n; i++) {
			if (ports[i] == v) {
				return -1;
			}
		}

		ports[n] = (uint16_t) v;

		if (comma == NULL) {
			return 0;
		}

		p = comma + 1;
	}
}

static int take_replicate(bench_replicate_t *c, int code, const char *arg)
{
	uint64_t v = 0;

	switch (code) {
		case 'd':
			c->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case OPT_CERTS:
			c->certs = arg;
			return arg[0] == '\0' ? -1 : 0;
		case OPT_PORTS:
			return take_ports(arg, c->ports);
		case OPT_FOLLOWERS:
			return take_u32(cli_parse_u64, arg, &c->followers);
		case OPT_INFLIGHT:
			return take_u32(cli_parse_u64, arg, &c->inflight);
		case OPT_MAX_INFLIGHT_APPENDS:
			c->max_inflight_appends = cli_parse_u64(arg, &v) == 0 ? v : 0;
			return v >= 1u && v <= 1024u ? 0 : -1;
		case OPT_MAX_FRAME_BYTES:
			c->max_frame_bytes = cli_parse_size(arg, &v) == 0 ? v : 0;
			return v >= (64u << 10) && v <= (8u << 20) ? 0 : -1;
		case 'n':
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case 'S':
			return cli_parse_u64(arg, &c->seed);
		case 'z':
			return take_u32(cli_parse_size, arg, &c->message_bytes) != 0 || c->message_bytes == 0 ||
			               c->message_bytes > (8u << 20)
			           ? -1
					   : 0;
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &c->batch) != 0 || c->batch == 0 ||
			               c->batch > 10000u
			           ? -1
					   : 0;
		case OPT_INTERVAL:
			return take_interval(arg, &c->interval_us);
		default:
			return -1;
	}
}

static int take_connect(bench_connect_t *c, cli_conn_opts_t *conn, int code, const char *arg)
{
	uint64_t v = 0;

	if (code >= CLI_OPT_HOST && code <= CLI_OPT_TIMEOUT) {
		return cli_conn_opts_take(conn, code, arg) == 1 ? 0 : -1;
	}

	switch (code) {
		case OPT_CONNECTIONS:
			return take_u32(cli_parse_u64, arg, &c->connections);
		case OPT_RATE:
			return cli_parse_u64(arg, &c->rate) != 0 || c->rate == 0 ? -1 : 0;
		case 'n':
			c->duration_us = 0;
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case OPT_DURATION:
			c->count = 0;
			c->duration_us = cli_parse_duration_ms(arg, &v) == 0 ? v * 1000u : 0;
			return v > 0 && v <= BENCH_DURATION_MAX_MS ? 0 : -1;
		case OPT_HOLD:
			return on_off(arg, &c->hold);
		case OPT_INTERVAL:
			return take_interval(arg, &c->interval_us);
		default:
			return -1;
	}
}

static int take_publish(bench_publish_t *c, cli_conn_opts_t *conn, int code, const char *arg)
{
	uint64_t v = 0;

	if (code >= CLI_OPT_HOST && code <= CLI_OPT_TIMEOUT) {
		return cli_conn_opts_take(conn, code, arg) == 1 ? 0 : -1;
	}

	switch (code) {
		case OPT_TOPIC:
			c->topic = arg;
			return arg[0] == '\0' ? -1 : 0;
		case OPT_CONNECTIONS:
			return take_u32(cli_parse_u64, arg, &c->connections);
		case OPT_RATE:
			return cli_parse_u64(arg, &c->rate) != 0 || c->rate == 0 ? -1 : 0;
		case OPT_INFLIGHT:
			return take_u32(cli_parse_u64, arg, &c->inflight);
		case 'n':
			c->duration_us = 0;
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case OPT_DURATION:
			c->count = 0;
			c->duration_us = cli_parse_duration_ms(arg, &v) == 0 ? v * 1000u : 0;
			return v > 0 && v <= BENCH_DURATION_MAX_MS ? 0 : -1;
		case 'z':
			return take_u32(cli_parse_size, arg, &c->message_bytes);
		case OPT_TXN:
			return on_off(arg, &c->txn);
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &c->batch);
		case OPT_ACK:
			c->ack_none = strcmp(arg, "none") == 0;
			return c->ack_none || strcmp(arg, "commit") == 0 ? 0 : -1;
		case OPT_CLIENT:
			c->library = strcmp(arg, "library") == 0;
			return c->library || strcmp(arg, "frames") == 0 ? 0 : -1;
		case 'S':
			return cli_parse_u64(arg, &c->seed);
		case OPT_INTERVAL:
			return take_interval(arg, &c->interval_us);
		default:
			return -1;
	}
}

static int take_consume(bench_consume_t *c, cli_conn_opts_t *conn, int code, const char *arg)
{
	uint64_t v = 0;

	if (code >= CLI_OPT_HOST && code <= CLI_OPT_TIMEOUT) {
		return cli_conn_opts_take(conn, code, arg) == 1 ? 0 : -1;
	}

	switch (code) {
		case OPT_TOPIC:
			c->topic = arg;
			return arg[0] == '\0' ? -1 : 0;
		case OPT_SUBSCRIPTION:
			c->prefix = arg;
			return arg[0] == '\0' ? -1 : 0;
		case OPT_CONNECTIONS:
			return take_u32(cli_parse_u64, arg, &c->connections);
		case 'n':
			c->duration_us = 0;
			return cli_parse_u64(arg, &c->count) != 0 || c->count == 0 ? -1 : 0;
		case OPT_DURATION:
			c->count = 0;
			c->duration_us = cli_parse_duration_ms(arg, &v) == 0 ? v * 1000u : 0;
			return v > 0 && v <= BENCH_DURATION_MAX_MS ? 0 : -1;
		case OPT_ACK_EVERY:
			return take_u32(cli_parse_u64, arg, &c->ack_every);
		case OPT_BATCH_MAX:
			return take_u32(cli_parse_u64, arg, &c->batch_max);
		case OPT_BATCH_BYTES:
			return take_u32(cli_parse_size, arg, &c->batch_bytes);
		case OPT_IDLE:
			if (cli_parse_duration_ms(arg, &v) != 0 || v > UINT64_MAX / 1000u) {
				return -1;
			}

			c->idle_us = v * 1000u;
			return 0;
		case OPT_INTERVAL:
			return take_interval(arg, &c->interval_us);
		default:
			return -1;
	}
}

static int take_fixture(void *opts, int code, const char *arg, bool from_profile)
{
	bench_fixture_t *f = opts;

	RR_UNUSED(from_profile);

	switch (code) {
		case 'd':
			f->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'S':
			return cli_parse_u64(arg, &f->seed);
		case 'z':
			return take_u32(cli_parse_size, arg, &f->message_bytes);
		case OPT_DATA_SIZE:
			return cli_parse_size(arg, &f->data_bytes);
		case OPT_PARTITIONS:
			return take_u32(cli_parse_u64, arg, &f->partitions);
		case OPT_SEGMENT_SIZE:
			return cli_parse_size(arg, &f->segment_bytes);
		case OPT_BATCH:
			return take_u32(cli_parse_u64, arg, &f->batch);
		case OPT_ENCRYPTION:
			return on_off(arg, &f->encryption);
		default:
			return -1;
	}
}

static int take_apply(bench_apply_t *a, int code, const char *arg)
{
	switch (code) {
		case 'f':
			a->fixture = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'd':
			a->dir = arg;
			return arg[0] == '\0' ? -1 : 0;
		case 'n':
			return cli_parse_u64(arg, &a->count) != 0 || a->count == 0 ? -1 : 0;
		case OPT_WRITERS:
			return take_u32(cli_parse_u64, arg, &a->writers) != 0 || a->writers > 64u ? -1 : 0;
		case OPT_STORE:
			return on_off(arg, &a->store);
		case OPT_COLD:
			return on_off(arg, &a->cold);
		default:
			return -1;
	}
}

typedef int (*take_fn)(void *opts, int code, const char *arg, bool from_profile);

/* What parse needs to know of a subcommand. */
typedef struct command {
	const char *section; /* of its profile */
	bool budgets;        /* its profile may have [budgets] */
	const char *shorts;
	const struct option *longopts;
	void (*usage)(FILE *);
	take_fn take;
	int positional; /* -1: any number, checked by the command */
	bool connects;  /* takes the connection options of the other tools, except --profile=NAME */
} command_t;

/* One profile per process: the options point into it. */
static bench_profile_t profile;

/* The --profile value, or NULL. Returns -1 when it is given twice. */
static int find_profile(int argc, char **argv, const command_t *cmd, const char **path)
{
	int saved = opterr;
	int code;
	int rc = 0;

	*path = NULL;
	opterr = 0;
	optind = 0;

	while ((code = cli_getopt(argc, argv, cmd->shorts, cmd->longopts)) != -1) {
		if (code != 'P') {
			continue;
		}

		if (*path != NULL) {
			rc = -1;
		}

		*path = optarg;
	}

	opterr = saved;
	optind = 0;
	return rc;
}

/* The option that a profile key stands for, or NULL. */
static const struct option *profile_option(const command_t *cmd, const bench_profile_entry_t *e)
{
	const char *name = e->text + 2;

	for (const struct option *o = cmd->longopts; o->name != NULL; o++) {
		if (strlen(o->name) == e->name_len && strncmp(o->name, name, e->name_len) == 0) {
			return o;
		}
	}

	return NULL;
}

/* Returns -1 when the profile is applied, or the exit code. */
static int apply_profile(const command_t *cmd, const char *path, void *opts)
{
	rr_status_t st = bench_profile_load(path, cmd->section, cmd->budgets, &profile);

	if (st != RR_OK) {
		return st == RR_ERR_INVALID || st == RR_ERR_LIMIT ? CLI_EXIT_USAGE : CLI_EXIT_FAIL;
	}

	for (size_t i = 0; i < profile.count; i++) {
		const bench_profile_entry_t *e = &profile.entries[i];
		const struct option *o = profile_option(cmd, e);
		const char *rule = NULL;

		if (o == NULL) {
			rule = "unknown key";
		} else if (o->has_arg != required_argument || o->val == 'P') {
			rule = "key not allowed in a profile";
		} else if (cmd->take(opts, o->val, e->arg, true) != 0) {
			rule = "bad value";
		}

		if (rule != NULL) {
			fprintf(stderr, "rr_bench: %s in %s line %u (%s = %s)\n", rule, path, e->line, e->key,
			        e->value);
			return CLI_EXIT_USAGE;
		}
	}

	return -1;
}

/*
 * Parse the options of a subcommand: the defaults are set, then the profile, then the flags.
 * Returns -1 when parsing is done and the run goes on, or the exit code for help, version, usage
 * errors and a profile that cannot be read. *used is the profile, or NULL.
 */
static int parse(const command_t *cmd, int argc, char **argv, void *opts,
                 const bench_profile_t **used)
{
	int code;

	*used = NULL;

	const char *path = NULL;

	if (find_profile(argc, argv, cmd, &path) != 0) {
		fprintf(stderr, "rr_bench: --profile is given more than once\n");
		return CLI_EXIT_USAGE;
	}

	code = path != NULL ? apply_profile(cmd, path, opts) : -1;

	if (code >= 0) {
		return code;
	}

	*used = path != NULL ? &profile : NULL;

	optind = 0;

	while ((code = cli_getopt(argc, argv, cmd->shorts, cmd->longopts)) != -1) {
		if (code == 'h') {
			cmd->usage(stdout);
			return CLI_EXIT_OK;
		}

		if (code == CLI_OPT_VERSION) {
			cli_print_version("rr_bench");
			return CLI_EXIT_OK;
		}

		/* The connection options of the other tools do not apply here. */
		if (code == '?' || (code >= CLI_OPT_HOST && code < CLI_OPT_FIRST_FREE && !cmd->connects)) {
			cmd->usage(stderr);
			return CLI_EXIT_USAGE;
		}

		if (code == 'P') {
			continue;
		}

		if (cmd->take(opts, code, optarg, false) != 0) {
			fprintf(stderr, "rr_bench: bad value (--%s = %s)\n",
			        cli_option_name(cmd->longopts, code), optarg);
			return CLI_EXIT_USAGE;
		}
	}

	if (cmd->positional >= 0 && argc - optind != cmd->positional) {
		cmd->usage(stderr);
		return CLI_EXIT_USAGE;
	}

	return -1;
}

static int take_commit_any(void *opts, int code, const char *arg, bool from_profile)
{
	commit_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_commit(&o->c, code, arg);
}

static int take_apply_any(void *opts, int code, const char *arg, bool from_profile)
{
	apply_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_apply(&o->a, code, arg);
}

static int take_replicate_any(void *opts, int code, const char *arg, bool from_profile)
{
	replicate_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_replicate(&o->c, code, arg);
}

static int take_connect_any(void *opts, int code, const char *arg, bool from_profile)
{
	connect_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_connect(&o->c, &o->conn, code, arg);
}

static int take_publish_any(void *opts, int code, const char *arg, bool from_profile)
{
	publish_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_publish(&o->c, &o->conn, code, arg);
}

static int take_consume_any(void *opts, int code, const char *arg, bool from_profile)
{
	consume_opts_t *o = opts;
	int taken = take_run(&o->run, code, arg, from_profile);

	return taken != 0 ? (taken < 0 ? -1 : 0) : take_consume(&o->c, &o->conn, code, arg);
}

static int take_merge(void *opts, int code, const char *arg, bool from_profile)
{
	merge_opts_t *o = opts;

	RR_UNUSED(from_profile);

	if (code != 'o') {
		return -1;
	}

	o->output = arg;
	return arg[0] == '\0' ? -1 : 0;
}

static int take_compare(void *opts, int code, const char *arg, bool from_profile)
{
	compare_opts_t *o = opts;

	RR_UNUSED(from_profile);

	if (code == OPT_METRIC) {
		return bench_metric_parse(arg, o->sel) == RR_OK ? 0 : -1;
	}

	if (code == OPT_THRESHOLD) {
		o->has_threshold = true;
		return bench_threshold_parse(arg, &o->threshold) == RR_OK ? 0 : -1;
	}

	return -1;
}

int bench_make_fixture(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"dir", required_argument, NULL, 'd'},
	    {"seed", required_argument, NULL, 'S'},
	    {"message-size", required_argument, NULL, 'z'},
	    {"data-size", required_argument, NULL, OPT_DATA_SIZE},
	    {"partitions", required_argument, NULL, OPT_PARTITIONS},
	    {"segment-size", required_argument, NULL, OPT_SEGMENT_SIZE},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"encryption", required_argument, NULL, OPT_ENCRYPTION},
	    {NULL, 0, NULL, 0}};
	static const command_t cmd = {"make_fixture", false,        "P:d:S:z:", longopts,
	                              fixture_usage,  take_fixture, 0,          false};
	const bench_profile_t *unused = NULL;
	bench_fixture_t f;

	bench_fixture_defaults(&f);

	int code = parse(&cmd, argc, argv, &f, &unused);

	if (code >= 0) {
		return code;
	}

	if (f.dir == NULL) {
		fixture_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (bench_fixture_check(&f) != RR_OK) {
		return CLI_EXIT_USAGE;
	}

	rr_log_set_level(RR_LOG_ERROR);

	if (bench_fixture_build(&f) != RR_OK) {
		return CLI_EXIT_FAIL;
	}

	printf("%s: %" PRIu64 " messages\n", f.dir, bench_fixture_messages(&f));
	return CLI_EXIT_OK;
}

int bench_commit(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"dir", required_argument, NULL, 'd'},
	    {"count", required_argument, NULL, 'n'},
	    {"seed", required_argument, NULL, 'S'},
	    {"message-size", required_argument, NULL, 'z'},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"encryption", required_argument, NULL, OPT_ENCRYPTION},
	    {"fsync", required_argument, NULL, OPT_FSYNC},
	    {"interval", required_argument, NULL, OPT_INTERVAL},
	    {"output", required_argument, NULL, 'o'},
	    {"budget", required_argument, NULL, OPT_BUDGET},
	    {NULL, 0, NULL, 0}};
	static commit_opts_t o;
	bench_commit_t *c = &o.c;
	bench_report_t r;

	memset(&o, 0, sizeof(o));
	bench_commit_defaults(c);

	static const command_t cmd = {"commit",        true, "P:d:n:S:z:o:", longopts, commit_usage,
	                              take_commit_any, 0,    false};
	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	if (c->dir == NULL) {
		commit_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	c->interval_out = stdout;
	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_commit_run(c, &r);

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", c->dir);
		return CLI_EXIT_FAIL;
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: commit failed, status %d (--dir = %s)\n", (int) st, c->dir);
		return CLI_EXIT_FAIL;
	}

	return finish(c->fsync ? "commit" : "commit (fsync off, not durable)", "commit", argc, argv,
	              c->fsync, &o.run, &r);
}

int bench_apply(int argc, char **argv)
{
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"version", no_argument, NULL, CLI_OPT_VERSION},
	                                         {"profile", required_argument, NULL, 'P'},
	                                         {"fixture", required_argument, NULL, 'f'},
	                                         {"dir", required_argument, NULL, 'd'},
	                                         {"count", required_argument, NULL, 'n'},
	                                         {"output", required_argument, NULL, 'o'},
	                                         {"writers", required_argument, NULL, OPT_WRITERS},
	                                         {"store", required_argument, NULL, OPT_STORE},
	                                         {"cold", required_argument, NULL, OPT_COLD},
	                                         {"budget", required_argument, NULL, OPT_BUDGET},
	                                         {NULL, 0, NULL, 0}};
	static apply_opts_t o;
	bench_apply_t *a = &o.a;
	bench_report_t r;

	memset(&o, 0, sizeof(o));

	static const command_t cmd = {"apply",        true, "P:f:d:n:o:", longopts, apply_usage,
	                              take_apply_any, 0,    false};
	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	if (a->dir == NULL || a->fixture == NULL) {
		apply_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_apply_run(a, &r);

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", a->dir);
		return CLI_EXIT_FAIL;
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: apply failed, status %d (--fixture = %s, --dir = %s)\n",
		        (int) st, a->fixture, a->dir);
		return CLI_EXIT_FAIL;
	}

	if (a->cold) {
		printf("entries read from the log by the store: %" PRIu64 " in %" PRIu64 " episodes\n",
		       r.cold_entries, r.cold_episodes);
	}

	return finish("apply", "apply", argc, argv, true, &o.run, &r);
}

int bench_replicate(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"dir", required_argument, NULL, 'd'},
	    {"certs", required_argument, NULL, OPT_CERTS},
	    {"ports", required_argument, NULL, OPT_PORTS},
	    {"followers", required_argument, NULL, OPT_FOLLOWERS},
	    {"count", required_argument, NULL, 'n'},
	    {"seed", required_argument, NULL, 'S'},
	    {"message-size", required_argument, NULL, 'z'},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"inflight", required_argument, NULL, OPT_INFLIGHT},
	    {"max-inflight-appends", required_argument, NULL, OPT_MAX_INFLIGHT_APPENDS},
	    {"max-frame-bytes", required_argument, NULL, OPT_MAX_FRAME_BYTES},
	    {"interval", required_argument, NULL, OPT_INTERVAL},
	    {"output", required_argument, NULL, 'o'},
	    {"budget", required_argument, NULL, OPT_BUDGET},
	    {NULL, 0, NULL, 0}};
	static replicate_opts_t o;
	static const command_t cmd = {
	    "replicate", true, "P:d:n:S:z:o:", longopts, replicate_usage, take_replicate_any, 0, false};
	bench_replicate_t *c = &o.c;
	bench_replicate_end_t end;
	bench_report_t r;

	memset(&o, 0, sizeof(o));
	bench_replicate_defaults(c);

	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	if (bench_replicate_check(c) != RR_OK) {
		replicate_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	c->interval_out = stdout;
	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_replicate_run(c, &r, &end);

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: replicate failed, status %d (--dir = %s, --certs = %s)\n",
		        (int) st, c->dir, c->certs);
		return CLI_EXIT_FAIL;
	}

	printf("cluster: %u nodes, %u voters, %u learners; every node applied index %" PRIu64 "\n",
	       c->followers + 1u, end.voters, end.learners, end.last_index);
	return finish("replicate", "replicate", argc, argv, true, &o.run, &r);
}

int bench_connect(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"host", required_argument, NULL, CLI_OPT_HOST},
	    {"port", required_argument, NULL, CLI_OPT_PORT},
	    {"cert", required_argument, NULL, CLI_OPT_CERT},
	    {"key", required_argument, NULL, CLI_OPT_KEY},
	    {"ca", required_argument, NULL, CLI_OPT_CA},
	    {"server-id", required_argument, NULL, CLI_OPT_SERVER_ID},
	    {"timeout", required_argument, NULL, CLI_OPT_TIMEOUT},
	    {"connections", required_argument, NULL, OPT_CONNECTIONS},
	    {"rate", required_argument, NULL, OPT_RATE},
	    {"count", required_argument, NULL, 'n'},
	    {"duration", required_argument, NULL, OPT_DURATION},
	    {"hold", required_argument, NULL, OPT_HOLD},
	    {"interval", required_argument, NULL, OPT_INTERVAL},
	    {"output", required_argument, NULL, 'o'},
	    {NULL, 0, NULL, 0}};
	static const command_t cmd = {"connect",        false, "P:n:o:", longopts, connect_usage,
	                              take_connect_any, 0,     true};
	static connect_opts_t o;
	bench_connect_t *c = &o.c;
	bench_connect_run_t *run = NULL;
	bench_report_t r;

	memset(&o, 0, sizeof(o));
	bench_connect_defaults(c);
	cli_conn_opts_init(&o.conn);

	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	c->conn.host = o.conn.host;
	c->conn.port = o.conn.port;
	c->conn.cert_file = o.conn.cert;
	c->conn.key_file = o.conn.key;
	c->conn.ca_file = o.conn.ca;
	c->conn.server_id = o.conn.server_id;
	c->conn.timeout_ms = o.conn.timeout_ms;

	if (bench_connect_check(c) != RR_OK) {
		connect_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	code = cli_tls_files_check("rr_bench", &o.conn);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	c->interval_out = stdout;
	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_connect_start(c, &run);

	while (st == RR_OK && !bench_connect_poll(run)) {
		rr_clock_sleep_ms(10);
	}

	if (st == RR_OK) {
		st = bench_connect_finish(run, &r);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: connect failed, status %d (--connections = %u)\n", (int) st,
		        (unsigned) c->connections);
		return CLI_EXIT_FAIL;
	}

	code = finish(c->hold ? "connect (hold)" : "connect", "connect", argc, argv, true, &o.run, &r);
	return code == CLI_EXIT_OK && r.conn.errors > 0 ? CLI_EXIT_FAIL : code;
}

int bench_publish(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"host", required_argument, NULL, CLI_OPT_HOST},
	    {"port", required_argument, NULL, CLI_OPT_PORT},
	    {"cert", required_argument, NULL, CLI_OPT_CERT},
	    {"key", required_argument, NULL, CLI_OPT_KEY},
	    {"ca", required_argument, NULL, CLI_OPT_CA},
	    {"server-id", required_argument, NULL, CLI_OPT_SERVER_ID},
	    {"timeout", required_argument, NULL, CLI_OPT_TIMEOUT},
	    {"topic", required_argument, NULL, OPT_TOPIC},
	    {"connections", required_argument, NULL, OPT_CONNECTIONS},
	    {"rate", required_argument, NULL, OPT_RATE},
	    {"inflight", required_argument, NULL, OPT_INFLIGHT},
	    {"count", required_argument, NULL, 'n'},
	    {"duration", required_argument, NULL, OPT_DURATION},
	    {"message-size", required_argument, NULL, 'z'},
	    {"txn", required_argument, NULL, OPT_TXN},
	    {"batch", required_argument, NULL, OPT_BATCH},
	    {"ack", required_argument, NULL, OPT_ACK},
	    {"client", required_argument, NULL, OPT_CLIENT},
	    {"seed", required_argument, NULL, 'S'},
	    {"interval", required_argument, NULL, OPT_INTERVAL},
	    {"output", required_argument, NULL, 'o'},
	    {"budget", required_argument, NULL, OPT_BUDGET},
	    {NULL, 0, NULL, 0}};
	static const command_t cmd = {"publish",        true, "P:n:z:S:o:", longopts, publish_usage,
	                              take_publish_any, 0,    true};
	static publish_opts_t o;
	bench_publish_t *c = &o.c;
	bench_publish_run_t *run = NULL;
	bench_report_t r;

	memset(&o, 0, sizeof(o));
	bench_publish_defaults(c);
	cli_conn_opts_init(&o.conn);

	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	c->conn.host = o.conn.host;
	c->conn.port = o.conn.port;
	c->conn.cert_file = o.conn.cert;
	c->conn.key_file = o.conn.key;
	c->conn.ca_file = o.conn.ca;
	c->conn.server_id = o.conn.server_id;
	c->conn.timeout_ms = o.conn.timeout_ms;

	if (bench_publish_check(c) != RR_OK) {
		publish_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	code = cli_tls_files_check("rr_bench", &o.conn);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	c->interval_out = stdout;
	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_publish_start(c, &run);

	while (st == RR_OK && !bench_publish_poll(run)) {
		rr_clock_sleep_ms(10);
	}

	if (st == RR_OK) {
		st = bench_publish_finish(run, &r);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: publish failed, status %d (--topic = %s)\n", (int) st, c->topic);
		return CLI_EXIT_FAIL;
	}

	const char *label = c->library ? "publish (library)" : "publish";

	code =
	    finish(c->ack_none ? "publish (ack none)" : label, "publish", argc, argv, true, &o.run, &r);
	return code == CLI_EXIT_OK && (r.pub.errors > 0 || r.pub.conflicts > 0) ? CLI_EXIT_FAIL : code;
}

int bench_consume(int argc, char **argv)
{
	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"profile", required_argument, NULL, 'P'},
	    {"host", required_argument, NULL, CLI_OPT_HOST},
	    {"port", required_argument, NULL, CLI_OPT_PORT},
	    {"cert", required_argument, NULL, CLI_OPT_CERT},
	    {"key", required_argument, NULL, CLI_OPT_KEY},
	    {"ca", required_argument, NULL, CLI_OPT_CA},
	    {"server-id", required_argument, NULL, CLI_OPT_SERVER_ID},
	    {"timeout", required_argument, NULL, CLI_OPT_TIMEOUT},
	    {"topic", required_argument, NULL, OPT_TOPIC},
	    {"subscription", required_argument, NULL, OPT_SUBSCRIPTION},
	    {"connections", required_argument, NULL, OPT_CONNECTIONS},
	    {"count", required_argument, NULL, 'n'},
	    {"duration", required_argument, NULL, OPT_DURATION},
	    {"ack-every", required_argument, NULL, OPT_ACK_EVERY},
	    {"batch-max", required_argument, NULL, OPT_BATCH_MAX},
	    {"batch-bytes", required_argument, NULL, OPT_BATCH_BYTES},
	    {"idle", required_argument, NULL, OPT_IDLE},
	    {"interval", required_argument, NULL, OPT_INTERVAL},
	    {"output", required_argument, NULL, 'o'},
	    {"budget", required_argument, NULL, OPT_BUDGET},
	    {NULL, 0, NULL, 0}};
	static const command_t cmd = {"consume",        true, "P:n:o:", longopts, consume_usage,
	                              take_consume_any, 0,    true};
	static consume_opts_t o;
	bench_consume_t *c = &o.c;
	bench_consume_run_t *run = NULL;
	static bench_report_t r;

	memset(&o, 0, sizeof(o));
	bench_consume_defaults(c);
	cli_conn_opts_init(&o.conn);

	int code = parse(&cmd, argc, argv, &o, &o.run.profile);

	if (code >= 0) {
		return code;
	}

	c->conn.host = o.conn.host;
	c->conn.port = o.conn.port;
	c->conn.cert_file = o.conn.cert;
	c->conn.key_file = o.conn.key;
	c->conn.ca_file = o.conn.ca;
	c->conn.server_id = o.conn.server_id;
	c->conn.timeout_ms = o.conn.timeout_ms;

	if (bench_consume_check(c) != RR_OK) {
		consume_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	code = cli_tls_files_check("rr_bench", &o.conn);

	if (code != CLI_EXIT_OK) {
		return code;
	}

	c->interval_out = stdout;
	rr_log_set_level(RR_LOG_ERROR);

	rr_status_t st = bench_consume_start(c, &run);

	while (st == RR_OK && !bench_consume_poll(run)) {
		rr_clock_sleep_ms(10);
	}

	if (st == RR_OK) {
		st = bench_consume_finish(run, &r);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: consume failed, status %d (--topic = %s)\n", (int) st, c->topic);
		return CLI_EXIT_FAIL;
	}

	code = finish("consume", "consume", argc, argv, true, &o.run, &r);

	if (r.e2e.overflow > 0) {
		fprintf(stderr,
		        "rr_bench: %" PRIu64 " messages took %" PRIu64
		        " us or more from their planned send, beyond the histogram\n",
		        r.e2e.overflow, (uint64_t) BENCH_HIST_TOP);
	}

	return code == CLI_EXIT_OK && (bench_cons_failures(&r.cons) > 0 || r.e2e.overflow > 0)
	           ? CLI_EXIT_FAIL
			   : code;
}

int bench_compare(int argc, char **argv)
{
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"version", no_argument, NULL, CLI_OPT_VERSION},
	                                         {"profile", required_argument, NULL, 'P'},
	                                         {"metric", required_argument, NULL, OPT_METRIC},
	                                         {"threshold", required_argument, NULL, OPT_THRESHOLD},
	                                         {NULL, 0, NULL, 0}};
	static compare_opts_t o;
	static bench_record_t old_r;
	static bench_record_t new_r;

	memset(&o, 0, sizeof(o));

	for (int m = 0; m < BENCH_BUDGET_KEY_COUNT; m++) {
		o.sel[m] = true;
	}

	static const command_t cmd = {"compare",     false,        "P:", longopts,
	                              compare_usage, take_compare, 2,    false};
	const bench_profile_t *unused = NULL;
	int code = parse(&cmd, argc, argv, &o, &unused);

	if (code >= 0) {
		return code;
	}

	if (bench_record_load(argv[optind], &old_r) != RR_OK ||
	    bench_record_load(argv[optind + 1], &new_r) != RR_OK ||
	    bench_compare_check(&old_r, &new_r, stderr) != RR_OK) {
		return CLI_EXIT_FAIL;
	}

	bool regressed = false;

	if (bench_compare_print(stdout, &old_r, &new_r, o.sel, o.has_threshold ? &o.threshold : NULL,
	                        &regressed) != RR_OK) {
		return CLI_EXIT_FAIL;
	}

	return regressed ? CLI_EXIT_DEGRADED : CLI_EXIT_OK;
}

int bench_merge(int argc, char **argv)
{
	static const struct option longopts[] = {{"help", no_argument, NULL, 'h'},
	                                         {"version", no_argument, NULL, CLI_OPT_VERSION},
	                                         {"profile", required_argument, NULL, 'P'},
	                                         {"output", required_argument, NULL, 'o'},
	                                         {NULL, 0, NULL, 0}};
	static const command_t cmd = {"merge",     false,      "P:o:", longopts,
	                              merge_usage, take_merge, -1,     false};
	static merge_opts_t o;
	static bench_record_t acc;
	static bench_record_t next;
	const bench_profile_t *unused = NULL;

	memset(&o, 0, sizeof(o));

	int code = parse(&cmd, argc, argv, &o, &unused);

	if (code >= 0) {
		return code;
	}

	int n = argc - optind;

	if (n < 2 || n > (int) BENCH_MERGE_MAX) {
		merge_usage(stderr);
		return CLI_EXIT_USAGE;
	}

	if (bench_record_load(argv[optind], &acc) != RR_OK ||
	    bench_merge_check(&acc, &acc, stderr) != RR_OK) {
		return CLI_EXIT_FAIL;
	}

	char **paths = argv + optind;

	for (int i = 1; i < n; i++) {
		if (bench_record_load(paths[i], &next) != RR_OK ||
		    bench_merge_check(&acc, &next, stderr) != RR_OK) {
			return CLI_EXIT_FAIL;
		}

		if (bench_merge_add(&acc, &next) != RR_OK) {
			fprintf(stderr, "rr_bench: a sum passes 64 bits (%s)\n", paths[i]);
			return CLI_EXIT_FAIL;
		}
	}

	char title[64];

	snprintf(title, sizeof(title), "merge of %" PRIu64 " %s runs", acc.merged, acc.command);
	bench_report_print(stdout, title, &acc.report);

	if (o.output != NULL && bench_record_save(o.output, &acc, NULL, 0) != RR_OK) {
		fprintf(stderr, "rr_bench: cannot write the merged record (--output = %s)\n", o.output);
		return CLI_EXIT_FAIL;
	}

	return CLI_EXIT_OK;
}
