/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/macros.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/thread.h"
#include "rr_bench.h"

/* Every wait of the set-up gives up after this long. */
#define SETUP_WAIT_US (120u * 1000000u)

/* A founded node is created again after this grace, as rrd does. */
#define FOUNDED_GRACE_US 300000u

/* The founding requests, sent from a thread of their own while the bench thread ticks the nodes. */
typedef struct founding {
	rr_thread_t thread;
	const bench_cluster_t *cl;
	unsigned voters;
	uint64_t max_inflight_appends; /* 0 keeps the default */
	uint64_t max_frame_bytes;      /* 0 keeps the default */
	int rc;
	_Atomic int done;
} founding_t;

static rr_status_t fmt(char *out, size_t cap, const char *f, ...) RR_PRINTF_LIKE(3, 4);

static rr_status_t fmt(char *out, size_t cap, const char *f, ...)
{
	va_list ap;

	va_start(ap, f);

	int n = vsnprintf(out, cap, f, ap);

	va_end(ap);
	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

static rr_status_t node_config(bench_cluster_t *cl, const bench_replicate_t *c, uint32_t i)
{
	rr_config_t *cfg = &cl->cfgs[i];
	rr_global_config_t *g = &cfg->global;
	unsigned port = c->ports[i];
	unsigned n = i + 1u;

	rr_config_defaults(cfg);

	rr_status_t st =
	    fmt(g->tls_cert_path, sizeof(g->tls_cert_path), "%s/node-%u.crt", c->certs, port);

	if (st == RR_OK) {
		st = fmt(g->tls_key_path, sizeof(g->tls_key_path), "%s/node-%u.key", c->certs, port);
	}

	if (st == RR_OK) {
		st = fmt(g->tls_ca_path, sizeof(g->tls_ca_path), "%s/clients-ca.pem", c->certs);
	}

	if (st == RR_OK) {
		st = fmt(g->peer_tls_ca_path, sizeof(g->peer_tls_ca_path), "%s/nodes-ca.pem", c->certs);
	}

	if (st == RR_OK) {
		st = fmt(g->datadir, sizeof(g->datadir), "%s/n%u", c->dir, n);
	}

	if (st == RR_OK) {
		st = fmt(g->txlog_dir, sizeof(g->txlog_dir), "%s/n%u/txlog", c->dir, n);
	}

	if (st == RR_OK) {
		st = fmt(g->data_dir, sizeof(g->data_dir), "%s/n%u/topics", c->dir, n);
	}

	if (st == RR_OK) {
		st = fmt(g->admin_principal, sizeof(g->admin_principal), "%s", BENCH_ADMIN_ID);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: a path is too long (--dir = %s, --certs = %s)\n", c->dir,
		        c->certs);
		return st;
	}

	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = c->ports[i];
	g->listener = true;
	g->max_connections = 16;
	g->encryption_enabled = false;
	cfg->topic_defaults.encryption_enabled = false;
	g->server_role = RR_ROLE_CLUSTERED;
	return rr_dir_create_all(g->datadir);
}

static void *found_work(void *arg)
{
	founding_t *f = arg;
	const bench_cluster_t *cl = f->cl;
	uint32_t digest[BENCH_NODES_MAX];
	rrc_conn_t *conn[BENCH_NODES_MAX] = {NULL};
	rrc_found_settings_t *settings = NULL;
	rrc_node_addrs_t *list = NULL;
	rrc_options_t *o = NULL;
	int rc = 0;
	rrc_status_t built = rrc_found_settings_new(&settings);

	if (built == RRC_OK && f->max_inflight_appends != 0) {
		built = rrc_found_settings_set_max_inflight_appends(settings, f->max_inflight_appends);
	}

	if (built == RRC_OK && f->max_frame_bytes != 0) {
		built = rrc_found_settings_set_max_frame_bytes(settings, f->max_frame_bytes);
	}

	if (built == RRC_OK) {
		built = rrc_node_addrs_new(&list);
	}

	for (uint32_t i = 0; built == RRC_OK && i < cl->nodes; i++) {
		built = rrc_node_addrs_add(list, "127.0.0.1", cl->cfgs[i].global.listen_port);
	}

	if (built == RRC_OK) {
		built = rrc_options_new(&o);
	}

	if (built == RRC_OK) {
		built = rrc_options_set_tls(o, cl->admin_cert, cl->admin_key, cl->node_ca);
	}

	if (built != RRC_OK) {
		fprintf(stderr, "rr_bench: founding: cannot build the requests: %s\n", rrc_strerror(built));
		rc = 1;
	}

	for (uint32_t i = 0; i < cl->nodes && rc == 0; i++) {
		uint16_t port = cl->cfgs[i].global.listen_port;
		rrc_status_t st = rrc_options_set_node(o, "127.0.0.1", port);

		if (st == RRC_OK) {
			st = rrc_connect(o, &conn[i]);
		}

		if (st == RRC_OK) {
			st = rrc_found_prepare(conn[i], f->voters, settings, list, &digest[i]);
		}

		if (st != RRC_OK) {
			fprintf(stderr, "rr_bench: founding: node 127.0.0.1:%u answered %s\n", (unsigned) port,
			        rrc_strerror(st));
			rc = 1;
		}
	}

	for (uint32_t i = 0; i < cl->nodes && rc == 0; i++) {
		rrc_status_t st = rrc_found_commit(conn[i], digest[i]);

		if (st != RRC_OK) {
			fprintf(stderr, "rr_bench: founding: the commit on 127.0.0.1:%u answered %s\n",
			        (unsigned) cl->cfgs[i].global.listen_port, rrc_strerror(st));
			rc = 1;
		}
	}

	for (uint32_t i = 0; i < cl->nodes; i++) {
		rrc_close(conn[i]);
	}

	rrc_options_free(o);
	rrc_node_addrs_free(list);
	rrc_found_settings_free(settings);

	f->rc = rc;
	atomic_store(&f->done, 1);
	return NULL;
}

rr_status_t bench_cluster_tick(bench_cluster_t *cl)
{
	for (uint32_t i = 0; i < cl->nodes; i++) {
		rr_status_t st = rr_server_tick(cl->srv[i]);

		if (st != RR_OK) {
			fprintf(stderr, "rr_bench: node %u failed its tick, status %d\n", i + 1u, (int) st);
			return st;
		}

		if (!rr_server_founded(cl->srv[i])) {
			continue;
		}

		uint64_t now = 0;

		st = rr_clock_monotonic_us(&now);

		if (st != RR_OK) {
			return st;
		}

		if (cl->founded_us[i] == 0) {
			cl->founded_us[i] = now;
			continue;
		}

		if (now - cl->founded_us[i] < FOUNDED_GRACE_US) {
			continue;
		}

		cl->founded_us[i] = 0;
		rr_server_destroy(cl->srv[i]);
		cl->srv[i] = NULL;
		st = rr_server_create(&cl->cfgs[i], &cl->srv[i]);

		if (st != RR_OK) {
			fprintf(stderr, "rr_bench: node %u did not start again after founding, status %d\n",
			        i + 1u, (int) st);
			return st;
		}
	}

	return RR_OK;
}

/* One tick of every node, then a pause: the set-up is not measured. */
static rr_status_t setup_step(bench_cluster_t *cl, uint64_t end, const char *waiting_for)
{
	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	if (st != RR_OK) {
		return st;
	}

	if (now >= end) {
		fprintf(stderr, "rr_bench: gave up waiting for %s after %u s\n", waiting_for,
		        SETUP_WAIT_US / 1000000u);
		return RR_ERR_TIMEOUT;
	}

	st = bench_cluster_tick(cl);
	rr_clock_sleep_ms(1);
	return st;
}

int bench_cluster_leader(const bench_cluster_t *cl, uint32_t group_id)
{
	for (uint32_t i = 0; i < cl->nodes; i++) {
		if (cl->srv[i] != NULL && rr_server_is_leader(cl->srv[i], group_id)) {
			return (int) i;
		}
	}

	return -1;
}

static bool founding_pending(const bench_cluster_t *cl)
{
	for (uint32_t i = 0; i < cl->nodes; i++) {
		if (rr_server_founded(cl->srv[i])) {
			return true;
		}
	}

	return false;
}

static rr_status_t found(bench_cluster_t *cl, const bench_replicate_t *c)
{
	static founding_t f;
	uint64_t end = 0;
	rr_status_t st = rr_clock_monotonic_us(&end);

	if (st != RR_OK) {
		return st;
	}

	end += SETUP_WAIT_US;

	memset(&f, 0, sizeof(f));
	f.cl = cl;
	f.voters = cl->voters;
	f.max_inflight_appends = c->max_inflight_appends;
	f.max_frame_bytes = c->max_frame_bytes;

	if (rr_thread_create(&f.thread, found_work, &f) != RR_OK) {
		return RR_ERR_IO;
	}

	while (st == RR_OK && !atomic_load(&f.done)) {
		st = setup_step(cl, end, "the founding requests");
	}

	rr_status_t joined = rr_thread_join(&f.thread, NULL);

	st = st == RR_OK ? joined : st;

	if (st == RR_OK && f.rc != 0) {
		st = RR_ERR_IO;
	}

	while (st == RR_OK && founding_pending(cl)) {
		st = setup_step(cl, end, "the founded nodes to start as members");
	}

	return st;
}

/* The topic of the run, in the default group, settled on every node. */
static rr_status_t make_topic(bench_cluster_t *cl, uint32_t *topic_id)
{
	rr_server_topic_spec_t spec = {.name = BENCH_FIXTURE_TOPIC, .partition_count = 1};
	uint64_t end = 0;
	uint64_t index = 0;
	rr_status_t st = rr_clock_monotonic_us(&end);

	if (st != RR_OK) {
		return st;
	}

	end += SETUP_WAIT_US;

	/* A new cluster answers EXT_MISSING or TIMEOUT until every node reported in. */
	for (;;) {
		int leader = bench_cluster_leader(cl, RR_GROUP_CLUSTER_ID);

		st = leader < 0 ? RR_ERR_DENIED
		                : rr_server_topic_create(cl->srv[leader], &spec, topic_id, &index);

		if (st != RR_ERR_DENIED && st != RR_ERR_EXT_MISSING && st != RR_ERR_TIMEOUT) {
			break;
		}

		rr_status_t step = setup_step(cl, end, "the topic create");

		if (step != RR_OK) {
			return step;
		}
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: the topic create failed, status %d\n", (int) st);
		return st;
	}

	for (uint32_t i = 0; st == RR_OK && i < cl->nodes;) {
		if (rr_server_topic_settled(cl->srv[i], index, *topic_id)) {
			i++;
		} else {
			st = setup_step(cl, end, "the topic on every node");
		}
	}

	while (st == RR_OK && bench_cluster_leader(cl, RR_GROUP_DEFAULT_ID) < 0) {
		st = setup_step(cl, end, "a leader of the default group");
	}

	return st;
}

rr_status_t bench_cluster_start(bench_cluster_t *cl, const bench_replicate_t *c, uint32_t *topic_id)
{
	memset(cl, 0, sizeof(*cl));
	cl->nodes = 1u + c->followers;
	cl->voters = cl->nodes == BENCH_NODES_MAX ? 5u : 3u;

	rr_status_t st = fmt(cl->admin_cert, sizeof(cl->admin_cert), "%s/admin.crt", c->certs);

	if (st == RR_OK) {
		st = fmt(cl->admin_key, sizeof(cl->admin_key), "%s/admin.key", c->certs);
	}

	if (st == RR_OK) {
		st = fmt(cl->node_ca, sizeof(cl->node_ca), "%s/nodes-ca.pem", c->certs);
	}

	if (st != RR_OK) {
		fprintf(stderr, "rr_bench: a path is too long (--certs = %s)\n", c->certs);
		return st;
	}

	st = bench_make_dir(c->dir);

	if (st == RR_ERR_EXISTS) {
		fprintf(stderr, "rr_bench: the folder is not empty (--dir = %s)\n", c->dir);
		return st;
	}

	for (uint32_t i = 0; st == RR_OK && i < cl->nodes; i++) {
		st = node_config(cl, c, i);

		if (st == RR_OK) {
			st = rr_server_create(&cl->cfgs[i], &cl->srv[i]);

			if (st != RR_OK) {
				fprintf(stderr,
				        "rr_bench: node %u did not start, status %d (port %u, --certs = %s)\n",
				        i + 1u, (int) st, (unsigned) c->ports[i], c->certs);
			}
		}
	}

	if (st == RR_OK) {
		st = found(cl, c);
	}

	if (st == RR_OK) {
		st = make_topic(cl, topic_id);
	}

	return st;
}

void bench_cluster_stop(bench_cluster_t *cl)
{
	for (uint32_t i = 0; i < cl->nodes; i++) {
		rr_server_destroy(cl->srv[i]);
		cl->srv[i] = NULL;
	}
}
