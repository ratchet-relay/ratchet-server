/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testcluster.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/format/topic_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"
#include "testfound.h"
#include "testport.h"
#include "testtime.h"

#define ALL_NODES TC_SLOTS
#define FOUND_RESTART_US 300000ull
#define CHECKPOINT_INTERVAL_MS 50u

uint16_t tc_ports[ALL_NODES];
rr_server_t *tc_srv[ALL_NODES];

static rr_config_t cfgs[ALL_NODES];
static rr_thread_t threads[ALL_NODES];
static int slot_index[ALL_NODES];
static int restarts[ALL_NODES]; /* restarts as a member since start_slot; guarded by state_mu */
static int active_nodes = TC_NODES;
static char root[128];
static rr_mutex_t state_mu;
static atomic_bool stopping;
static atomic_bool node_stopping[ALL_NODES];
static rrt_ca_t pki_ca;
static bool pki_ready;
static uint32_t window_messages;
static uint32_t client_keepalive_ms;
static uint32_t checkpoint_interval_ms = CHECKPOINT_INTERVAL_MS;

static void rm_tree(const char *path);

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rm_tree(path);
	}

	return RR_OK;
}

static void rm_tree(const char *path)
{
	char base[1024];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_remove(path);
	}
}

void tc_cert_path(const char *who, char *out, size_t cap)
{
	snprintf(out, cap, "%s/%s.crt", root, who);
}

void tc_key_path(const char *who, char *out, size_t cap)
{
	snprintf(out, cap, "%s/%s.key", root, who);
}

void tc_ca_path(char *out, size_t cap)
{
	snprintf(out, cap, "%s/ca.crt", root);
}

/* One line on stderr for a failed step of the setup. Returns 1. */
static int setup_failed(const char *step, const char *path, int status)
{
	fprintf(stderr, "testcluster: %s %s failed: status %d\n", step, path, status);
	return 1;
}

/* One line on stderr for a failed step of node slot i. Returns 1. */
static int node_failed(const char *step, int i, int status)
{
	fprintf(stderr, "testcluster: %s of node slot %d (127.0.0.1:%u) failed: status %d\n", step, i,
	        (unsigned) tc_ports[i], status);
	return 1;
}

static int make_pki(void)
{
	char cert[160];
	char key[160];
	int rc = 0;

	if (pki_ready) {
		rrt_ca_free(&pki_ca);
		pki_ready = false;
	}

	rr_status_t st = rr_dir_create_all(root);

	if (st != RR_OK) {
		return setup_failed("create the folder", root, st);
	}

	rc = rrt_ca_create(&pki_ca, "rr cluster test ca");

	if (rc != 0) {
		return setup_failed("create the test CA for", root, rc);
	}

	pki_ready = true;
	tc_ca_path(cert, sizeof(cert));
	rc = rrt_ca_write(&pki_ca, cert);

	if (rc != 0) {
		return setup_failed("write the CA to", cert, rc);
	}

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	rc = rrt_issue(&pki_ca, TC_ADMIN, cert, key);

	if (rc != 0) {
		return setup_failed("issue the admin certificate", cert, rc);
	}

	tc_cert_path("user", cert, sizeof(cert));
	tc_key_path("user", key, sizeof(key));
	rc = rrt_issue(&pki_ca, TC_USER, cert, key);

	if (rc != 0) {
		return setup_failed("issue the user certificate", cert, rc);
	}

	return 0;
}

void tc_node_uri(int i, char *out, size_t cap)
{
	rrt_node_uri(out, cap, "127.0.0.1", tc_ports[i]);
}

/* The certificate of node i + 1 names 127.0.0.1 and the port that the node listens on. */
static int issue_node(int i)
{
	char name[16];
	char cert[160];
	char key[160];

	snprintf(name, sizeof(name), "node%d", i + 1);
	tc_cert_path(name, cert, sizeof(cert));
	tc_key_path(name, key, sizeof(key));
	return rrt_issue_node(&pki_ca, "127.0.0.1", tc_ports[i], cert, key);
}

int tc_setup(const char *dir)
{
	snprintf(root, sizeof(root), "%s", dir);
	rm_tree(root);
	return make_pki();
}

static void make_config(int i)
{
	rr_config_t *c = &cfgs[i];
	rr_global_config_t *g;

	rr_config_defaults(c);
	g = &c->global;
	g->node_id = (uint32_t) i + 1;
	g->encryption_enabled = false;
	c->topic_defaults.encryption_enabled = false;
	g->txlog_file_bytes = 1u << 20;
	g->checkpoint_interval_ms = checkpoint_interval_ms;
	g->txlog_retain_bytes = 0;
	g->listener = true;
	g->max_connections = 16;
	snprintf(g->admin_principal, sizeof(g->admin_principal), "%s", TC_ADMIN);
	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = tc_ports[i];
	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), "%s/node%d.crt", root, i + 1);
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), "%s/node%d.key", root, i + 1);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), "%s/ca.crt", root);
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), "%s/n%d/txlog", root, i + 1);
	snprintf(g->data_dir, sizeof(g->data_dir), "%s/n%d/topics", root, i + 1);
	snprintf(g->datadir, sizeof(g->datadir), "%s/n%d", root, i + 1);

	g->server_role = RR_ROLE_CLUSTERED;

	if (window_messages != 0) {
		g->window_messages = window_messages;
	}

	if (client_keepalive_ms != 0) {
		g->client_keepalive_ms = client_keepalive_ms;
	}
}

void tc_set_window(uint32_t messages)
{
	window_messages = messages;
}

void tc_set_checkpoint_interval(uint32_t ms)
{
	checkpoint_interval_ms = ms != 0 ? ms : CHECKPOINT_INTERVAL_MS;
}

void tc_set_client_keepalive(uint32_t ms)
{
	client_keepalive_ms = ms;
}

/* A founded node is destroyed and created again after the grace time, as rrd does. */
static rr_status_t restart_founded(int i, uint64_t *since_us)
{
	uint64_t now = 0;
	rr_status_t st = rr_clock_monotonic_us(&now);

	if (st != RR_OK) {
		return st;
	}

	if (*since_us == 0) {
		*since_us = now;
		return RR_OK;
	}

	if (now - *since_us < FOUND_RESTART_US) {
		return RR_OK;
	}

	rr_server_destroy(tc_srv[i]);
	tc_srv[i] = NULL;
	*since_us = 0;
	restarts[i]++;
	return rr_server_create(&cfgs[i], &tc_srv[i]);
}

static void *run_main(void *arg)
{
	int i = *(int *) arg;
	uint64_t found_us = 0;
	rr_status_t st = RR_OK;
	const char *step = "tick";

	while (st == RR_OK && !atomic_load(&stopping) && !atomic_load(&node_stopping[i])) {
		rr_mutex_lock(&state_mu);
		step = "tick";
		st = rr_server_tick(tc_srv[i]);

		if (st == RR_OK && rr_server_founded(tc_srv[i])) {
			step = "restart as a member";
			st = restart_founded(i, &found_us);
		}

		rr_mutex_unlock(&state_mu);
		rr_clock_sleep_ms(1);
	}

	if (st != RR_OK && !atomic_load(&stopping) && !atomic_load(&node_stopping[i])) {
		(void) node_failed(step, i, st);
	}

	return (void *) (long) st;
}

/* Make the folders and the server of slot i from its config. */
static int create_node(int i)
{
	make_config(i);

	rr_status_t st = rr_dir_create_all(cfgs[i].global.txlog_dir);

	if (st != RR_OK) {
		return setup_failed("create txlog_dir", cfgs[i].global.txlog_dir, st);
	}

	st = rr_dir_create_all(cfgs[i].global.data_dir);

	if (st != RR_OK) {
		return setup_failed("create data_dir", cfgs[i].global.data_dir, st);
	}

	st = rr_server_create(&cfgs[i], &tc_srv[i]);

	if (st != RR_OK) {
		return node_failed("rr_server_create", i, st);
	}

	return 0;
}

static int start_nodes(int count)
{
	active_nodes = count;
	atomic_store(&stopping, false);

	rr_status_t st = rr_mutex_init(&state_mu);

	if (st != RR_OK) {
		return setup_failed("init the state mutex for", root, st);
	}

	for (int i = 0; i < count; i++) {
		tc_ports[i] = rrt_port_reserve();
		slot_index[i] = i;
		atomic_store(&node_stopping[i], false);

		int rc = issue_node(i);

		if (rc != 0) {
			return node_failed("issue the certificate", i, rc);
		}
	}

	for (int i = 0; i < count; i++) {
		if (create_node(i) != 0) {
			return 1;
		}
	}

	for (int i = 0; i < count; i++) {
		st = rr_thread_create(&threads[i], run_main, &slot_index[i]);

		if (st != RR_OK) {
			return node_failed("start the thread", i, st);
		}
	}

	return 0;
}

static int found_nodes(int count)
{
	char cert[160];
	char key[160];
	char ca[160];

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	return rrt_found_run(cert, key, ca, tc_ports, count, (unsigned) count);
}

/* After a founding that did not settle: what each node and the leaders look like now. */
static void show_founding(int count)
{
	int leader = tc_leader();
	int cluster_leader = tc_cluster_leader();

	fprintf(stderr,
	        "testcluster: the founded cluster did not settle: default leader slot %d, "
	        "cluster leader slot %d\n",
	        leader, cluster_leader);
	rr_mutex_lock(&state_mu);

	for (int i = 0; i < count; i++) {
		bool up = tc_srv[i] != NULL;
		bool admin = false;
#ifdef RR_TEST_HOOKS
		admin = up && rr_server_test_admin_ready(tc_srv[i]);
#endif
		fprintf(stderr,
		        "testcluster:   slot %d (127.0.0.1:%u): server %s, restarted as a member %s, "
		        "member restarts %d, admin ready %s\n",
		        i, (unsigned) tc_ports[i], up ? "up" : "gone",
		        up && !rr_server_founded(tc_srv[i]) ? "yes" : "no", restarts[i],
		        admin ? "yes" : "no");
	}

	rr_mutex_unlock(&state_mu);
}

/*
 * True when every node has restarted as a member, a leader is elected and the cluster leader takes
 * admin requests, within about 30 s.
 */
static int wait_founded(int count)
{
	for (int t = 0; t < rrt_tries(600); t++) {
		int restarted = 0;
		bool ready = false;

		rr_mutex_lock(&state_mu);

		for (int i = 0; i < count; i++) {
			restarted += tc_srv[i] != NULL && !rr_server_founded(tc_srv[i]);
#ifdef RR_TEST_HOOKS
			ready = ready || (tc_srv[i] != NULL && rr_server_test_admin_ready(tc_srv[i]));
#else
			ready = true;
#endif
		}

		rr_mutex_unlock(&state_mu);

		if (restarted == count && ready && tc_leader() >= 0) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	show_founding(count);
	return 1;
}

int tc_start(void)
{
	return start_nodes(TC_NODES) != 0 || found_nodes(TC_NODES) != 0 || wait_founded(TC_NODES) != 0;
}

int tc_start_forming(int nodes)
{
	if (nodes < 1 || nodes > TC_SLOTS) {
		fprintf(stderr, "testcluster: %d forming nodes, the slots hold 1 to %d\n", nodes, TC_SLOTS);
		return 1;
	}

	return start_nodes(nodes);
}

/* Start the server of slot i on its port, with the files that are in its folder. */
static int start_slot(int i)
{
	restarts[i] = 0;

	if (create_node(i) != 0) {
		return 1;
	}

	rr_status_t st = rr_thread_create(&threads[i], run_main, &slot_index[i]);

	if (st != RR_OK) {
		return node_failed("start the thread", i, st);
	}

	return 0;
}

int tc_start_joiner(void)
{
	int i = TC_NODES;

	slot_index[i] = i;
	atomic_store(&node_stopping[i], false);
	tc_ports[i] = rrt_port_reserve();

	int rc = issue_node(i);

	if (rc != 0) {
		return node_failed("issue the certificate", i, rc);
	}

	return start_slot(i);
}

int tc_wait_joiner_member(void)
{
	for (int t = 0; t < rrt_tries(600); t++) {
		rr_mutex_lock(&state_mu);

		bool member = restarts[TC_NODES] > 0 && tc_srv[TC_NODES] != NULL;

		rr_mutex_unlock(&state_mu);

		if (member) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	rr_mutex_lock(&state_mu);
	fprintf(stderr, "testcluster: joiner slot %d (127.0.0.1:%u) not a member: server %s\n",
	        TC_NODES, (unsigned) tc_ports[TC_NODES], tc_srv[TC_NODES] != NULL ? "up" : "gone");
	rr_mutex_unlock(&state_mu);
	return 1;
}

static int restart_wiped(int i)
{
	char dir[160];

	tc_stop_node(i);
	snprintf(dir, sizeof(dir), "%s/n%d", root, i + 1);
	rm_tree(dir);
	atomic_store(&node_stopping[i], false);
	return start_slot(i);
}

int tc_restart_joiner(void)
{
	return restart_wiped(TC_NODES);
}

int tc_resume_joiner(void)
{
	atomic_store(&node_stopping[TC_NODES], false);
	return start_slot(TC_NODES);
}

int tc_lose_joiner_cluster_copy(void)
{
	const char *txlog = cfgs[TC_NODES].global.txlog_dir;
	rr_path_kind_t kind = RR_PATH_OTHER;
	char copy[RR_PATH_MAX + 16];
	char mark[RR_PATH_MAX + 16];
	char data[RR_PATH_MAX + 16];

	snprintf(copy, sizeof(copy), "%s/0", txlog);
	snprintf(mark, sizeof(mark), "%s/0.held", txlog);
	snprintf(data, sizeof(data), "%s/1", txlog);

	if (rr_path_kind(copy, &kind) != RR_OK || rr_path_kind(mark, &kind) != RR_OK ||
	    rr_path_kind(data, &kind) != RR_OK) {
		return 1;
	}

	rm_tree(copy);

	return rr_file_unlink(mark) != RR_OK || rr_path_kind(copy, &kind) != RR_ERR_NOT_FOUND;
}

int tc_found_again(void)
{
	for (int i = 0; i < TC_NODES; i++) {
		tc_stop_node(i);
	}

	for (int i = 0; i < TC_NODES; i++) {
		if (restart_wiped(i) != 0) {
			return 1;
		}
	}

	return found_nodes(TC_NODES) != 0 || wait_founded(TC_NODES) != 0;
}

void tc_stop(void)
{
	atomic_store(&stopping, true);
	rr_mutex_lock(&state_mu);

	for (int i = 0; i < ALL_NODES; i++) {
		if (tc_srv[i] != NULL) {
			rr_server_stop(tc_srv[i]);
		}
	}

	rr_mutex_unlock(&state_mu);

	for (int i = 0; i < ALL_NODES; i++) {
		if (tc_srv[i] != NULL) {
			rr_thread_join(&threads[i], NULL);
			rr_server_destroy(tc_srv[i]);
			tc_srv[i] = NULL;
		}
	}

	rr_mutex_destroy(&state_mu);
}

static void end_node(int i, void (*close_server)(rr_server_t *))
{
	if (i < 0 || i >= ALL_NODES) {
		return;
	}

	rr_mutex_lock(&state_mu);

	if (tc_srv[i] == NULL) {
		rr_mutex_unlock(&state_mu);
		return;
	}

	atomic_store(&node_stopping[i], true);
	rr_server_stop(tc_srv[i]);
	rr_mutex_unlock(&state_mu);
	rr_thread_join(&threads[i], NULL);
	rr_mutex_lock(&state_mu);
	close_server(tc_srv[i]);
	tc_srv[i] = NULL;
	rr_mutex_unlock(&state_mu);
}

void tc_stop_node(int i)
{
	end_node(i, rr_server_destroy);
}

#ifdef RR_TEST_HOOKS
void tc_crash_node(int i)
{
	end_node(i, rr_server_test_crash_close);
}
#endif

int tc_leader(void)
{
	int found = -1;

	rr_mutex_lock(&state_mu);

	for (int i = 0; i < active_nodes && found < 0; i++) {
		if (tc_srv[i] != NULL && rr_server_is_leader(tc_srv[i], RR_GROUP_DEFAULT_ID)) {
			found = i;
		}
	}

	rr_mutex_unlock(&state_mu);
	return found;
}

int tc_cluster_leader(void)
{
	int found = -1;

	rr_mutex_lock(&state_mu);

	for (int i = 0; i < active_nodes && found < 0; i++) {
		if (tc_srv[i] != NULL && rr_server_is_leader(tc_srv[i], RR_GROUP_CLUSTER_ID)) {
			found = i;
		}
	}

	rr_mutex_unlock(&state_mu);
	return found;
}

int tc_leads(int node, uint32_t group_id)
{
	int leads;

	rr_mutex_lock(&state_mu);
	leads = group_id == RR_GROUP_CLUSTER_ID
	            ? rr_server_is_leader(tc_srv[node], RR_GROUP_CLUSTER_ID)
	            : rr_server_is_leader(tc_srv[node], RR_GROUP_DEFAULT_ID);
	rr_mutex_unlock(&state_mu);
	return leads;
}

rr_status_t tc_topic_find(int node, const char *name, uint32_t *topic_id)
{
	rr_status_t st;

	rr_mutex_lock(&state_mu);
	st = rr_server_topic_find(tc_srv[node], name, topic_id);
	rr_mutex_unlock(&state_mu);
	return st;
}

uint64_t tc_acl_version(int node)
{
	uint64_t v;

	rr_mutex_lock(&state_mu);
	v = rr_server_acl_version(tc_srv[node]);
	rr_mutex_unlock(&state_mu);
	return v;
}

int tc_authorize(int node, const char *principal, const char *topic, uint8_t action)
{
	int ok;

	rr_mutex_lock(&state_mu);
	ok = rr_server_authorize(tc_srv[node], principal, topic, action);
	rr_mutex_unlock(&state_mu);
	return ok;
}

int tc_wait_allowed(const char *principal, const char *topic, uint8_t action)
{
	for (int t = 0; t < rrt_tries(600); t++) {
		int ok = 0;

		for (int i = 0; i < active_nodes; i++) {
			ok += tc_authorize(i, principal, topic, action) != 0;
		}

		if (ok == active_nodes) {
			return 0;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

rrc_status_t tc_acl_change(rrc_conn_t *c, uint64_t version, const tc_acl_row_t *rows, size_t count,
                           const rrc_acl_changed_t **out)
{
	rrc_acl_batch_t *batch = NULL;
	rrc_status_t st = rrc_acl_batch_new(&batch);

	for (size_t i = 0; st == RRC_OK && i < count; i++) {
		st = rrc_acl_batch_add(batch, rows[i].op, rows[i].rule.principal, rows[i].rule.topic,
		                       rows[i].rule.actions);
	}

	if (st == RRC_OK) {
		st = rrc_acl_change(c, version, batch, out);
	}

	rrc_acl_batch_free(batch);
	return st;
}

static rrc_status_t topic_options(const tc_topic_t *t, rrc_topic_options_t *o)
{
	rrc_status_t st = rrc_topic_options_set_partitions(o, t->partitions);

	if (st == RRC_OK) {
		st = rrc_topic_options_set_max_message_bytes(o, t->max_message_bytes);
	}

	if (st == RRC_OK) {
		st = rrc_topic_options_set_segment_bytes(o, t->segment_bytes);
	}

	if (st == RRC_OK) {
		st = rrc_topic_options_set_retention_ms(o, t->retention_ms);
	}

	if (st == RRC_OK) {
		st = rrc_topic_options_set_encryption(o, t->encryption);
	}

	for (size_t i = 0; st == RRC_OK && i < t->extension_count; i++) {
		st = rrc_topic_options_add_extension(o, t->extensions[i]);
	}

	if (st == RRC_OK) {
		st = rrc_topic_options_set_force(o, t->force);
	}

	if (st == RRC_OK && (t->group != NULL || t->create_group != 0)) {
		st = rrc_topic_options_set_group(o, t->group, t->create_group);
	}

	return st;
}

rrc_status_t tc_topic_create(rrc_conn_t *c, const char *name, const tc_topic_t *t,
                             const rrc_topic_created_t **out)
{
	rrc_topic_options_t *o = NULL;
	rrc_status_t st = RRC_OK;

	if (t != NULL) {
		st = rrc_topic_options_new(&o);

		if (st == RRC_OK) {
			st = topic_options(t, o);
		}
	}

	if (st == RRC_OK) {
		st = rrc_topic_create(c, name, o, out);
	}

	rrc_topic_options_free(o);
	return st;
}
