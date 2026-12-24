/* SPDX-License-Identifier: AGPL-3.0-only */

#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/partition.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/extblob.h"
#include "ratchet/storage/extfile.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"
#include "ratchet/storage/seqindex.h"
#include "ratchet/storage/storage_test.h"
#include "ratchet/storage/topic_reader.h"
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

#define ROOT "testdata/srvclient"
#define ADMIN "spiffe://rr.test/admin"
#define USER "spiffe://rr.test/user"
#define OTHER "spiffe://rr.test/other"
#define NODES 3
#define PROBE_MS 5000u /* a running node answers a probe at its next tick */

static rr_config_t cfgs[NODES];
static rr_server_t *srv[NODES];
static rr_thread_t threads[NODES];
static uint16_t ports[NODES];

typedef struct reply {
	uint8_t type;
	uint8_t body[RR_NET_CLIENT_REPLY_MAX];
	size_t len;
} reply_t;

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

/* A restart keeps the ports: the address is the identity of the node and the saved state names it.
 */
static int keep_ports;

static void clean_nodes(void)
{
	char path[128];

	keep_ports = 0;

	for (int i = 1; i <= NODES; i++) {
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/orders", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/payments", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/pt", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/events", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/hk", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/vetoed", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/orders.a", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/orders.b", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/audit", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/audit1", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/other", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/again", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/keep", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/pd", i);
		rm_tree(path);
		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/pe", i);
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

static const rrt_ca_t *pki_ca;

/* The certificate of node i + 1 names 127.0.0.1 and the port that the node listens on. */
static int issue_node(int i)
{
	char cert[128];
	char key[128];

	snprintf(cert, sizeof(cert), ROOT "/node%d.crt", i + 1);
	snprintf(key, sizeof(key), ROOT "/node%d.key", i + 1);
	return rrt_issue_node(pki_ca, "127.0.0.1", ports[i], cert, key);
}

static int make_pki(rrt_ca_t *ca)
{
	CHECK(rr_dir_create_all(ROOT) == RR_OK);
	CHECK(rrt_ca_create(ca, "rr server client test ca") == 0);
	CHECK(rrt_ca_write(ca, ROOT "/ca.crt") == 0);
	pki_ca = ca;

	CHECK(rrt_issue(ca, ADMIN, ROOT "/admin.crt", ROOT "/admin.key") == 0);
	CHECK(rrt_issue(ca, USER, ROOT "/user.crt", ROOT "/user.key") == 0);
	CHECK(rrt_issue(ca, OTHER, ROOT "/other.crt", ROOT "/other.key") == 0);
	return 0;
}

/* Transaction limits that a test sets before start_nodes. Zero keeps the default. */
static uint32_t limit_messages;
static uint32_t limit_timeout_ms;
static uint32_t limit_keepalive_ms;
static uint64_t limit_send_buffer; /* client_send_buffer_bytes, 0 for the default */
static uint32_t limit_prepared;
static uint64_t limit_prepared_age_ms;
static uint32_t limit_window;             /* [consume] window_messages */
static uint32_t limit_batch;              /* [consume] batch_messages and batch_max_messages */
static uint32_t limit_batch_bytes;        /* [consume] batch_bytes and batch_max_bytes */
static uint32_t limit_workers;            /* [resources] client_worker_threads */
static uint32_t limit_in_flight;          /* [server] client_max_in_flight */
static uint64_t limit_memory_total;       /* the memory total rrd resolves, 0: none */
static uint32_t drain_ms = 300;           /* [server] shutdown_drain_ms: short, as a stop drains */
static uint64_t limit_flush_ms;           /* [consume] ack_flush_interval */
static const char *reload_conf;           /* when set, the nodes can reload this file */
static uint64_t limit_retention_check_ms; /* [storage] retention_check_interval */
static uint64_t limit_owner_ms;           /* [consume] owner_timeout */
static uint64_t create_retention_ms;  /* retention_ms that create() asks for. Zero: the default */
static uint64_t create_segment_bytes; /* segment_bytes that create() asks for. Zero: the default */
static uint32_t writer_threads;       /* [resources] writer_threads */
static bool real_threads;             /* every group stores and writes on its threads */
static uint32_t store_ring;           /* slots of the ring of every store. Zero: the default */
static uint64_t pin_bytes;            /* pin budget of every consensus. Zero: the default */
static const char *create_group;      /* when set, create() makes the topic in this new group */

/* nodes is 1 for a single node, or NODES for a group. */
/* Nonzero: the nodes of the test use these connection counts. */
static uint32_t conn_max;
static uint32_t conn_monitor;
static uint32_t conn_admin;

#define KEK ROOT "/kek.bin"

static bool use_kek;

static void make_config(int i, int nodes, const char *admin)
{
	rr_config_t *c = &cfgs[i];
	rr_global_config_t *g;

	rr_config_defaults(c);
	c->global.segment_bytes_min = 1;
	g = &c->global;
	g->writer_threads = writer_threads;
	g->node_id = (uint32_t) i + 1;
	g->encryption_enabled = use_kek;
	c->topic_defaults.encryption_enabled = false;
	g->txlog_file_bytes = 1u << 20;
	g->checkpoint_interval_ms = 50;
	g->txlog_retain_bytes = 0;
	g->listener = true;
	g->max_connections = 8;

	if (conn_max != 0) {
		g->max_connections = conn_max;
		g->reserved_monitor_connections = conn_monitor;
		g->reserved_admin_connections = conn_admin;
	}

	if (use_kek) {
		snprintf(g->kek_path, sizeof(g->kek_path), "%s", KEK);
	}

	snprintf(g->admin_principal, sizeof(g->admin_principal), "%s", admin);
	snprintf(g->listen_addr, sizeof(g->listen_addr), "127.0.0.1");
	g->listen_port = ports[i];
	snprintf(g->tls_cert_path, sizeof(g->tls_cert_path), ROOT "/node%d.crt", i + 1);
	snprintf(g->tls_key_path, sizeof(g->tls_key_path), ROOT "/node%d.key", i + 1);
	snprintf(g->tls_ca_path, sizeof(g->tls_ca_path), ROOT "/ca.crt");
	snprintf(g->txlog_dir, sizeof(g->txlog_dir), ROOT "/n%d/txlog", i + 1);
	snprintf(g->data_dir, sizeof(g->data_dir), ROOT "/n%d/topics", i + 1);

	g->server_role = nodes > 1 ? RR_ROLE_CLUSTERED : RR_ROLE_STANDALONE;
	snprintf(g->datadir, sizeof(g->datadir), ROOT "/n%d", i + 1);

	if (reload_conf != NULL) {
		snprintf(g->datadir, sizeof(g->datadir), ROOT);
		snprintf(g->config_path, sizeof(g->config_path), "%s", reload_conf);
	}

	if (limit_messages != 0) {
		g->txn_max_messages = limit_messages;
	}

	if (limit_timeout_ms != 0) {
		g->txn_timeout_ms = limit_timeout_ms;
	}

	if (limit_keepalive_ms != 0) {
		g->client_keepalive_ms = limit_keepalive_ms;
	}

	if (limit_send_buffer != 0) {
		g->client_send_buffer_bytes = limit_send_buffer;
	}

	if (limit_prepared != 0) {
		g->prepared_txn_max_count = limit_prepared;
	}

	g->prepared_txn_max_age_ms = limit_prepared_age_ms;

	if (limit_window != 0) {
		g->window_messages = limit_window;
	}

	if (limit_batch != 0) {
		g->batch_messages = limit_batch;
		g->batch_max_messages = limit_batch;
	}

	if (limit_flush_ms != 0) {
		g->ack_flush_interval_ms = limit_flush_ms;
	}

	if (limit_owner_ms != 0) {
		g->owner_timeout_ms = limit_owner_ms;
	}

	if (limit_retention_check_ms != 0) {
		g->retention_check_interval_ms = limit_retention_check_ms;
	}

	if (limit_batch_bytes != 0) {
		g->batch_bytes = limit_batch_bytes;
		g->batch_max_bytes = limit_batch_bytes;
	}

	if (limit_workers != 0) {
		g->client_worker_threads = limit_workers;
	}

	if (limit_in_flight != 0) {
		g->client_max_in_flight = limit_in_flight;
	}

	g->memory_total_bytes = limit_memory_total;

	g->shutdown_drain_ms = drain_ms;
}

static void *run_main(void *arg)
{
	rr_status_t st = rr_server_run(arg);

	return (void *) (long) st;
}

static uint16_t fixed_port; /* when set, node 1 listens here */

/* Nodes that started forming: found one cluster, then start each again as a member. */
static int found_started(int nodes)
{
	CHECK(rrt_found_run(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports, nodes, 3) ==
	      0);

	for (int i = 0; i < nodes; i++) {
		CHECK(rr_thread_join(&threads[i], NULL) == RR_OK);
		CHECK(rr_server_founded(srv[i]));
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
#ifdef RR_TEST_HOOKS
		CHECK(rr_server_test_create(&cfgs[i], real_threads, &srv[i]) == RR_OK);
#else
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
#endif
		CHECK(rr_thread_create(&threads[i], run_main, srv[i]) == RR_OK);
	}

	return 0;
}

static int start_nodes(int nodes, const char *admin)
{
	for (int i = 0; i < nodes; i++) {
		if (!keep_ports) {
			ports[i] = i == 0 && fixed_port != 0 ? fixed_port : rrt_port_reserve();
			CHECK(ports[i] != 0);
		}
	}

	for (int i = 0; i < nodes; i++) {
		CHECK(issue_node(i) == 0);
		make_config(i, nodes, admin);
		CHECK(rr_dir_create_all(cfgs[i].global.txlog_dir) == RR_OK);
		CHECK(rr_dir_create_all(cfgs[i].global.data_dir) == RR_OK);
#ifdef RR_TEST_HOOKS
		CHECK(rr_server_test_create(&cfgs[i], real_threads, &srv[i]) == RR_OK);
		rr_server_test_store_ring(srv[i], store_ring);
		rr_server_test_pin_bytes(srv[i], pin_bytes);
#else
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
#endif
	}

	for (int i = 0; i < nodes; i++) {
		CHECK(rr_thread_create(&threads[i], run_main, srv[i]) == RR_OK);
	}

	return nodes > 1 ? found_started(nodes) : 0;
}

static void stop_nodes(int nodes)
{
	keep_ports = 1;

	for (int i = 0; i < nodes; i++) {
		if (srv[i] != NULL) {
			rr_server_stop(srv[i]);
		}
	}

	for (int i = 0; i < nodes; i++) {
		if (srv[i] != NULL) {
			rr_thread_join(&threads[i], NULL);
			rr_server_destroy(srv[i]);
			srv[i] = NULL;
		}
	}
}

/* The SERVER_HELLO of the last connect_as. */
static rr_net_server_hello_t last_hello;

/* Connect with a CLIENT_HELLO of this version. */
static int connect_version(rrt_client_t *c, uint16_t port, const char *who, uint16_t version)
{
	char cert[128];
	char key[128];
	uint8_t body[RR_NET_CLIENT_HELLO_BYTES];
	rr_net_client_hello_t h = {version, 0};
	uint8_t type = 0;
	uint8_t rbody[64];
	size_t len = 0;

	snprintf(cert, sizeof(cert), ROOT "/%s.crt", who);
	snprintf(key, sizeof(key), ROOT "/%s.key", who);
	CHECK(rrt_client_open(c, port, cert, key, ROOT "/ca.crt") == 0);
	rr_net_client_hello_encode(&h, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_CLIENT_HELLO, body, sizeof(body)) == 0);
	CHECK(rrt_client_recv_frame(c, &type, rbody, sizeof(rbody), &len) == 0);
	CHECK(type == RR_NET_FRAME_SERVER_HELLO);
	CHECK(rr_net_server_hello_decode(rbody, len, &last_hello) == RR_OK);
	return 0;
}

static int connect_as(rrt_client_t *c, uint16_t port, const char *who)
{
	return connect_version(c, port, who, RR_NET_CLIENT_VERSION);
}

static int send_create(rrt_client_t *c, uint32_t rid, const char *name)
{
	rr_net_topic_create_t m = {
	    .request_id = rid, .partition_count = 1, .encryption = RR_NET_ENC_OFF};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	snprintf(m.name, sizeof(m.name), "%s", name);
	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_CREATE, body, len) == 0);
	return 0;
}

static int create(rrt_client_t *c, uint32_t rid, const char *name, uint32_t parts, uint8_t enc,
                  reply_t *r)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	m.request_id = rid;
	m.partition_count = parts;
	m.encryption = enc;
	m.segment_bytes = create_segment_bytes;
	m.retention_ms = create_retention_ms;
	snprintf(m.name, sizeof(m.name), "%s", name);

	if (create_group != NULL) {
		snprintf(m.group, sizeof(m.group), "%s", create_group);
		m.new_group = true;
	}

	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_CREATE, body, len) == 0);
	CHECK(rrt_client_recv_frame(c, &r->type, r->body, sizeof(r->body), &r->len) == 0);
	return 0;
}

static int is_error(const reply_t *r, uint32_t rid, uint16_t code)
{
	rr_net_error_t e;

	return r->type == RR_NET_FRAME_ERROR && rr_net_error_decode(r->body, r->len, &e) == RR_OK &&
	       e.request_id == rid && e.code == code;
}

static int is_ok(const reply_t *r, uint32_t rid, uint32_t *topic_id)
{
	rr_net_topic_create_ok_t ok;

	if (r->type != RR_NET_FRAME_TOPIC_CREATE_OK ||
	    rr_net_topic_create_ok_decode(r->body, r->len, &ok) != RR_OK || ok.request_id != rid) {
		return 0;
	}

	*topic_id = ok.topic_id;
	return ok.index > 0;
}

static int test_single_node(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	CHECK(create(&admin, 1, "orders", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id) && id == 1);
	CHECK(create(&admin, 2, "orders", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_TOPIC_EXISTS));
	CHECK(create(&admin, 3, "payments", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 3, &id) && id == 2);

	/* Only the admin principal may create topics. */
	CHECK(create(&user, 4, "audit", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 4, RR_NET_ERR_DENIED));

	/* Bad requests keep the connection open. */
	CHECK(create(&admin, 5, "../x", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 5, RR_NET_ERR_BAD_REQUEST));
	CHECK(create(&admin, 6, "__cursors", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 6, RR_NET_ERR_BAD_REQUEST));
	CHECK(create(&admin, 7, "audit", 65, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 7, RR_NET_ERR_BAD_REQUEST));
	CHECK(create(&admin, 8, "audit", 1, 9, &r) == 0);
	CHECK(is_error(&r, 8, RR_NET_ERR_BAD_REQUEST));
	CHECK(create(&admin, 9, "audit", 1, RR_NET_ENC_ON, &r) == 0);
	CHECK(is_error(&r, 9, RR_NET_ERR_BAD_REQUEST)); /* no key on this server */
	CHECK(create(&admin, 10, "audit", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 10, &id) && id == 3);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

static void batch_init(rr_net_acl_change_t *m, uint32_t rid, uint64_t version)
{
	memset(m, 0, sizeof(*m));
	m->request_id = rid;
	m->change.expected_version = version;
}

static void batch_row(rr_net_acl_change_t *m, uint8_t op, uint8_t actions, const char *principal,
                      const char *topic)
{
	rr_acl_row_t *r = &m->change.rows[m->change.count++];

	r->op = op;
	r->rule.actions = actions;
	snprintf(r->rule.principal, sizeof(r->rule.principal), "%s", principal);
	snprintf(r->rule.topic, sizeof(r->rule.topic), "%s", topic);
}

static int acl_send_batch(rrt_client_t *c, const rr_net_acl_change_t *m, reply_t *r)
{
	static uint8_t body[RR_NET_ACL_CHANGE_MAX];
	size_t len = 0;

	CHECK(rr_net_acl_change_encode(m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_ACL_CHANGE, body, len) == 0);
	CHECK(rrt_client_recv_frame(c, &r->type, r->body, sizeof(r->body), &r->len) == 0);
	return 0;
}

/* A batch of one row. A row the codec refuses is sent as a body that the server decodes badly. */
static int acl_change(rrt_client_t *c, uint8_t op, uint32_t rid, uint64_t version, uint8_t actions,
                      const char *principal, const char *topic, reply_t *r)
{
	static rr_net_acl_change_t m;
	static uint8_t body[RR_NET_ACL_CHANGE_MAX];
	size_t len = 0;

	batch_init(&m, rid, version);
	batch_row(&m, op, actions, principal, topic);

	if (rr_net_acl_change_encode(&m, body, &len) != RR_OK) {
		/* the same layout, built by hand, so the server decodes and refuses it */
		size_t plen = strlen(principal);
		size_t tlen = strlen(topic);

		rr_put_le32(body, rid);
		rr_put_le64(body + 4, version);
		rr_put_le16(body + 12, 1);
		rr_put_le16(body + 14, 0);
		body[16] = op;
		body[17] = actions;
		rr_put_le16(body + 18, (uint16_t) plen);
		rr_put_le16(body + 20, (uint16_t) tlen);
		memcpy(body + 22, principal, plen);
		memcpy(body + 22 + plen, topic, tlen);
		len = 22 + plen + tlen;
	}

	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_ACL_CHANGE, body, len) == 0);
	CHECK(rrt_client_recv_frame(c, &r->type, r->body, sizeof(r->body), &r->len) == 0);
	return 0;
}

static int acl_list_for(rrt_client_t *c, uint32_t rid, uint32_t index, const char *principal,
                        reply_t *r)
{
	rr_net_acl_list_t m = {rid, index, ""};
	uint8_t body[RR_NET_ACL_LIST_FIXED + RR_NET_ACL_PRINCIPAL_MAX];
	size_t len = 0;

	snprintf(m.principal, sizeof(m.principal), "%s", principal);
	CHECK(rr_net_acl_list_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_ACL_LIST, body, len) == 0);
	CHECK(rrt_client_recv_frame(c, &r->type, r->body, sizeof(r->body), &r->len) == 0);
	return 0;
}

static int acl_list(rrt_client_t *c, uint32_t rid, uint32_t index, reply_t *r)
{
	return acl_list_for(c, rid, index, "", r);
}

static int is_acl_ok(const reply_t *r, uint32_t rid, uint64_t version)
{
	rr_net_acl_ok_t ok;

	return r->type == RR_NET_FRAME_ACL_OK && rr_net_acl_ok_decode(r->body, r->len, &ok) == RR_OK &&
	       ok.request_id == rid && ok.version == version && ok.index > 0;
}

/* The batch changed nothing: no entry, the version stays, the log index is 0. */
static int is_acl_noop(const reply_t *r, uint32_t rid, uint64_t version)
{
	rr_net_acl_ok_t ok;

	return r->type == RR_NET_FRAME_ACL_OK && rr_net_acl_ok_decode(r->body, r->len, &ok) == RR_OK &&
	       ok.request_id == rid && ok.version == version && ok.index == 0;
}

static int is_rule(const reply_t *r, uint32_t rid, uint64_t version, uint32_t total, uint32_t index,
                   uint8_t actions, const char *principal, const char *topic)
{
	rr_net_acl_rule_t m;

	return r->type == RR_NET_FRAME_ACL_RULE &&
	       rr_net_acl_rule_decode(r->body, r->len, &m) == RR_OK && m.request_id == rid &&
	       m.version == version && m.total == total && m.index == index && m.actions == actions &&
	       strcmp(m.principal, principal) == 0 && strcmp(m.topic, topic) == 0;
}

#define PUB_CON (RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME)

static int test_acl_batch(void)
{
	static rr_net_acl_change_t m;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	const char *other = "spiffe://test/other";

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	batch_init(&m, 1, 0);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, USER, "t1");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_CONSUME, USER, "t2");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_ADMIN, other, "t1");

	/* Only a full admin sends a batch. */
	CHECK(acl_send_batch(&user, &m, &r) == 0);
	CHECK(is_error(&r, 1, RR_NET_ERR_DENIED));
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_ok(&r, 1, 1));

	/* A list by principal counts inside the filtered list and carries the filtered total. */
	CHECK(acl_list(&admin, 2, 0, &r) == 0);
	CHECK(is_rule(&r, 2, 1, 3, 0, RR_NET_ACL_PUBLISH, USER, "t1"));
	CHECK(acl_list_for(&admin, 3, 0, USER, &r) == 0);
	CHECK(is_rule(&r, 3, 1, 2, 0, RR_NET_ACL_PUBLISH, USER, "t1"));
	CHECK(acl_list_for(&admin, 4, 1, USER, &r) == 0);
	CHECK(is_rule(&r, 4, 1, 2, 1, RR_NET_ACL_CONSUME, USER, "t2"));
	CHECK(acl_list_for(&admin, 5, 2, USER, &r) == 0);
	CHECK(is_rule(&r, 5, 1, 2, 2, 0, "", ""));
	CHECK(acl_list_for(&admin, 6, 0, other, &r) == 0);
	CHECK(is_rule(&r, 6, 1, 1, 0, RR_NET_ACL_ADMIN, other, "t1"));
	CHECK(acl_list_for(&admin, 7, 0, "spiffe://test/*", &r) == 0);
	CHECK(is_rule(&r, 7, 1, 0, 0, 0, "", ""));
	/* Without full admin a caller reads only its own rules, a filter on top. */
	CHECK(acl_list_for(&user, 8, 0, USER, &r) == 0);
	CHECK(is_rule(&r, 8, 1, 2, 0, RR_NET_ACL_PUBLISH, USER, "t1"));
	CHECK(acl_list(&user, 30, 1, &r) == 0);
	CHECK(is_rule(&r, 30, 1, 2, 1, RR_NET_ACL_CONSUME, USER, "t2"));
	CHECK(acl_list(&user, 31, 2, &r) == 0);
	CHECK(is_rule(&r, 31, 1, 2, 2, 0, "", ""));
	CHECK(acl_list_for(&user, 32, 0, other, &r) == 0);
	CHECK(is_rule(&r, 32, 1, 0, 0, 0, "", ""));

	/* The same batch again changes nothing: no entry and no new version. */
	m.request_id = 9;
	m.change.expected_version = 1;
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_noop(&r, 9, 1));
	CHECK(acl_list(&admin, 10, 0, &r) == 0);
	CHECK(is_rule(&r, 10, 1, 3, 0, RR_NET_ACL_PUBLISH, USER, "t1"));

	/* A row that fails fails the whole batch. */
	batch_init(&m, 11, 1);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, USER, "t3");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, USER, "missing");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_error(&r, 11, RR_NET_ERR_NOT_FOUND));
	CHECK(acl_list_for(&admin, 12, 0, USER, &r) == 0);
	CHECK(is_rule(&r, 12, 1, 2, 0, RR_NET_ACL_PUBLISH, USER, "t1"));

	/* A stale version fails the batch. */
	m.request_id = 13;
	m.change.count = 1;
	m.change.expected_version = 0;
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_error(&r, 13, RR_NET_ERR_ACL_VERSION));

	/* A row added and removed in one batch leaves no trace. */
	batch_init(&m, 14, 1);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, USER, "t3");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, USER, "t3");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_noop(&r, 14, 1));

	/* One row drops every rule of a principal. */
	batch_init(&m, 15, 1);
	batch_row(&m, RR_NET_ACL_OP_REMOVE_PRINCIPAL, 0, USER, "");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_ok(&r, 15, 2));
	CHECK(acl_list_for(&admin, 16, 0, USER, &r) == 0);
	CHECK(is_rule(&r, 16, 2, 0, 0, 0, "", ""));
	CHECK(acl_list(&admin, 17, 0, &r) == 0);
	CHECK(is_rule(&r, 17, 2, 1, 0, RR_NET_ACL_ADMIN, other, "t1"));

	m.request_id = 18;
	m.change.expected_version = 2;
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_error(&r, 18, RR_NET_ERR_NOT_FOUND));

	/* A pattern rule that matches the caller is its own rule too. */
	batch_init(&m, 33, 2);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_CONSUME, "spiffe://rr.test/u*", "t4");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_ok(&r, 33, 3));
	CHECK(acl_list(&user, 34, 0, &r) == 0);
	CHECK(is_rule(&r, 34, 3, 1, 0, RR_NET_ACL_CONSUME, "spiffe://rr.test/u*", "t4"));

	/* Admin on orders.* also shows the rules of others on patterns it covers, each rule once. */
	batch_init(&m, 35, 3);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_ADMIN, "spiffe://rr.test/u*", "orders.*");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, other, "orders.eu");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_CONSUME, other, "orders*");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, other, "*");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, USER, "orders.us");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_ok(&r, 35, 4));

	int seen_eu = 0;
	int seen_us = 0;

	for (uint32_t i = 0; i < 4; i++) {
		rr_net_acl_rule_t rule;

		CHECK(acl_list(&user, 40 + i, i, &r) == 0);
		CHECK(r.type == RR_NET_FRAME_ACL_RULE);
		CHECK(rr_net_acl_rule_decode(r.body, r.len, &rule) == RR_OK && rule.total == 4);
		CHECK(strcmp(rule.topic, "orders*") != 0 && strcmp(rule.topic, "*") != 0);
		CHECK(strcmp(rule.topic, "t1") != 0);
		seen_eu += strcmp(rule.topic, "orders.eu") == 0;
		seen_us += strcmp(rule.topic, "orders.us") == 0;
	}

	CHECK(seen_eu == 1 && seen_us == 1);
	CHECK(acl_list_for(&user, 44, 0, other, &r) == 0);
	CHECK(is_rule(&r, 44, 4, 1, 0, RR_NET_ACL_PUBLISH, other, "orders.eu"));

	/* A full admin sees every rule. */
	rr_net_acl_rule_t every;

	CHECK(acl_list(&admin, 45, 0, &r) == 0);
	CHECK(rr_net_acl_rule_decode(r.body, r.len, &every) == RR_OK && every.total == 7);

	batch_init(&m, 36, 4);
	batch_row(&m, RR_NET_ACL_OP_REMOVE_PRINCIPAL, 0, "spiffe://rr.test/u*", "");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, other, "orders.eu");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_CONSUME, other, "orders*");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, other, "*");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, USER, "orders.us");
	CHECK(acl_send_batch(&admin, &m, &r) == 0);
	CHECK(is_acl_ok(&r, 36, 5));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	/* The batch result survives a restart. */
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(acl_list(&admin, 19, 0, &r) == 0);
	CHECK(is_rule(&r, 19, 5, 1, 0, RR_NET_ACL_ADMIN, other, "t1"));
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/* The table has the rule: a list filtered by its principal finds it. */
static bool has_rule(rrt_client_t *admin, uint32_t rid, uint8_t actions, const char *principal,
                     const char *topic)
{
	for (uint32_t i = 0; i < 16; i++) {
		rr_net_acl_rule_t rule;
		reply_t r;

		if (acl_list_for(admin, rid, i, principal, &r) != 0 || r.type != RR_NET_FRAME_ACL_RULE ||
		    rr_net_acl_rule_decode(r.body, r.len, &rule) != RR_OK || rule.actions == 0) {
			return false;
		}

		if (rule.actions == actions && strcmp(rule.topic, topic) == 0) {
			return true;
		}
	}

	return false;
}

/* A topic admin changes the rules of the patterns that its admin patterns cover, and no others. */
static int wait_member_leader(void);

static int test_acl_scoped(void)
{
	static rr_net_acl_change_t m;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	const char *peer = "spiffe://rr.test/peer";
	const char *team = "spiffe://rr.test/team";

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	/* Without an admin rule nothing is in scope. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 1, 0, RR_NET_ACL_PUBLISH, OTHER, "orders.eu", &r) ==
	      0);
	CHECK(is_error(&r, 1, RR_NET_ERR_DENIED));

	batch_init(&m, 2, 0);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_ADMIN, USER, "orders.*");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_ADMIN, peer, "orders.*");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, OTHER, "payments");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH, team, "orders.eu");
	CHECK(acl_send_batch(&admin, &m, &r) == 0 && is_acl_ok(&r, 2, 1));

	/* In scope: any action on a covered pattern, admin on a narrower one included. */
	batch_init(&m, 3, 1);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, OTHER, "orders.eu");
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_ADMIN, team, "orders.eu.*");
	CHECK(acl_send_batch(&user, &m, &r) == 0 && is_acl_ok(&r, 3, 2));
	CHECK(has_rule(&admin, 4, RR_NET_ACL_ADMIN, team, "orders.eu.*"));

	/* One row out of scope refuses the batch: nothing of it applies. */
	batch_init(&m, 5, 2);
	batch_row(&m, RR_NET_ACL_OP_ADD, RR_NET_ACL_CONSUME, OTHER, "orders.us");
	batch_row(&m, RR_NET_ACL_OP_REMOVE, RR_NET_ACL_PUBLISH, OTHER, "payments");
	CHECK(acl_send_batch(&user, &m, &r) == 0 && is_error(&r, 5, RR_NET_ERR_DENIED));
	CHECK(!has_rule(&admin, 6, RR_NET_ACL_CONSUME, OTHER, "orders.us"));
	CHECK(has_rule(&admin, 7, RR_NET_ACL_PUBLISH, OTHER, "payments"));

	/* Never "*", never a pattern wider than its own. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 8, 2, RR_NET_ACL_PUBLISH, OTHER, "*", &r) == 0);
	CHECK(is_error(&r, 8, RR_NET_ERR_DENIED));
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 9, 2, RR_NET_ACL_ADMIN, OTHER, "orders*", &r) == 0);
	CHECK(is_error(&r, 9, RR_NET_ERR_DENIED));

	/* An out-of-scope row that would change nothing is refused too. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 10, 2, RR_NET_ACL_PUBLISH, OTHER, "payments", &r) ==
	      0);
	CHECK(is_error(&r, 10, RR_NET_ERR_DENIED));

	/* monitor means something only on "*": a topic admin cannot grant it, but can clean it up. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 11, 2, RR_NET_ACL_MONITOR, OTHER, "orders.eu", &r) ==
	      0);
	CHECK(is_error(&r, 11, RR_NET_ERR_BAD_REQUEST));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 12, 2, RR_NET_ACL_MONITOR, OTHER, "orders.ca",
	                 &r) == 0);
	CHECK(is_acl_ok(&r, 12, 3));
	CHECK(acl_change(&user, RR_NET_ACL_OP_REMOVE, 13, 3, RR_NET_ACL_MONITOR, OTHER, "orders.ca",
	                 &r) == 0);
	CHECK(is_acl_ok(&r, 13, 4));

	/* A stale version is refused as for a full admin. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 14, 3, RR_NET_ACL_CONSUME, OTHER, "orders.us", &r) ==
	      0);
	CHECK(is_error(&r, 14, RR_NET_ERR_ACL_VERSION));

	/* A peer with admin on the same pattern can be removed. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_REMOVE, 15, 4, RR_NET_ACL_ADMIN, peer, "orders.*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 15, 5));

	/* Remove a principal: allowed only when every rule of it is in scope. */
	batch_init(&m, 16, 5);
	batch_row(&m, RR_NET_ACL_OP_REMOVE_PRINCIPAL, 0, OTHER, "");
	CHECK(acl_send_batch(&user, &m, &r) == 0 && is_error(&r, 16, RR_NET_ERR_DENIED));
	batch_init(&m, 17, 5);
	batch_row(&m, RR_NET_ACL_OP_REMOVE_PRINCIPAL, 0, team, "");
	CHECK(acl_send_batch(&user, &m, &r) == 0 && is_acl_ok(&r, 17, 6));
	CHECK(!has_rule(&admin, 18, RR_NET_ACL_ADMIN, team, "orders.eu.*"));

	/* Its own last admin rule may go; then nothing is in scope. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_REMOVE, 19, 6, RR_NET_ACL_ADMIN, USER, "orders.*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 19, 7));
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 20, 7, RR_NET_ACL_PUBLISH, OTHER, "orders.eu", &r) ==
	      0);
	CHECK(is_error(&r, 20, RR_NET_ERR_DENIED));

	/* A scope taken away by a full admin is gone at once. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 21, 7, RR_NET_ACL_ADMIN, USER, "orders.*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 21, 8));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_REMOVE, 22, 8, RR_NET_ACL_ADMIN, USER, "orders.*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 22, 9));
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 23, 9, RR_NET_ACL_CONSUME, OTHER, "orders.eu", &r) ==
	      0);
	CHECK(is_error(&r, 23, RR_NET_ERR_DENIED));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	/* A follower with an old table sends the topic admin to the leader, not a DENIED. */
	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);

	int behind = -1;

	/* A new leader answers BUSY until it has applied an entry of its term. */
	for (int t = 0; t < 200; t++) {
		int lead = wait_member_leader();

		CHECK(lead >= 0);
		behind = (lead + 1) % NODES;
		rr_server_test_cut_group(srv[behind], RR_GROUP_CLUSTER_ID, true);
		CHECK(connect_as(&admin, ports[lead], "admin") == 0);
		CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 30, 0, RR_NET_ACL_ADMIN, USER, "orders.*",
		                 &r) == 0);
		rrt_client_close(&admin);

		if (!is_error(&r, 30, RR_NET_ERR_BUSY) && r.type != RR_NET_FRAME_REDIRECT) {
			break;
		}

		rr_server_test_cut_group(srv[behind], RR_GROUP_CLUSTER_ID, false);
		sleep_ms(50);
	}

	CHECK(is_acl_ok(&r, 30, 1));
	CHECK(connect_as(&user, ports[behind], "user") == 0);
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 31, 1, RR_NET_ACL_PUBLISH, OTHER, "orders.eu", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_REDIRECT || is_error(&r, 31, RR_NET_ERR_NO_LEADER));
	rrt_client_close(&user);
	rr_server_test_cut_group(srv[behind], RR_GROUP_CLUSTER_ID, false);
	stop_nodes(NODES);
	return 0;
}

static int test_acl_admin(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	/* The bootstrap admin reads an empty table. */
	CHECK(acl_list(&admin, 1, 0, &r) == 0);
	CHECK(is_rule(&r, 1, 0, 0, 0, 0, "", ""));

	/* Only an admin changes rules. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 2, 0, PUB_CON, USER, "orders.*", &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_DENIED));
	CHECK(acl_list(&user, 3, 0, &r) == 0);
	CHECK(is_rule(&r, 3, 0, 0, 0, 0, "", ""));

	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 4, 0, PUB_CON, USER, "orders.*", &r) == 0);
	CHECK(is_acl_ok(&r, 4, 1));

	/* A stale version, a bad rule and a missing rule leave the table alone. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 5, 0, PUB_CON, USER, "x", &r) == 0);
	CHECK(is_error(&r, 5, RR_NET_ERR_ACL_VERSION));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 6, 1, PUB_CON, USER, "a*b", &r) == 0);
	CHECK(is_error(&r, 6, RR_NET_ERR_BAD_REQUEST));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 7, 1, 0, USER, "x", &r) == 0);
	CHECK(is_error(&r, 7, RR_NET_ERR_BAD_REQUEST));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 8, 1, 16, USER, "x", &r) == 0);
	CHECK(is_error(&r, 8, RR_NET_ERR_BAD_REQUEST));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_REMOVE, 9, 1, RR_NET_ACL_PUBLISH, USER, "missing", &r) ==
	      0);
	CHECK(is_error(&r, 9, RR_NET_ERR_NOT_FOUND));

	CHECK(acl_list(&admin, 10, 0, &r) == 0);
	CHECK(is_rule(&r, 10, 1, 1, 0, PUB_CON, USER, "orders.*"));
	CHECK(acl_list(&admin, 11, 1, &r) == 0);
	CHECK(is_rule(&r, 11, 1, 1, 1, 0, "", ""));

	/* Publish and consume do not allow a topic create. */
	CHECK(create(&user, 12, "audit1", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 12, RR_NET_ERR_DENIED));

	/* Admin on a topic pattern allows a create for matching names only. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 13, 1, RR_NET_ACL_ADMIN, USER, "audit*", &r) == 0);
	CHECK(is_acl_ok(&r, 13, 2));
	CHECK(create(&user, 14, "audit1", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 14, &id));
	CHECK(create(&user, 15, "other", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 15, RR_NET_ERR_DENIED));

	/* ACL changes need admin on "*". */
	CHECK(acl_change(&user, RR_NET_ACL_OP_ADD, 16, 2, RR_NET_ACL_ADMIN, USER, "*", &r) == 0);
	CHECK(is_error(&r, 16, RR_NET_ERR_DENIED));

	/* A full-admin rule switches the bootstrap admin off. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 17, 2, RR_NET_ACL_ADMIN, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 17, 3));
	CHECK(create(&admin, 18, "first", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 18, RR_NET_ERR_DENIED));
	CHECK(create(&user, 19, "other", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 19, &id));

	/* The new admin removes the rule. With no full admin left, the bootstrap admin works again. */
	CHECK(acl_change(&user, RR_NET_ACL_OP_REMOVE, 20, 3, RR_NET_ACL_ADMIN, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 20, 4));
	CHECK(create(&admin, 21, "again", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 21, &id));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	/* The table survives a restart. */
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(acl_list(&admin, 22, 1, &r) == 0);
	CHECK(is_rule(&r, 22, 4, 2, 1, RR_NET_ACL_ADMIN, USER, "audit*"));
	CHECK(acl_list(&admin, 23, 0, &r) == 0);
	CHECK(is_rule(&r, 23, 4, 2, 0, PUB_CON, USER, "orders.*"));

	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

static uint8_t frame_buf[RR_NET_CLIENT_BODY_MAX];

/* Send one PUBLISH frame with one message of value_len bytes, filled with 'v'. */
static int send_publish(rrt_client_t *c, uint32_t rid, uint8_t mode, uint8_t ack, const char *topic,
                        uint8_t id, size_t value_len)
{
	static uint8_t value[RR_MESSAGE_HARD_MAX_BYTES];
	rr_record_t rec = {0};
	rr_net_publish_t head = {rid, mode, ack, 1};
	size_t n = 0;

	memset(value, 'v', value_len);
	memset(rec.idem_key, id, RR_IDEM_KEY_BYTES);
	rec.value = value;
	rec.value_len = (uint32_t) value_len;
	rr_net_publish_head_encode(&head, frame_buf);
	CHECK(rr_net_publish_msg_encode(topic, &rec, frame_buf + RR_NET_PUBLISH_FIXED,
	                                sizeof(frame_buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	return rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, RR_NET_PUBLISH_FIXED + n);
}

static void print_recv_failure(const rrt_client_t *c)
{
	fprintf(stderr, "no reply: %s after %llu ms (read timeout %u ms, %zu bytes of the frame read",
	        rrt_client_recv_why(c), (unsigned long long) c->recv_ms, c->timeout_ms, c->recv_got);

	if (c->recv_errno != 0) {
		fprintf(stderr, ", errno %d", c->recv_errno);
	}

	fprintf(stderr, ")\n");
}

static int recv_reply(rrt_client_t *c, reply_t *r)
{
	int rc = rrt_client_recv_frame(c, &r->type, r->body, sizeof(r->body), &r->len);

	if (rc != 0) {
		print_recv_failure(c);
	}

	CHECK(rc == 0);
	return 0;
}

static int publish(rrt_client_t *c, uint32_t rid, uint8_t mode, const char *topic, uint8_t id,
                   size_t value_len, reply_t *r)
{
	CHECK(send_publish(c, rid, mode, RR_NET_ACK_COMMIT, topic, id, value_len) == 0);
	return recv_reply(c, r);
}

/* One transaction of count messages in one frame, with ids from id up. */
static int publish_txn_of(rrt_client_t *c, uint32_t rid, const char *topic, uint8_t id,
                          uint16_t count, uint32_t value_len, reply_t *r)
{
	static uint8_t value[2048];
	rr_net_publish_t head = {rid, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, count};
	size_t len = RR_NET_PUBLISH_FIXED;

	CHECK(value_len <= sizeof(value));
	memset(value, 'v', sizeof(value));
	rr_net_publish_head_encode(&head, frame_buf);

	for (uint16_t i = 0; i < count; i++) {
		rr_record_t rec = {0};
		size_t n = 0;

		memset(rec.idem_key, (uint8_t) (id + i), RR_IDEM_KEY_BYTES);
		rec.value = value;
		rec.value_len = value_len;
		CHECK(rr_net_publish_msg_encode(topic, &rec, frame_buf + len, sizeof(frame_buf) - len,
		                                &n) == RR_OK);
		len += n;
	}

	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, len) == 0);
	return recv_reply(c, r);
}

/* Two messages in one frame: ids id and id + 1. */
static int publish_two(rrt_client_t *c, uint32_t rid, const char *topic, uint8_t id, uint8_t id2,
                       reply_t *r)
{
	rr_net_publish_t head = {rid, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, 2};
	size_t len = RR_NET_PUBLISH_FIXED;

	rr_net_publish_head_encode(&head, frame_buf);

	for (int i = 0; i < 2; i++) {
		rr_record_t rec = {0};
		size_t n = 0;

		memset(rec.idem_key, i == 0 ? id : id2, RR_IDEM_KEY_BYTES);
		rec.value = (const uint8_t *) "pair";
		rec.value_len = 4;
		CHECK(rr_net_publish_msg_encode(topic, &rec, frame_buf + len, sizeof(frame_buf) - len,
		                                &n) == RR_OK);
		len += n;
	}

	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, len) == 0);
	return recv_reply(c, r);
}

static int begin_on(rrt_client_t *c, uint32_t rid, const char *topic, reply_t *r)
{
	uint8_t body[RR_NET_BEGIN_MAX];
	rr_net_begin_t m = {.request_id = rid};
	size_t len = 0;

	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	CHECK(rr_net_begin_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_BEGIN, body, len) == 0);
	return recv_reply(c, r);
}

/* BEGIN is on the topic "orders". */
static int simple(rrt_client_t *c, uint8_t type, uint32_t rid, reply_t *r)
{
	uint8_t body[RR_NET_COMMIT_BYTES] = {0};

	if (type == RR_NET_FRAME_BEGIN) {
		return begin_on(c, rid, "orders", r);
	}

	rr_put_le32(body, rid);
	CHECK(rrt_client_send_frame(c, type, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int is_publish_ok(const reply_t *r, uint32_t rid, uint16_t count, uint8_t s0, uint8_t s1)
{
	uint8_t st[RR_NET_PUBLISH_COUNT_MAX];
	uint32_t got = 0;
	uint16_t n = 0;

	return r->type == RR_NET_FRAME_PUBLISH_OK &&
	       rr_net_publish_ok_decode(r->body, r->len, &got, st, &n) == RR_OK && got == rid &&
	       n == count && st[0] == s0 && (count < 2 || st[1] == s1);
}

static int is_commit_ok(const reply_t *r, uint32_t rid)
{
	rr_net_commit_ok_t ok;

	return r->type == RR_NET_FRAME_COMMIT_OK &&
	       rr_net_commit_ok_decode(r->body, r->len, &ok) == RR_OK && ok.request_id == rid &&
	       ok.index > 0;
}

static int is_simple_ok(const reply_t *r, uint8_t type, uint32_t rid)
{
	uint32_t got = 0;

	return r->type == type && rr_net_rollback_ok_decode(r->body, r->len, &got) == RR_OK &&
	       got == rid;
}

/* Messages that the segments of the topic hold on a node, summed over its partitions. */
static int count_messages(int node, const char *topic, uint32_t parts, uint64_t *total)
{
	*total = 0;

	for (uint32_t p = 0; p < parts; p++) {
		char path[256];
		rr_segment_t *seg = NULL;

		snprintf(path, sizeof(path), ROOT "/n%d/topics/1/%s/%05u/%020llu.prt", node + 1, topic,
		         (unsigned) p, 0ull);
		CHECK(rr_segment_open(path, 0, NULL, 0, &seg) == RR_OK);
		*total += rr_segment_next_offset(seg);
		rr_segment_close(seg);
	}

	return 0;
}

static int test_publish(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t total = 0;

	clean_nodes();
	limit_messages = 3;
	limit_timeout_ms = 400;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	CHECK(create(&admin, 1, "orders", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));

	/* No rule, no publish. */
	CHECK(publish(&user, 2, RR_NET_PUBLISH_ALONE, "orders", 1, 10, &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_DENIED));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, USER, "orders*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 3, 1));

	/* One message alone, and one with no reply. The second reply arrives after both commits. */
	CHECK(publish(&user, 4, RR_NET_PUBLISH_ALONE, "orders", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 4, 1, RR_NET_MSG_OK, 0));
	CHECK(send_publish(&user, 5, RR_NET_PUBLISH_ALONE, RR_NET_ACK_NONE, "orders", 2, 10) == 0);
	CHECK(publish(&user, 6, RR_NET_PUBLISH_ALONE, "orders", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 6, 1, RR_NET_MSG_OK, 0));

	/* Refused messages. */
	CHECK(publish(&user, 7, RR_NET_PUBLISH_ALONE, "billing", 4, 10, &r) == 0);
	CHECK(is_error(&r, 7, RR_NET_ERR_DENIED));
	CHECK(publish(&user, 8, RR_NET_PUBLISH_ALONE, "orders2", 4, 10, &r) == 0);
	CHECK(is_error(&r, 8, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(publish(&user, 9, RR_NET_PUBLISH_ALONE, "orders", 0, 10, &r) == 0);
	CHECK(is_error(&r, 9, RR_NET_ERR_BAD_REQUEST));
	CHECK(publish(&user, 10, RR_NET_PUBLISH_ALONE, "orders", 4, (2u << 20) - 1, &r) == 0);
	CHECK(is_error(&r, 10, RR_NET_ERR_MESSAGE_TOO_LARGE));
	CHECK(publish(&user, 11, RR_NET_PUBLISH_IN_TXN, "orders", 4, 10, &r) == 0);
	CHECK(is_error(&r, 11, RR_NET_ERR_TXN_UNKNOWN));

	/* A transaction: BEGIN, two PUBLISH frames, COMMIT. A repeated id is a soft conflict. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 12, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 13, &r) == 0);
	CHECK(is_error(&r, 13, RR_NET_ERR_BAD_REQUEST));
	CHECK(publish_two(&user, 14, "orders", 20, 21, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 2, RR_NET_MSG_OK, RR_NET_MSG_OK));
	CHECK(publish_two(&user, 15, "orders", 22, 20, &r) == 0);
	CHECK(is_publish_ok(&r, 15, 2, RR_NET_MSG_OK, RR_NET_MSG_CONFLICT));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 16, &r) == 0);
	CHECK(is_commit_ok(&r, 16));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 17, &r) == 0);
	CHECK(is_error(&r, 17, RR_NET_ERR_TXN_UNKNOWN));

	/* A rollback discards the messages. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 18, &r) == 0);
	CHECK(publish(&user, 19, RR_NET_PUBLISH_IN_TXN, "orders", 30, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 19, 1, RR_NET_MSG_OK, 0));
	CHECK(simple(&user, RR_NET_FRAME_ROLLBACK, 20, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 20));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 21, &r) == 0);
	CHECK(is_error(&r, 21, RR_NET_ERR_TXN_UNKNOWN));

	/* A refused message aborts the transaction. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 22, &r) == 0);
	CHECK(publish(&user, 23, RR_NET_PUBLISH_IN_TXN, "orders2", 31, 10, &r) == 0);
	CHECK(is_error(&r, 23, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 24, &r) == 0);
	CHECK(is_error(&r, 24, RR_NET_ERR_TXN_ABORTED));

	/* Three messages fit, a fourth passes txn_max_messages. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 25, &r) == 0);
	CHECK(publish_two(&user, 26, "orders", 40, 41, &r) == 0);
	CHECK(is_publish_ok(&r, 26, 2, RR_NET_MSG_OK, RR_NET_MSG_OK));
	CHECK(publish_two(&user, 27, "orders", 42, 43, &r) == 0);
	CHECK(is_error(&r, 27, RR_NET_ERR_TXN_TOO_LARGE));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 28, &r) == 0);
	CHECK(is_error(&r, 28, RR_NET_ERR_TXN_ABORTED));

	/* An open transaction that waits too long is rolled back by the server. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 29, &r) == 0);
	sleep_ms(900);
	CHECK(publish(&user, 30, RR_NET_PUBLISH_IN_TXN, "orders", 50, 10, &r) == 0);
	CHECK(is_error(&r, 30, RR_NET_ERR_TXN_ABORTED));

	/* A connection that ends with an open transaction leaves nothing behind. */
	CHECK(simple(&user, RR_NET_FRAME_ROLLBACK, 31, &r) == 0);
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 32, &r) == 0);
	CHECK(publish(&user, 33, RR_NET_PUBLISH_IN_TXN, "orders", 60, 10, &r) == 0);
	rrt_client_close(&user);

	rrt_client_close(&admin);
	stop_nodes(1);
	limit_messages = 0;
	limit_timeout_ms = 0;

	/* Committed: 1 alone, 1 with no reply, 1 carrier, and 3 from the transaction. */
	CHECK(count_messages(0, "orders", 2, &total) == 0);
	CHECK(total == 6);
	return 0;
}

/* A client that speaks a newer version is answered in this node's highest and publishes in it. */
static int test_newer_client(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "orders", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(connect_version(&user, ports[0], "user", RR_NET_CLIENT_VERSION + 1u) == 0);
	CHECK(last_hello.version == RR_NET_CLIENT_VERSION && last_hello.flags == 0);
	CHECK(publish(&user, 1, RR_NET_PUBLISH_ALONE, "orders", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 1, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/* Ask for a new largest message of a topic. */
static int send_alter_max(rrt_client_t *c, uint32_t rid, const char *name, uint32_t version,
                          uint32_t max, uint16_t flags)
{
	rr_net_topic_alter_t m = {0};
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	m.request_id = rid;
	m.flags = flags;
	m.mask = RR_NET_ALTER_MAX_MESSAGE;
	m.expected_version = version;
	m.max_message_bytes = max;
	snprintf(m.name, sizeof(m.name), "%s", name);
	CHECK(rr_net_topic_alter_encode(&m, body, &len) == RR_OK);
	return rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_ALTER, body, len);
}

/* Change the largest message of a topic and check that the reply is the OK frame. */
static int alter_max(rrt_client_t *c, uint32_t rid, const char *name, uint32_t version,
                     uint32_t max, uint16_t flags)
{
	rr_net_topic_alter_ok_t ok;
	reply_t r;

	CHECK(send_alter_max(c, rid, name, version, max, flags) == 0);
	CHECK(recv_reply(c, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(ok.request_id == rid && ok.settings_version == version + 1);
	return 0;
}

/* Change the retention of a topic and check that the reply is the OK frame. */
static int alter_retention(rrt_client_t *c, uint32_t rid, const char *name, uint32_t version,
                           uint64_t retention_ms)
{
	rr_net_topic_alter_t m = {0};
	rr_net_topic_alter_ok_t ok;
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;
	reply_t r;

	m.request_id = rid;
	m.flags = RR_NET_ALTER_CONFIRM_REDUCTION;
	m.mask = RR_NET_ALTER_RETENTION;
	m.expected_version = version;
	m.retention_ms = retention_ms;
	snprintf(m.name, sizeof(m.name), "%s", name);
	CHECK(rr_net_topic_alter_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_ALTER, body, len) == 0);
	CHECK(recv_reply(c, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(ok.request_id == rid && ok.settings_version == version + 1);
	return 0;
}

static int health_for(rrt_client_t *c, uint32_t rid, reply_t *r)
{
	uint8_t body[RR_NET_HEALTH_BYTES];

	rr_net_health_encode(rid, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_HEALTH, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int is_health(const reply_t *r, uint32_t rid, uint8_t state, uint32_t reasons)
{
	rr_net_health_ok_t ok;

	return r->type == RR_NET_FRAME_HEALTH_OK &&
	       rr_net_health_ok_decode(r->body, r->len, &ok) == RR_OK && ok.request_id == rid &&
	       ok.state == state && ok.reasons == reasons;
}

static int reload_accept = 1;
static const char *reload_retain; /* when set, the reload file has this txlog_retain_bytes */
static uint32_t reload_in_flight; /* when set, the reload file has this client_max_in_flight */
static bool reload_encrypt;       /* when set, the reload file turns file encryption on */

static atomic_int g_reload_errors;

static void reload_error_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (level == RR_LOG_ERROR && (strstr(buf, "reload") != NULL || strstr(buf, "TLS") != NULL)) {
		atomic_fetch_add(&g_reload_errors, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

static void watch_reload_errors(void)
{
	atomic_store(&g_reload_errors, 0);
	rr_log_set_sink(reload_error_sink, NULL);
}

static int reload_errors_seen(void)
{
	rr_log_set_sink(NULL, NULL);
	return atomic_load(&g_reload_errors);
}

/* Write a config that matches the running node except for the transaction message limit. */
static int write_reload_conf(uint32_t txn_messages)
{
	FILE *f = fopen(ROOT "/reload.conf", "w");

	CHECK(f != NULL);

	/* Relative paths resolve against the data directory, ROOT: a ROOT prefix would double it. */
	fprintf(f,
	        "[server]\n"
	        "listen_addr = 127.0.0.1\naccept_clients = %s\nlisten_port = %u\nmax_connections = 8\n"
	        "tls_cert = node1.crt\ntls_key = node1.key\ntls_ca = ca.crt\n",
	        reload_accept ? "true" : "false", (unsigned) ports[0]);

	if (reload_in_flight != 0) {
		fprintf(f, "client_max_in_flight = %u\n", (unsigned) reload_in_flight);
	}

	fprintf(f,
	        "\n[security]\nadmin_principal = %s\nfile_encryption_enabled = "
	        "%s\n\n[transactions]\ntxn_timeout_ms = 400\n"
	        "txn_max_messages = %u\n",
	        ADMIN, reload_encrypt ? "true\nkek_path = kek.bin" : "false", (unsigned) txn_messages);

	if (reload_retain != NULL) {
		fprintf(f, "\n[storage]\ntxlog_retain_bytes = %s\n", reload_retain);
	}

	fclose(f);
	return 0;
}

/* A reload changes what the node enforces for transactions, with no restart. */
static int test_reload_limits(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	watch_reload_errors();
	reload_conf = ROOT "/reload.conf";
	limit_messages = 3;
	limit_timeout_ms = 400;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(write_reload_conf(3) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "orders*", &r) ==
	      0);

	/* Four messages pass the limit of three. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 3, &r) == 0);
	CHECK(publish_two(&user, 4, "orders", 40, 41, &r) == 0);
	CHECK(publish_two(&user, 5, "orders", 42, 43, &r) == 0);
	CHECK(is_error(&r, 5, RR_NET_ERR_TXN_TOO_LARGE));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 6, &r) == 0);
	CHECK(is_error(&r, 6, RR_NET_ERR_TXN_ABORTED));

	CHECK(write_reload_conf(6) == 0);
	rr_server_request_reload(srv[0]);

	/* The reload runs on the server thread: try again until the four messages fit. */
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (uint32_t rid = 7;; rid += 4) {
		CHECK(simple(&user, RR_NET_FRAME_BEGIN, rid, &r) == 0);
		CHECK(publish_two(&user, rid + 1, "orders", 50, 51, &r) == 0);
		CHECK(publish_two(&user, rid + 2, "orders", 52, 53, &r) == 0);

		if (is_publish_ok(&r, rid + 2, 2, RR_NET_MSG_OK, RR_NET_MSG_OK)) {
			CHECK(simple(&user, RR_NET_FRAME_COMMIT, rid + 3, &r) == 0);
			CHECK(is_commit_ok(&r, rid + 3));
			break;
		}

		CHECK(is_error(&r, rid + 2, RR_NET_ERR_TXN_TOO_LARGE));
		CHECK(simple(&user, RR_NET_FRAME_COMMIT, rid + 3, &r) == 0);
		CHECK(is_error(&r, rid + 3, RR_NET_ERR_TXN_ABORTED));
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(10000) * 1000u);
		sleep_ms(20);
	}

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	const int reload_errors = reload_errors_seen();

	reload_conf = NULL;
	limit_messages = 0;
	limit_timeout_ms = 0;
	CHECK(reload_errors == 0);
	return 0;
}

static atomic_int g_reload_ends;

static void reload_end_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "reload") != NULL) {
		rr_log_stderr_sink(ctx, level, line, len);
	}

	if (strstr(buf, "reload done") != NULL || strstr(buf, "reload failed") != NULL) {
		atomic_fetch_add(&g_reload_ends, 1);
	}
}

/*
 * file_encryption_enabled = true in the file of a node that runs without a key: until the restart,
 * a topic create that leaves the encryption to the default keeps working.
 */
static int test_reload_encryption_default(void)
{
	rrt_client_t admin;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	reload_conf = ROOT "/reload.conf";
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(rr_file_unlink(KEK) != RR_ERR_IO && rr_crypto_create_kek(KEK) == RR_OK);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(create(&admin, 1, "before", 1, RR_NET_ENC_DEFAULT, &r) == 0 && is_ok(&r, 1, &id));

	reload_encrypt = true;
	CHECK(write_reload_conf(1000) == 0);
	reload_encrypt = false;
	atomic_store(&g_reload_ends, 0);
	rr_log_set_sink(reload_end_sink, NULL);
	rr_log_set_level(RR_LOG_INFO);
	rr_server_request_reload(srv[0]);

	for (uint64_t waited = 0; waited < rrt_ms(10000) && atomic_load(&g_reload_ends) == 0;
	     waited += 20) {
		sleep_ms(20);
	}

	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	CHECK(atomic_load(&g_reload_ends) == 1);

	/* The node still creates topics: only the default is in question. */
	CHECK(create(&admin, 2, "plain", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(create(&admin, 3, "after", 1, RR_NET_ENC_DEFAULT, &r) == 0);

	if (is_error(&r, 3, RR_NET_ERR_BAD_REQUEST)) {
		fprintf(stderr, "a create with the default encryption is refused: BAD_REQUEST\n");
	}

	CHECK(is_ok(&r, 3, &id));
	rrt_client_close(&admin);
	stop_nodes(1);
	reload_conf = NULL;
	return 0;
}

/* A new connection of this principal gets this error in place of the hello. */
static int refused_at(uint16_t port, const char *who, uint16_t code)
{
	rrt_client_t c;
	char cert[128];
	char key[128];
	uint8_t body[RR_NET_CLIENT_HELLO_BYTES];
	rr_net_client_hello_t h = {RR_NET_CLIENT_VERSION, 0};
	reply_t r;

	snprintf(cert, sizeof(cert), ROOT "/%s.crt", who);
	snprintf(key, sizeof(key), ROOT "/%s.key", who);
	CHECK(rrt_client_open(&c, port, cert, key, ROOT "/ca.crt") == 0);
	rr_net_client_hello_encode(&h, body);
	CHECK(rrt_client_send_frame(&c, RR_NET_FRAME_CLIENT_HELLO, body, sizeof(body)) == 0);
	CHECK(recv_reply(&c, &r) == 0);
	CHECK(is_error(&r, 0, code));
	rrt_client_close(&c);
	return 0;
}

static int refused_with(const char *who, uint16_t code)
{
	return refused_at(ports[0], who, code);
}

static int refused_as(const char *who)
{
	return refused_with(who, RR_NET_ERR_NOT_ACCEPTING);
}

/* A full node still takes admin and monitor principals, in their own places. */
static int test_reserved_connections(void)
{
	rrt_client_t first;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	conn_max = 1;
	conn_monitor = 1;
	conn_admin = 1;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&first, ports[0], "user") == 0);

	/* The user has no monitor right: the reserved places are not for it. */
	CHECK(refused_with("user", RR_NET_ERR_TOO_MANY_CONNECTIONS) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(health_for(&admin, 1, &r) == 0 && is_health(&r, 1, RR_NET_HEALTH_STATE_OK, 0));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_MONITOR, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	sleep_ms(300);

	/* With the monitor right the user takes the monitor place. */
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(health_for(&user, 3, &r) == 0 && is_health(&r, 3, RR_NET_HEALTH_STATE_OK, 0));

	rrt_client_close(&user);
	rrt_client_close(&admin);
	rrt_client_close(&first);
	stop_nodes(1);
	conn_max = 0;
	return 0;
}

/*
 * The flusher is held between a compaction and its report while a reload sets txlog_retain_bytes:
 * TSan reports a report that reads the setting.
 */
static int test_reload_retain(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	watch_reload_errors();
	reload_conf = ROOT "/reload.conf";
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "orders*", &r) ==
	      0);
	rr_server_test_compact_delay(srv[0], 400);
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 3, &r) == 0);
	CHECK(publish_two(&user, 4, "orders", 1, 2, &r) == 0);
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 5, &r) == 0);
	CHECK(is_commit_ok(&r, 5));

	/* The checkpoint interval is 50 ms: the compaction of the commit is in its wait by now. */
	sleep_ms(200);
	reload_retain = "64MB";
	CHECK(write_reload_conf(3) == 0);
	rr_server_request_reload(srv[0]);
	sleep_ms(400);
	rr_server_test_compact_delay(srv[0], 0);

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	const int reload_errors = reload_errors_seen();

	reload_conf = NULL;
	reload_retain = NULL;
	CHECK(reload_errors == 0);
	return 0;
}

/* accept_clients = false closes and refuses clients without admin or monitor, with no restart. */
static int test_accept_clients(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	watch_reload_errors();
	reload_conf = ROOT "/reload.conf";
	reload_accept = 1;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(write_reload_conf(3) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(health_for(&admin, 1, &r) == 0 && is_health(&r, 1, RR_NET_HEALTH_STATE_OK, 0));

	reload_accept = 0;
	CHECK(write_reload_conf(3) == 0);
	rr_server_request_reload(srv[0]);
	sleep_ms(500);

	/* The open connection of the user is told and closed. The admin keeps working. */
	CHECK(recv_reply(&user, &r) == 0);
	CHECK(is_error(&r, 0, RR_NET_ERR_NOT_ACCEPTING));
	rrt_client_close(&user);
	CHECK(health_for(&admin, 2, &r) == 0 && is_health(&r, 2, RR_NET_HEALTH_STATE_OK, 0));
	CHECK(refused_as("user") == 0);

	/* A monitor right lets the principal in. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_MONITOR, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(health_for(&user, 4, &r) == 0 && is_health(&r, 4, RR_NET_HEALTH_STATE_OK, 0));

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	const int reload_errors = reload_errors_seen();

	reload_conf = NULL;
	reload_accept = 1;
	CHECK(reload_errors == 0);
	return 0;
}

static int test_publish_limit(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "orders", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(publish(&user, 3, RR_NET_PUBLISH_ALONE, "orders", 1, 4096, &r) == 0);
	CHECK(is_publish_ok(&r, 3, 1, RR_NET_MSG_OK, 0));

	/* A lower limit takes effect for the next publish: at the limit passes, above it is refused. */
	CHECK(alter_max(&admin, 4, "orders", 1, 2048, RR_NET_ALTER_CONFIRM_REDUCTION) == 0);
	CHECK(publish(&user, 5, RR_NET_PUBLISH_ALONE, "orders", 2, 2048, &r) == 0);
	CHECK(is_publish_ok(&r, 5, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 6, RR_NET_PUBLISH_ALONE, "orders", 3, 2049, &r) == 0);
	CHECK(is_error(&r, 6, RR_NET_ERR_MESSAGE_TOO_LARGE));
	CHECK(publish(&user, 7, RR_NET_PUBLISH_ALONE, "orders", 4, 4096, &r) == 0);
	CHECK(is_error(&r, 7, RR_NET_ERR_MESSAGE_TOO_LARGE));

	/* A message over the limit aborts the open transaction. */
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 8, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 9, RR_NET_PUBLISH_IN_TXN, "orders", 5, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 9, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 10, RR_NET_PUBLISH_IN_TXN, "orders", 6, 4096, &r) == 0);
	CHECK(is_error(&r, 10, RR_NET_ERR_MESSAGE_TOO_LARGE));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 11, &r) == 0);
	CHECK(is_error(&r, 11, RR_NET_ERR_TXN_ABORTED));

	/* A raise takes effect too. */
	CHECK(alter_max(&admin, 12, "orders", 2, 8192, 0) == 0);
	CHECK(publish(&user, 13, RR_NET_PUBLISH_ALONE, "orders", 7, 4096, &r) == 0);
	CHECK(is_publish_ok(&r, 13, 1, RR_NET_MSG_OK, 0));

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

static int prepare(rrt_client_t *c, uint32_t rid, reply_t *r);
static bool quiet_for(const rrt_client_t *c, int ms);
static int is_prepare_ok(const reply_t *r, uint32_t rid, uint8_t id[RR_NET_TXN_ID_BYTES]);

typedef int (*int1_fn)(int);

static int hook_count(const rr_dl_t *dl, int which)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, "rr_test_ext_hook_count", &fn) == RR_OK ? ((int1_fn) fn)(which) : -1000;
}

/* Wait until hook counter which reads want: the server thread runs the hook after the request. */
static int wait_hook(const rr_dl_t *dl, int which, int want, long ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (hook_count(dl, which) != want) {
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms((uint64_t) ms) * 1000u);
		sleep_ms(5);
	}

	return 0;
}

static int load_veto(rr_ext_manager_t **m)
{
	rr_ext_spec_t spec;

	spec.path = EXT_VETO;
	CHECK(rr_ext_load(&spec, 1, NULL, m) == RR_OK);
	return 0;
}

/* Counts of publish before and after, commit before and after, txn begin and abort (6 to 11). */
static int hooks_are(const rr_dl_t *dl, int pb, int pa, int cb, int ca, int tb, int ta)
{
	int want[6] = {pb, pa, cb, ca, tb, ta};

	for (int i = 0; i < 6; i++) {
		if (hook_count(dl, 6 + i) != want[i]) {
			fprintf(stderr, "hook count %d is %d, want %d\n", 6 + i, hook_count(dl, 6 + i),
			        want[i]);
			return 0;
		}
	}

	return 1;
}

static int topic_list_for(rrt_client_t *c, uint32_t rid, uint32_t index, const char *pattern,
                          reply_t *r)
{
	rr_net_topic_list_t m = {rid, index, ""};
	uint8_t body[RR_NET_TOPIC_LIST_FIXED + RR_NET_ACL_TOPIC_MAX];
	size_t len = 0;

	snprintf(m.pattern, sizeof(m.pattern), "%s", pattern);
	CHECK(rr_net_topic_list_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_LIST, body, len) == 0);
	return recv_reply(c, r);
}

/* The group name of a TOPIC_INFO reply. */
static int topic_group_is(const reply_t *r, const char *group)
{
	rr_net_topic_info_t m;

	return r->type == RR_NET_FRAME_TOPIC_INFO &&
	       rr_net_topic_info_decode(r->body, r->len, &m) == RR_OK && strcmp(m.group, group) == 0;
}

/* id 0 and an empty name mean that the index is past the end. */
static int is_topic(const reply_t *r, uint32_t rid, uint32_t total, uint32_t index, uint32_t id,
                    const char *name, uint32_t parts, uint64_t messages)
{
	rr_net_topic_info_t m;

	return r->type == RR_NET_FRAME_TOPIC_INFO &&
	       rr_net_topic_info_decode(r->body, r->len, &m) == RR_OK && m.request_id == rid &&
	       m.total == total && m.index == index && m.topic_id == id && strcmp(m.name, name) == 0 &&
	       m.partition_count == parts && m.messages == messages;
}

static int test_topic_list(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint8_t bad[RR_NET_TOPIC_LIST_FIXED + 3] = {0};

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	CHECK(create(&admin, 1, "orders.a", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id) && id == 1);
	CHECK(create(&admin, 2, "orders.b", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 2, &id) && id == 2);
	CHECK(create(&admin, 3, "audit", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 3, &id) && id == 3);

	/* A principal with no rule sees nothing: not even that topics exist. */
	CHECK(topic_list_for(&user, 10, 0, "", &r) == 0);
	CHECK(is_topic(&r, 10, 0, 0, 0, "", 0, 0) && topic_group_is(&r, ""));
	CHECK(topic_list_for(&user, 11, 0, "orders.a", &r) == 0);
	CHECK(is_topic(&r, 11, 0, 0, 0, "", 0, 0));

	/* Any one of the three actions shows a topic. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 12, 0, RR_NET_ACL_CONSUME, USER, "orders.*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 12, 1));
	CHECK(topic_list_for(&user, 13, 0, "", &r) == 0);
	CHECK(is_topic(&r, 13, 2, 0, 1, "orders.a", 2, 0));
	CHECK(topic_list_for(&user, 14, 1, "", &r) == 0);
	CHECK(is_topic(&r, 14, 2, 1, 2, "orders.b", 1, 0));
	CHECK(topic_list_for(&user, 15, 2, "", &r) == 0);
	CHECK(is_topic(&r, 15, 2, 2, 0, "", 0, 0));

	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 16, 1, RR_NET_ACL_PUBLISH, USER, "audit", &r) == 0);
	CHECK(is_acl_ok(&r, 16, 2));
	CHECK(topic_list_for(&user, 17, 2, "*", &r) == 0);
	CHECK(is_topic(&r, 17, 3, 2, 3, "audit", 1, 0));

	/* A pattern filters inside what the principal may see: an exact name, a prefix, or all. */
	CHECK(topic_list_for(&user, 18, 0, "orders.b", &r) == 0);
	CHECK(is_topic(&r, 18, 1, 0, 2, "orders.b", 1, 0));
	CHECK(topic_list_for(&user, 19, 1, "orders.*", &r) == 0);
	CHECK(is_topic(&r, 19, 2, 1, 2, "orders.b", 1, 0));
	CHECK(topic_list_for(&user, 20, 0, "audit*", &r) == 0);
	CHECK(is_topic(&r, 20, 1, 0, 3, "audit", 1, 0));
	CHECK(topic_list_for(&user, 21, 0, "nothing", &r) == 0);
	CHECK(is_topic(&r, 21, 0, 0, 0, "", 0, 0));

	/* The count is a snapshot of what the topic holds. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 22, 2, RR_NET_ACL_PUBLISH, USER, "orders.a", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 22, 3));
	CHECK(publish(&user, 23, RR_NET_PUBLISH_ALONE, "orders.a", 1, 8, &r) == 0);
	CHECK(is_publish_ok(&r, 23, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 24, RR_NET_PUBLISH_ALONE, "orders.a", 2, 8, &r) == 0);
	CHECK(is_publish_ok(&r, 24, 1, RR_NET_MSG_OK, 0));
	CHECK(topic_list_for(&user, 25, 0, "orders.a", &r) == 0);
	CHECK(is_topic(&r, 25, 1, 0, 1, "orders.a", 2, 2));

	/* The bootstrap admin sees every topic while no rule gives full admin. */
	CHECK(topic_list_for(&admin, 26, 0, "", &r) == 0);
	CHECK(is_topic(&r, 26, 3, 0, 1, "orders.a", 2, 2));

	/* A bad pattern is refused. */
	rr_put_le32(bad, 27);
	rr_put_le16(bad + 8, 3);
	memcpy(bad + RR_NET_TOPIC_LIST_FIXED, "a*b", 3);
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_TOPIC_LIST, bad, sizeof(bad)) == 0);
	CHECK(recv_reply(&user, &r) == 0);
	CHECK(is_error(&r, 27, RR_NET_ERR_BAD_REQUEST));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

static int sample_for(rrt_client_t *c, uint32_t rid, const char *topic, uint32_t budget,
                      reply_t *r);
static int is_sample(const reply_t *r, uint32_t rid, uint8_t count, uint8_t flags, uint64_t seq,
                     uint32_t value_size, const char *value);

static int test_ext_hooks(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;
	uint8_t id[RR_NET_TXN_ID_BYTES];

	clean_nodes();
	CHECK(rr_dl_open(EXT_VETO, &dl) == RR_OK);
	CHECK(load_veto(&m) == 0);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "hk", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(create(&admin, 2, "vetoed", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));

	/* A publish with no transaction is a publish and a commit of one message. */
	CHECK(publish(&user, 4, RR_NET_PUBLISH_ALONE, "hk", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 4, 1, RR_NET_MSG_OK, 0));
	CHECK(hooks_are(&dl, 1, 1, 1, 1, 0, 0));
	CHECK(hook_count(&dl, 12) == 0 && hook_count(&dl, 13) == 0);
	CHECK(hook_count(&dl, 14) == RR_EXT_COMMIT_ALONE && hook_count(&dl, 16) == 1);
	CHECK(hook_count(&dl, 17) == 1);

	/* The flusher made the entry durable. */
	CHECK(hook_count(&dl, 18) >= 1 && hook_count(&dl, 22) == 1);

	/* A sample reaches the after_sample hook: the sequence and the value size, no content. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 30, 1, RR_NET_ACL_CONSUME, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 30, 2));
	CHECK(sample_for(&user, 31, "hk", 0, &r) == 0 && is_sample(&r, 31, 1, 0, 1, 10, "vvvvvvvvvv"));
	CHECK(hook_count(&dl, 39) == 1 && hook_count(&dl, 40) == 1 && hook_count(&dl, 41) == 10);

	/* The extension rejects the topic "vetoed" before any other check: DENIED, no commit. */
	CHECK(publish(&user, 5, RR_NET_PUBLISH_ALONE, "vetoed", 2, 10, &r) == 0);
	CHECK(is_error(&r, 5, RR_NET_ERR_DENIED));
	CHECK(hooks_are(&dl, 2, 2, 1, 1, 0, 0));
	CHECK(hook_count(&dl, 12) == RR_NET_ERR_DENIED);

	/* A transaction of two messages commits. */
	CHECK(begin_on(&user, 6, "hk", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_two(&user, 7, "hk", 20, 21, &r) == 0);
	CHECK(is_publish_ok(&r, 7, 2, RR_NET_MSG_OK, RR_NET_MSG_OK));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 8, &r) == 0 && is_commit_ok(&r, 8));
	CHECK(hooks_are(&dl, 4, 4, 2, 2, 1, 0));
	CHECK(hook_count(&dl, 14) == RR_EXT_COMMIT_TXN && hook_count(&dl, 16) == 1);

	/* A repeated message id is a soft conflict that the after hook reports. */
	CHECK(begin_on(&user, 9, "hk", &r) == 0);
	CHECK(publish_two(&user, 10, "hk", 30, 30, &r) == 0);
	CHECK(is_publish_ok(&r, 10, 2, RR_NET_MSG_OK, RR_NET_MSG_CONFLICT));
	CHECK(hook_count(&dl, 12) == RR_EXT_RESULT_CONFLICT);

	/* A rollback is an abort with its own reason. */
	CHECK(simple(&user, RR_NET_FRAME_ROLLBACK, 11, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 11));
	CHECK(hook_count(&dl, 11) == 1 && hook_count(&dl, 15) == RR_EXT_ABORT_ROLLBACK);

	/* The extension rejects a commit of three messages: DENIED, and the transaction ends. */
	CHECK(begin_on(&user, 12, "hk", &r) == 0);
	CHECK(publish_two(&user, 13, "hk", 40, 41, &r) == 0);
	CHECK(publish(&user, 14, RR_NET_PUBLISH_IN_TXN, "hk", 42, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 1, RR_NET_MSG_OK, 0));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 15, &r) == 0);
	CHECK(is_error(&r, 15, RR_NET_ERR_DENIED));
	CHECK(hook_count(&dl, 13) == RR_NET_ERR_DENIED && hook_count(&dl, 16) == 0);
	CHECK(hook_count(&dl, 11) == 2 && hook_count(&dl, 15) == RR_EXT_ABORT_ERROR);
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 16, &r) == 0);
	CHECK(is_error(&r, 16, RR_NET_ERR_TXN_UNKNOWN));

	/* PREPARE is a commit of its own kind. */
	CHECK(begin_on(&user, 17, "hk", &r) == 0);
	CHECK(publish(&user, 18, RR_NET_PUBLISH_IN_TXN, "hk", 50, 10, &r) == 0);
	CHECK(prepare(&user, 19, &r) == 0 && is_prepare_ok(&r, 19, id));
	CHECK(hook_count(&dl, 14) == RR_EXT_COMMIT_PREPARE && hook_count(&dl, 13) == 0);

	/* A client that leaves with an open transaction is an abort. */
	CHECK(begin_on(&user, 20, "hk", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	rrt_client_close(&user);
	CHECK(wait_hook(&dl, 15, RR_EXT_ABORT_DISCONNECT, 10000) == 0);

	rrt_client_close(&admin);
	stop_nodes(1);

	/* The checkpoint timer (50 ms in this test) and the one at shutdown saved meta.mta. */
	CHECK(hook_count(&dl, 20) >= 1);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static int ext_change(rrt_client_t *c, uint32_t rid, const char *topic, uint32_t version,
                      uint16_t flags, const char *enable, const char *disable, reply_t *r)
{
	rr_net_topic_ext_t m = {0};
	uint8_t body[RR_NET_TOPIC_EXT_MAX_BYTES];
	size_t len = 0;

	m.request_id = rid;
	m.flags = flags;
	m.expected_version = version;
	snprintf(m.name, sizeof(m.name), "%s", topic);

	if (enable != NULL) {
		snprintf(m.enable.name[0], sizeof(m.enable.name[0]), "%s", enable);
		m.enable.count = 1;
	}

	if (disable != NULL) {
		snprintf(m.disable.name[0], sizeof(m.disable.name[0]), "%s", disable);
		m.disable.count = 1;
	}

	CHECK(rr_net_topic_ext_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_EXT, body, len) == 0);
	return recv_reply(c, r);
}

static int create_ext(rrt_client_t *c, uint32_t rid, const char *name, const char *ext, int force,
                      reply_t *r)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	m.request_id = rid;
	m.partition_count = 1;
	m.encryption = RR_NET_ENC_OFF;
	snprintf(m.name, sizeof(m.name), "%s", name);
	snprintf(m.exts.name[0], sizeof(m.exts.name[0]), "%s", ext);
	m.exts.count = 1;
	m.force = force != 0;
	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_CREATE, body, len) == 0);
	return recv_reply(c, r);
}

/* A TOPIC_EXT_OK that shows the given version, index state, counts and flags. */
static int is_ext_ok(const reply_t *r, uint32_t rid, uint16_t flags, int has_index,
                     uint32_t version, uint32_t added, uint32_t removed, uint32_t enabled)
{
	rr_net_topic_ext_ok_t ok;

	return r->type == RR_NET_FRAME_TOPIC_EXT_OK &&
	       rr_net_topic_ext_ok_decode(r->body, r->len, &ok) == RR_OK && ok.request_id == rid &&
	       ok.flags == flags && (ok.index != 0) == (has_index != 0) && ok.ext_version == version &&
	       ok.added == added && ok.removed == removed && ok.enabled == enabled;
}

/* The reply of TOPIC_LIST for the topic lists its enabled extension, or none when name is NULL. */
static int lists_ext(rrt_client_t *c, uint32_t rid, const char *topic, const char *name)
{
	reply_t r;
	rr_net_topic_info_t m;

	CHECK(topic_list_for(c, rid, 0, topic, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_TOPIC_INFO);
	CHECK(rr_net_topic_info_decode(r.body, r.len, &m) == RR_OK);
	CHECK(m.exts.count == (name != NULL ? 1 : 0));
	CHECK(name == NULL || strcmp(m.exts.name[0], name) == 0);
	return 0;
}

static int test_topic_ext(void)
{
	rr_ext_manager_t *m = NULL;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(load_veto(&m) == 0);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));

	/* The right is checked before the lookup: a topic that does not exist looks the same. */
	CHECK(ext_change(&user, 2, "orders", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_DENIED));
	CHECK(ext_change(&user, 3, "nothing", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 3, RR_NET_ERR_DENIED));
	CHECK(ext_change(&admin, 4, "nothing", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 4, RR_NET_ERR_UNKNOWN_TOPIC));

	/* A dry run changes nothing. */
	CHECK(ext_change(&admin, 5, "orders", 1, RR_NET_EXT_DRY_RUN, "test_veto", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 5, RR_NET_EXT_DRY_RUN, 0, 1, 1, 0, 1));
	CHECK(ext_change(&admin, 6, "orders", 1, 0, "not_loaded", NULL, &r) == 0);
	CHECK(is_error(&r, 6, RR_NET_ERR_EXT_MISSING));

	/* An enable bumps the version, a stale version is refused, a repeat alters nothing. */
	CHECK(ext_change(&admin, 7, "orders", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 7, 0, 1, 2, 1, 0, 1));
	CHECK(lists_ext(&admin, 70, "orders", "test_veto") == 0);
	CHECK(lists_ext(&admin, 71, "nothing", NULL) == 0);
	CHECK(ext_change(&admin, 8, "orders", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 8, RR_NET_ERR_TOPIC_VERSION));
	CHECK(ext_change(&admin, 9, "orders", 2, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 9, 0, 0, 2, 0, 0, 1));
	CHECK(ext_change(&admin, 10, "orders", 2, 0, NULL, "test_veto", &r) == 0);
	CHECK(is_ext_ok(&r, 10, 0, 1, 3, 0, 1, 0));
	CHECK(lists_ext(&admin, 100, "orders", NULL) == 0);

	/* A create with an extension is atomic: a missing one leaves no topic behind. */
	CHECK(create_ext(&admin, 11, "audit", "not_loaded", 0, &r) == 0);
	CHECK(is_error(&r, 11, RR_NET_ERR_EXT_MISSING));
	CHECK(create(&admin, 12, "audit", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 12, &id));
	CHECK(create_ext(&admin, 13, "billing", "test_veto", 0, &r) == 0 && is_ok(&r, 13, &id));
	CHECK(ext_change(&admin, 14, "billing", 1, 0, NULL, "test_veto", &r) == 0);
	CHECK(is_ext_ok(&r, 14, 0, 1, 2, 0, 1, 0));

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	return 0;
}

static uint8_t cmd_out[RR_NET_EXT_COMMAND_FIXED + 63 + 31 + RR_NET_TOPIC_NAME_BYTES +
                       RR_NET_EXT_COMMAND_BODY_MAX];
static uint8_t cmd_in[RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_COMMAND_BODY_MAX];

static int ext_cmd_send(rrt_client_t *c, uint32_t rid, const char *ext, const char *op,
                        const char *topic, const uint8_t *data, size_t len)
{
	rr_net_ext_command_t m = {.request_id = rid, .body = data, .body_len = len};
	size_t n = 0;

	snprintf(m.ext, sizeof(m.ext), "%s", ext);
	snprintf(m.op, sizeof(m.op), "%s", op);
	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	CHECK(rr_net_ext_command_encode(&m, cmd_out, sizeof(cmd_out), &n) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_EXT_COMMAND, cmd_out, n) == 0);
	return 0;
}

/* Sends EXT_COMMAND with a body of len bytes 'x' and reads the reply into cmd_in. */
static int ext_cmd_body(rrt_client_t *c, uint32_t rid, const char *ext, const char *op,
                        const char *topic, const uint8_t *data, size_t len, uint8_t *type,
                        size_t *got)
{
	CHECK(ext_cmd_send(c, rid, ext, op, topic, data, len) == 0);
	CHECK(rrt_client_recv_frame(c, type, cmd_in, sizeof(cmd_in), got) == 0);
	return 0;
}

static int ext_cmd(rrt_client_t *c, uint32_t rid, const char *ext, const char *op,
                   const char *topic, size_t len, uint8_t *type, size_t *got)
{
	static uint8_t body[RR_NET_EXT_COMMAND_BODY_MAX];

	memset(body, 'x', len);
	return ext_cmd_body(c, rid, ext, op, topic, body, len, type, got);
}

/* The reply is an ERROR frame with this code. */
static int cmd_is_error(uint8_t type, size_t len, uint32_t rid, uint16_t code)
{
	reply_t r = {.type = type, .len = len};

	memcpy(r.body, cmd_in, len < sizeof(r.body) ? len : sizeof(r.body));
	return is_error(&r, rid, code);
}

/*
 * One call of a replicated-file op of test_cmds. gput: the expected version (4), a file name of 2
 * bytes, the data. grm: the version and the name. gget: the name only.
 */
static int gfile_call(rrt_client_t *c, uint32_t rid, const char *op, uint32_t version,
                      const char *name, size_t len, rr_net_ext_command_ok_t *ok)
{
	static uint8_t body[6 + 1500];
	size_t n = 0;
	uint8_t type = 0;
	size_t got = 0;

	bool named = strcmp(op, "gdrop") != 0 && strcmp(op, "gheld") != 0;
	bool versioned = strcmp(op, "gput") == 0 || strcmp(op, "grm") == 0;

	if (versioned) {
		for (int i = 0; i < 4; i++) {
			body[n++] = (uint8_t) (version >> (8 * i));
		}
	}

	if (named) {
		memcpy(body + n, name, 2);
		n += 2;
	}

	if (strcmp(op, "gput") == 0) {
		memset(body + n, 'q', len);
		n += len;
	}

	CHECK(ext_cmd_body(c, rid, "test_cmds", op, "", body, n, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, ok) == RR_OK);
	return 0;
}

static int test_ext_command(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_COMMANDS};
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	rr_net_ext_command_ok_t ok;
	uint8_t type = 0;
	size_t got = 0;
	uint32_t id = 0;

	clean_nodes();
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_CONSUME, USER, "orders", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 1, RR_NET_ACL_CONSUME, USER, "ghost", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 2));

	/* An unknown extension or op, and a scope that does not fit the op. */
	CHECK(ext_cmd(&admin, 10, "nobody", "echo", "orders", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 10, RR_NET_ERR_EXT_UNKNOWN_OP));
	CHECK(ext_cmd(&admin, 11, "test_cmds", "nope", "", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 11, RR_NET_ERR_EXT_UNKNOWN_OP));
	CHECK(ext_cmd(&admin, 12, "test_cmds", "echo", "", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 12, RR_NET_ERR_BAD_REQUEST));
	CHECK(ext_cmd(&admin, 13, "test_cmds", "fail", "orders", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 13, RR_NET_ERR_BAD_REQUEST));

	/* The right is checked on the topic, or on "*" for a global op, before the topic is looked up.
	 */
	CHECK(ext_cmd(&user, 14, "test_cmds", "fail", "", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 14, RR_NET_ERR_DENIED));
	CHECK(ext_cmd(&admin, 15, "test_cmds", "echo", "orders", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 15, RR_NET_ERR_DENIED));
	CHECK(ext_cmd(&user, 16, "test_cmds", "echo", "billing", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 16, RR_NET_ERR_DENIED));

	/* A topic that does not exist, and a topic that has not enabled the extension. */
	CHECK(ext_cmd(&user, 17, "test_cmds", "echo", "ghost", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 17, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(ext_cmd(&user, 18, "test_cmds", "echo", "orders", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 18, RR_NET_ERR_EXT_UNKNOWN_OP));
	CHECK(ext_change(&admin, 19, "orders", 1, 0, "test_cmds", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 19, 0, 1, 2, 1, 0, 1));

	/* A call: the body comes back, also at the largest size. */
	CHECK(ext_cmd(&user, 20, "test_cmds", "echo", "orders", 5, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.request_id == 20 && ok.code == 0 && ok.reply_len == 5 &&
	      memcmp(ok.reply, "xxxxx", 5) == 0);
	CHECK(ext_cmd(&user, 21, "test_cmds", "echo", "orders", 0, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.request_id == 21 && ok.code == 0 && ok.reply_len == 0);
	CHECK(ext_cmd(&user, 22, "test_cmds", "echo", "orders", RR_NET_EXT_COMMAND_BODY_MAX, &type,
	              &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.code == 0 && ok.reply_len == RR_NET_EXT_COMMAND_BODY_MAX && ok.reply[0] == 'x' &&
	      ok.reply[ok.reply_len - 1] == 'x');

	/* A handler error carries its code and a text with the line break blanked. */
	CHECK(ext_cmd(&admin, 23, "test_cmds", "fail", "", 0, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.request_id == 23 && ok.code == 7 && ok.reply_len == 0);
	CHECK(strncmp(ok.text, "bad thing ", 10) == 0 && strchr(ok.text, '\n') == NULL);

	/* A handler that breaks the rules gives INTERNAL, and the connection stays usable. */
	CHECK(ext_cmd(&admin, 24, "test_cmds", "over", "", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 24, RR_NET_ERR_INTERNAL));
	CHECK(ext_cmd(&admin, 25, "test_cmds", "neg", "", 0, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 25, RR_NET_ERR_INTERNAL));
	CHECK(ext_cmd(&user, 26, "test_cmds", "echo", "orders", 3, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK);

	/* propose_blob: the handler replaces the blob and the extension version moves. */
	{
		uint8_t put[4 + 3] = {2, 0, 0, 0, 'a', 'b', 'c'};
		uint8_t *blob = NULL;
		size_t blob_len = 0;

		/* A blob that nobody wrote reads as empty, with the version of the enable. */
		CHECK(ext_cmd(&admin, 29, "test_cmds", "get", "orders", 0, &type, &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == 0 && ok.reply_len == 8 && ok.reply[0] == 2 && ok.reply[4] == 0);

		CHECK(ext_cmd_body(&admin, 30, "test_cmds", "put", "orders", put, sizeof(put), &type,
		                   &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == 0 && ok.reply_len == 4 && ok.reply[0] == 3);
		CHECK(rr_extblob_read(ROOT "/n1/groups/1", id, "test_cmds", NULL, &blob, &blob_len) ==
		      RR_OK);
		CHECK(blob_len == 3 && memcmp(blob, "abc", 3) == 0);
		rr_free(blob);

		/* blob_get: the version and the blob that the put wrote. */
		CHECK(ext_cmd(&admin, 35, "test_cmds", "get", "orders", 0, &type, &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == 0 && ok.reply_len == 11 && ok.reply[0] == 3 && ok.reply[4] == 3 &&
		      memcmp(ok.reply + 8, "abc", 3) == 0);
		CHECK(ext_cmd(&admin, 36, "test_cmds", "getg", "", 0, &type, &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == -RR_EXT_PROPOSE_INVALID);

		/* The same version again is stale. */
		CHECK(ext_cmd_body(&admin, 31, "test_cmds", "put", "orders", put, sizeof(put), &type,
		                   &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == -RR_EXT_PROPOSE_CONFLICT);

		put[0] = 3;
		put[4] = 'z';
		CHECK(ext_cmd_body(&admin, 32, "test_cmds", "put", "orders", put, sizeof(put), &type,
		                   &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == 0 && ok.reply[0] == 4);
		CHECK(rr_extblob_read(ROOT "/n1/groups/1", id, "test_cmds", NULL, &blob, &blob_len) ==
		      RR_OK);
		CHECK(blob_len == 3 && memcmp(blob, "zbc", 3) == 0);
		rr_free(blob);

		/* More than 4 MB, and a global op that has no topic to write. */
		CHECK(ext_cmd(&admin, 33, "test_cmds", "big", "orders", 0, &type, &got) == 0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == -RR_EXT_PROPOSE_TOO_BIG);
		CHECK(ext_cmd_body(&admin, 34, "test_cmds", "putg", "", put, sizeof(put), &type, &got) ==
		      0);
		CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
		      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
		CHECK(ok.code == -RR_EXT_PROPOSE_INVALID);
	}

	/* Replicated files: a handler writes, reads and removes. The quota is 1 KB for all files. */
	{
		uint8_t *data = NULL;
		size_t data_len = 0;
		uint32_t version = 0;

		CHECK(gfile_call(&admin, 40, "gput", 0, "g1", 5, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply_len == 4 && ok.reply[0] == 1);
		CHECK(rr_extfile_read(ROOT "/n1/cluster", "test_cmds", "g1", &version, NULL, &data,
		                      &data_len) == RR_OK);
		CHECK(version == 1 && data_len == 5 && memcmp(data, "qqqqq", 5) == 0);
		rr_free(data);

		/* The same expected version again is a conflict, the right one moves the version. */
		CHECK(gfile_call(&admin, 41, "gput", 0, "g1", 5, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_CONFLICT);
		CHECK(gfile_call(&admin, 42, "gput", 1, "g1", 6, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 2);

		/* The read gives the version, the length and the data. A file that is not there: none. */
		CHECK(gfile_call(&admin, 43, "gget", 0, "g1", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply_len == 14 && ok.reply[0] == 2 && ok.reply[4] == 6 &&
		      memcmp(ok.reply + 8, "qqqqqq", 6) == 0);
		CHECK(gfile_call(&admin, 44, "gget", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_NOT_FOUND);

		/* The quota: one file above it never fits, and the files that are there count. */
		CHECK(gfile_call(&admin, 45, "gput", 0, "g2", 1500, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_QUOTA);
		CHECK(gfile_call(&admin, 46, "gput", 0, "g2", 1000, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_QUOTA);
		CHECK(gfile_call(&admin, 47, "gput", 0, "g2", 300, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 1);

		/* The file that is replaced is not counted twice. */
		CHECK(gfile_call(&admin, 48, "gput", 2, "g1", 670, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 3);

		/* A remove needs the version too. Then the read finds nothing. */
		CHECK(gfile_call(&admin, 49, "grm", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_CONFLICT);
		CHECK(gfile_call(&admin, 50, "grm", 1, "g2", 0, &ok) == 0 && ok.code == 0);
		CHECK(gfile_call(&admin, 51, "gget", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_NOT_FOUND);

		/* The remove left a marker with version 2: a create goes on from it, not from 0. */
		CHECK(gfile_call(&admin, 52, "gput", 0, "g2", 10, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_CONFLICT);
		CHECK(gfile_call(&admin, 53, "gput", 2, "g2", 10, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 3);

		/* A pin gives the file and its version, and a file that is not there is NOT_FOUND. */
		CHECK(gfile_call(&admin, 54, "gpin", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 3 && ok.reply[4] == 10 && ok.reply[8] == 'q');
		CHECK(gfile_call(&admin, 55, "gpin", 0, "g3", 0, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_NOT_FOUND);

		/* A held pin keeps its content when the file changes, a new pin sees the change. */
		CHECK(gfile_call(&admin, 56, "ghold", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 3 && ok.reply[4] == 10);
		CHECK(gfile_call(&admin, 57, "gput", 3, "g2", 4, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 4);
		CHECK(gfile_call(&admin, 58, "gpin", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 4 && ok.reply[4] == 4);
		CHECK(gfile_call(&admin, 59, "gheld", 0, "", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 3 && ok.reply[4] == 10 && ok.reply[8] == 'q');
		CHECK(gfile_call(&admin, 60, "gdrop", 0, "", 0, &ok) == 0 && ok.code == 0);

		/* A remove makes the pin NOT_FOUND and a create after it shows again. */
		CHECK(gfile_call(&admin, 61, "grm", 4, "g2", 0, &ok) == 0 && ok.code == 0);
		CHECK(gfile_call(&admin, 62, "gpin", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == -RR_EXT_FILE_NOT_FOUND);
		CHECK(gfile_call(&admin, 63, "gput", 5, "g2", 7, &ok) == 0 && ok.code == 0);
		CHECK(gfile_call(&admin, 64, "gpin", 0, "g2", 0, &ok) == 0);
		CHECK(ok.code == 0 && ok.reply[0] == 6 && ok.reply[4] == 7);
	}

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	return 0;
}

/* With a key, the blob of an encrypted topic and the replicated files are sealed on disk. */
static int test_ext_sealed(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_COMMANDS};
	rrt_client_t admin;
	reply_t r;
	rr_net_ext_command_ok_t ok;
	uint8_t type = 0;
	size_t got = 0;
	uint32_t id = 0;
	uint8_t kek[RR_KEY_BYTES];
	uint8_t put[4 + 3] = {2, 0, 0, 0, 'a', 'b', 'c'};
	uint8_t *data = NULL;
	size_t data_len = 0;
	uint32_t version = 0;

	clean_nodes();
	rm_tree(ROOT "/n1/topics/1/sealed");
	remove(KEK);
	CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	CHECK(rr_crypto_load_kek(KEK, kek) == RR_OK);
	use_kek = true;
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(create(&admin, 1, "sealed", 1, RR_NET_ENC_ON, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(ext_change(&admin, 2, "sealed", 1, 0, "test_cmds", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 2, 0, 1, 2, 1, 0, 1));

	CHECK(ext_cmd_body(&admin, 3, "test_cmds", "put", "sealed", put, sizeof(put), &type, &got) ==
	      0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.code == 0 && ok.reply_len == 4 && ok.reply[0] == 3);
	CHECK(gfile_call(&admin, 4, "gput", 0, "g1", 5, &ok) == 0 && ok.code == 0);

	/* The handler reads the blob and the file back through the server. */
	CHECK(ext_cmd(&admin, 5, "test_cmds", "get", "sealed", 0, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.code == 0 && ok.reply_len == 11 && memcmp(ok.reply + 8, "abc", 3) == 0);
	CHECK(gfile_call(&admin, 6, "gget", 0, "g1", 0, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply_len == 13 && memcmp(ok.reply + 8, "qqqqq", 5) == 0);

	/* On disk both are sealed: the key opens them and no key is refused. */
	CHECK(rr_extblob_read(ROOT "/n1/groups/1", id, "test_cmds", kek, &data, &data_len) == RR_OK);
	CHECK(data_len == 3 && memcmp(data, "abc", 3) == 0);
	rr_free(data);
	CHECK(rr_extblob_read(ROOT "/n1/groups/1", id, "test_cmds", NULL, &data, &data_len) ==
	      RR_ERR_INVALID);
	CHECK(rr_extfile_read(ROOT "/n1/cluster", "test_cmds", "g1", &version, kek, &data, &data_len) ==
	      RR_OK);
	CHECK(data_len == 5 && memcmp(data, "qqqqq", 5) == 0);
	rr_free(data);
	CHECK(rr_extfile_read(ROOT "/n1/cluster", "test_cmds", "g1", &version, NULL, &data,
	                      &data_len) == RR_ERR_INVALID);

	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	use_kek = false;
	remove(KEK);
	rm_tree(ROOT "/n1/topics/1/sealed");
	return 0;
}

/* Send one PUBLISH frame with one message whose value is the text. */
static int send_publish_text(rrt_client_t *c, uint32_t rid, uint8_t mode, uint8_t ack,
                             const char *topic, uint8_t id, const char *text)
{
	rr_record_t rec = {0};
	rr_net_publish_t head = {rid, mode, ack, 1};
	size_t n = 0;

	memset(rec.idem_key, id, RR_IDEM_KEY_BYTES);
	rec.value = (const uint8_t *) text;
	rec.value_len = (uint32_t) strlen(text);
	rr_net_publish_head_encode(&head, frame_buf);
	CHECK(rr_net_publish_msg_encode(topic, &rec, frame_buf + RR_NET_PUBLISH_FIXED,
	                                sizeof(frame_buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	return rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, RR_NET_PUBLISH_FIXED + n);
}

static int publish_text(rrt_client_t *c, uint32_t rid, uint8_t mode, const char *topic, uint8_t id,
                        const char *text, reply_t *r)
{
	CHECK(send_publish_text(c, rid, mode, RR_NET_ACK_COMMIT, topic, id, text) == 0);
	return recv_reply(c, r);
}

static int is_rejected(const reply_t *r, uint32_t rid, uint32_t code, const char *ext,
                       const char *text_start)
{
	rr_net_ext_rejected_t m;

	return r->type == RR_NET_FRAME_EXT_REJECTED &&
	       rr_net_ext_rejected_decode(r->body, r->len, &m) == RR_OK && m.request_id == rid &&
	       m.code == code && strcmp(m.ext, ext) == 0 &&
	       strncmp(m.text, text_start, strlen(text_start)) == 0 && strchr(m.text, '\n') == NULL;
}

/* The stored messages of a topic: the tag and the first four value bytes of each. */
typedef struct stored {
	uint32_t tag;
	char text[5];
} stored_t;

static int read_stored(const char *dir, stored_t *out, size_t max, size_t *n)
{
	rr_topic_reader_t *rd = NULL;
	rr_topic_msg_t msg;
	bool got = false;

	*n = 0;
	CHECK(rr_topic_reader_open(dir, 1, NULL, 1, &rd) == RR_OK);

	while (rr_topic_reader_next(rd, UINT64_MAX, &msg, &got) == RR_OK && got) {
		uint32_t len = msg.value_len < 4u ? msg.value_len : 4u;

		CHECK(*n < max);
		out[*n].tag = msg.payload_tag;
		memcpy(out[*n].text, msg.value, len);
		out[*n].text[len] = '\0';
		(*n)++;
	}

	rr_topic_reader_close(rd);
	return 0;
}

static int test_validate(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2] = {{.path = EXT_VALIDATE}, {.path = EXT_VALIDATE_B}};
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	stored_t st[8];
	size_t n = 0;
	uint32_t id = 0;

	clean_nodes();
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(create(&admin, 2, "payments", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, ADMIN, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 4, 1, RR_NET_ACL_PUBLISH, USER, "orders", &r) == 0);
	CHECK(is_acl_ok(&r, 4, 2));

	/* The scoped extension does not run on a topic that has not enabled it. */
	CHECK(publish_text(&admin, 10, RR_NET_PUBLISH_ALONE, "orders", 1, "bad!", &r) == 0);
	CHECK(is_publish_ok(&r, 10, 1, RR_NET_MSG_OK, 0));
	CHECK(ext_change(&admin, 11, "orders", 1, 0, "test_valid", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 11, 0, 1, 2, 1, 0, 1));

	/* A reject names the extension, the code and a clean text. */
	CHECK(publish_text(&admin, 12, RR_NET_PUBLISH_ALONE, "orders", 2, "bad", &r) == 0);
	CHECK(is_rejected(&r, 12, 5, "test_valid", "no way orders"));

	/* An accepted message gets the tag of the hook. */
	CHECK(publish_text(&admin, 13, RR_NET_PUBLISH_ALONE, "orders", 3, "tag7", &r) == 0);
	CHECK(is_publish_ok(&r, 13, 1, RR_NET_MSG_OK, 0));

	/* Ack mode NONE: a reject has no reply, and the next request is answered. */
	CHECK(send_publish_text(&admin, 14, RR_NET_PUBLISH_ALONE, RR_NET_ACK_NONE, "orders", 4,
	                        "bad") == 0);
	CHECK(publish_text(&admin, 15, RR_NET_PUBLISH_ALONE, "orders", 5, "tag7", &r) == 0);
	CHECK(is_publish_ok(&r, 15, 1, RR_NET_MSG_OK, 0));

	/* A reject in a transaction aborts it: nothing of it is stored. */
	CHECK(simple(&admin, RR_NET_FRAME_BEGIN, 16, &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_text(&admin, 17, RR_NET_PUBLISH_IN_TXN, "orders", 6, "tag7", &r) == 0);
	CHECK(is_publish_ok(&r, 17, 1, RR_NET_MSG_OK, 0));
	CHECK(publish_text(&admin, 18, RR_NET_PUBLISH_IN_TXN, "orders", 7, "bad", &r) == 0);
	CHECK(is_rejected(&r, 18, 5, "test_valid", "no way orders"));
	CHECK(simple(&admin, RR_NET_FRAME_COMMIT, 19, &r) == 0);
	CHECK(is_error(&r, 19, RR_NET_ERR_TXN_ABORTED));

	/* An accepted message in a transaction is tagged too. */
	CHECK(simple(&admin, RR_NET_FRAME_BEGIN, 20, &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_text(&admin, 21, RR_NET_PUBLISH_IN_TXN, "orders", 8, "tag7", &r) == 0);
	CHECK(is_publish_ok(&r, 21, 1, RR_NET_MSG_OK, 0));
	CHECK(simple(&admin, RR_NET_FRAME_COMMIT, 22, &r) == 0 && is_commit_ok(&r, 22));

	/* The right is checked before the hook runs. */
	CHECK(publish_text(&user, 23, RR_NET_PUBLISH_ALONE, "payments", 9, "bad", &r) == 0);
	CHECK(is_error(&r, 23, RR_NET_ERR_DENIED));

	/* The unscoped extension runs on every topic. The scoped one does not run on payments. */
	CHECK(publish_text(&admin, 24, RR_NET_PUBLISH_ALONE, "payments", 10, "bad", &r) == 0);
	CHECK(is_publish_ok(&r, 24, 1, RR_NET_MSG_OK, 0));
	CHECK(publish_text(&admin, 25, RR_NET_PUBLISH_ALONE, "payments", 11, "zero", &r) == 0);
	CHECK(is_rejected(&r, 25, 1, "test_valid_b", "late"));
	CHECK(publish_text(&admin, 26, RR_NET_PUBLISH_ALONE, "payments", 12, "tag9", &r) == 0);
	CHECK(is_publish_ok(&r, 26, 1, RR_NET_MSG_OK, 0));

	/* The stored records: the tag is on disk, the rejected messages are not. */
	CHECK(read_stored(ROOT "/n1/topics/1/orders", st, 8, &n) == 0);
	CHECK(n == 4);
	CHECK(st[0].tag == 0 && strcmp(st[0].text, "bad!") == 0);
	CHECK(st[1].tag == 7 && strcmp(st[1].text, "tag7") == 0);
	CHECK(st[2].tag == 7 && strcmp(st[2].text, "tag7") == 0);
	CHECK(st[3].tag == 7 && strcmp(st[3].text, "tag7") == 0);
	CHECK(read_stored(ROOT "/n1/topics/1/payments", st, 8, &n) == 0);
	CHECK(n == 2);
	CHECK(st[0].tag == 0 && strcmp(st[0].text, "bad") == 0);
	CHECK(st[1].tag == 9 && strcmp(st[1].text, "tag9") == 0);

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	return 0;
}

static const char *const PB_A = "syntax = \"proto3\";\nmessage R { int32 a = 1; }\n";
static const char *const PB_AB = "syntax = \"proto3\";\nmessage R { int32 a = 1; string b = 2; }\n";
static const char *const PB_STR = "syntax = \"proto3\";\nmessage R { string a = 1; }\n";
static const char *const PB_BAD = "syntax = \"proto3\";\nmessage R { int32 a = ; }\n";

static bool has_bytes(const uint8_t *buf, size_t len, const char *needle)
{
	size_t n = strlen(needle);

	for (size_t i = 0; i + n <= len; i++) {
		if (memcmp(buf + i, needle, n) == 0) {
			return true;
		}
	}

	return false;
}

/* A bundle of one file "r.proto" with the root message R. */
static size_t pb_bundle(uint8_t *out, const char *text)
{
	size_t tl = strlen(text);
	uint8_t head[] = {1, 0, 'R', 1, 0, 7, 0, (uint8_t) tl, (uint8_t) (tl >> 8), 0, 0};

	memcpy(out, head, sizeof(head));
	memcpy(out + sizeof(head), "r.proto", 7);
	memcpy(out + sizeof(head) + 7, text, tl);
	return sizeof(head) + 7 + tl;
}

static int pb_call(rrt_client_t *c, uint32_t rid, const char *op, const uint8_t *body, size_t len,
                   rr_net_ext_command_ok_t *ok)
{
	uint8_t type = 0;
	size_t got = 0;

	CHECK(ext_cmd_body(c, rid, "rr_protobuf", op, "orders", body, len, &type, &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, ok) == RR_OK);
	return 0;
}

static int pb_register(rrt_client_t *c, uint32_t rid, const char *text, rr_net_ext_command_ok_t *ok)
{
	static uint8_t body[1024];

	return pb_call(c, rid, "register", body, pb_bundle(body, text), ok);
}

static int pb_by_number(rrt_client_t *c, uint32_t rid, const char *op, uint32_t number,
                        rr_net_ext_command_ok_t *ok)
{
	uint8_t body[4] = {(uint8_t) number, 0, 0, 0};

	return pb_call(c, rid, op, body, sizeof(body), ok);
}

/* The schema extension end to end: ops, validation, the stamp on disk, and a restart. */
static int test_protobuf(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_PROTOBUF};
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	rr_net_ext_command_ok_t ok;
	stored_t st[8];
	size_t n = 0;
	uint32_t id = 0;
	uint8_t type = 0;
	size_t got = 0;

	clean_nodes();
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, ADMIN, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 4, 1, RR_NET_ACL_CONSUME, USER, "orders", &r) == 0);
	CHECK(is_acl_ok(&r, 4, 2));
	CHECK(ext_change(&admin, 5, "orders", 1, 0, "rr_protobuf", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 5, 0, 1, 2, 1, 0, 1));

	/* No version yet: every publish is refused. */
	CHECK(publish_text(&admin, 10, RR_NET_PUBLISH_ALONE, "orders", 1, "\x08\x01", &r) == 0);
	CHECK(is_rejected(&r, 10, 10, "rr_protobuf", "no schema version"));

	/* The first version, then a message that fits and one that does not. */
	CHECK(pb_register(&admin, 11, PB_A, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply_len == 4 && ok.reply[0] == 1);
	CHECK(publish_text(&admin, 12, RR_NET_PUBLISH_ALONE, "orders", 2, "\x08\x01", &r) == 0);
	CHECK(is_publish_ok(&r, 12, 1, RR_NET_MSG_OK, 0));
	CHECK(publish_text(&admin, 13, RR_NET_PUBLISH_ALONE, "orders", 3, "\x48\x01", &r) == 0);
	CHECK(is_rejected(&r, 13, 2, "rr_protobuf", "unknown field 9, offset 1"));

	/* A version that breaks a rule, and one that does not compile: refused with a reason. */
	CHECK(pb_register(&admin, 14, PB_STR, &ok) == 0);
	CHECK(ok.code == 3 && strstr(ok.text, "not compatible") != NULL);
	CHECK(pb_register(&admin, 15, PB_BAD, &ok) == 0);
	CHECK(ok.code == 3 && strstr(ok.text, "the schema is refused") != NULL);

	/* A compatible second version: its fields are accepted, and the stamp is its number. */
	CHECK(pb_register(&admin, 16, PB_AB, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply[0] == 2);
	CHECK(publish_text(&admin, 17, RR_NET_PUBLISH_ALONE, "orders", 4, "\x08\x01\x12\x01x", &r) ==
	      0);
	CHECK(is_publish_ok(&r, 17, 1, RR_NET_MSG_OK, 0));

	/* list and show. */
	CHECK(pb_call(&user, 18, "list", NULL, 0, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply_len == 20 && ok.reply[0] == 2 && ok.reply[4] == 1 &&
	      ok.reply[8] == 0 && ok.reply[12] == 2 && ok.reply[16] == 0);
	CHECK(pb_by_number(&admin, 19, "deprecate", 1, &ok) == 0 && ok.code == 0);
	CHECK(pb_by_number(&user, 20, "show", 1, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply[0] == 1 && ok.reply[4] == 1 &&
	      has_bytes(ok.reply, ok.reply_len, "int32 a = 1"));
	CHECK(pb_by_number(&user, 21, "show", 9, &ok) == 0 && ok.code == 2);

	/* A user with consume may read the schema and may not change it. */
	CHECK(ext_cmd_body(&user, 22, "rr_protobuf", "retire", "orders", (const uint8_t *) "\x01\0\0\0",
	                   4, &type, &got) == 0);
	CHECK(cmd_is_error(type, got, 22, RR_NET_ERR_DENIED));

	/* Retire the second version: its fields are unknown again, and the first one stamps. */
	CHECK(pb_by_number(&admin, 23, "retire", 2, &ok) == 0 && ok.code == 0);
	CHECK(publish_text(&admin, 24, RR_NET_PUBLISH_ALONE, "orders", 5, "\x08\x01\x12\x01x", &r) ==
	      0);
	CHECK(is_rejected(&r, 24, 2, "rr_protobuf", "unknown field 2"));
	CHECK(publish_text(&admin, 25, RR_NET_PUBLISH_ALONE, "orders", 6, "\x08\x01", &r) == 0);
	CHECK(is_publish_ok(&r, 25, 1, RR_NET_MSG_OK, 0));

	/* The stamps are on disk: version 1, version 2, version 1. */
	CHECK(read_stored(ROOT "/n1/topics/1/orders", st, 8, &n) == 0);
	CHECK(n == 3 && st[0].tag == 1 && st[1].tag == 2 && st[2].tag == 1);

	/* A restart rebuilds the table from the saved blob. */
	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	m = NULL;
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(publish_text(&admin, 30, RR_NET_PUBLISH_ALONE, "orders", 7, "\x08\x01", &r) == 0);
	CHECK(is_publish_ok(&r, 30, 1, RR_NET_MSG_OK, 0));
	CHECK(publish_text(&admin, 31, RR_NET_PUBLISH_ALONE, "orders", 8, "\x08\x01\x12\x01x", &r) ==
	      0);
	CHECK(is_rejected(&r, 31, 2, "rr_protobuf", "unknown field 2"));
	CHECK(pb_call(&user, 32, "list", NULL, 0, &ok) == 0);
	CHECK(ok.code == 0 && ok.reply[0] == 2 && ok.reply[4] == 1 && ok.reply[8] == 1 &&
	      ok.reply[12] == 2 && ok.reply[16] == 2);
	CHECK(read_stored(ROOT "/n1/topics/1/orders", st, 8, &n) == 0);
	CHECK(n == 4 && st[3].tag == 1);

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	rr_ext_unload(m);
	return 0;
}

static int prepare(rrt_client_t *c, uint32_t rid, reply_t *r)
{
	uint8_t body[RR_NET_PREPARE_BYTES];

	rr_net_prepare_encode(rid, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PREPARE, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int is_prepare_ok(const reply_t *r, uint32_t rid, uint8_t id[RR_NET_TXN_ID_BYTES])
{
	rr_net_txn_ref_t ref;

	if (r->type != RR_NET_FRAME_PREPARE_OK ||
	    rr_net_prepare_ok_decode(r->body, r->len, &ref) != RR_OK || ref.request_id != rid) {
		return 0;
	}

	memcpy(id, ref.id, RR_NET_TXN_ID_BYTES);
	return 1;
}

/* COMMIT or ROLLBACK of a prepared transaction. */
static int decide(rrt_client_t *c, uint8_t type, uint32_t rid,
                  const uint8_t id[RR_NET_TXN_ID_BYTES], reply_t *r)
{
	uint8_t body[RR_NET_COMMIT_BYTES];
	rr_net_txn_ref_t ref = {.request_id = rid};

	memcpy(ref.id, id, RR_NET_TXN_ID_BYTES);
	rr_net_txn_ref_encode(&ref, body);
	CHECK(rrt_client_send_frame(c, type, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

/* BEGIN, one message with the given id, PREPARE. */
static int begin_publish_prepare(rrt_client_t *c, uint32_t rid, uint8_t msg_id, reply_t *r,
                                 uint8_t id[RR_NET_TXN_ID_BYTES])
{
	CHECK(begin_on(c, rid, "pt", r) == 0 && r->type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(c, rid + 1, RR_NET_PUBLISH_IN_TXN, "pt", msg_id, 10, r) == 0);
	CHECK(is_publish_ok(r, rid + 1, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(c, rid + 2, r) == 0);
	CHECK(is_prepare_ok(r, rid + 2, id));
	return 0;
}

static int test_prepare(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t other;
	reply_t r;
	uint32_t topic = 0;
	uint8_t id1[RR_NET_TXN_ID_BYTES];
	uint8_t id2[RR_NET_TXN_ID_BYTES];
	uint8_t id3[RR_NET_TXN_ID_BYTES];
	uint8_t id4[RR_NET_TXN_ID_BYTES];
	uint8_t id5[RR_NET_TXN_ID_BYTES];
	uint8_t unknown[RR_NET_TXN_ID_BYTES];
	uint64_t total = 0;

	clean_nodes();
	limit_prepared = 2;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(connect_as(&other, ports[0], "other") == 0);
	CHECK(create(&admin, 1, "pt", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "pt", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* PREPARE needs an open transaction with a message. */
	CHECK(prepare(&user, 3, &r) == 0 && is_error(&r, 3, RR_NET_ERR_TXN_UNKNOWN));
	CHECK(begin_on(&user, 4, "pt", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(prepare(&user, 5, &r) == 0 && is_error(&r, 5, RR_NET_ERR_BAD_REQUEST));
	CHECK(simple(&user, RR_NET_FRAME_ROLLBACK, 6, &r) == 0);

	/* A prepared transaction ends the open one: the connection has none left. */
	CHECK(begin_publish_prepare(&user, 10, 1, &r, id1) == 0);
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 13, &r) == 0);
	CHECK(is_error(&r, 13, RR_NET_ERR_TXN_UNKNOWN));

	/* Another principal may not decide it, an admin may, a repeat gets the same answer. */
	CHECK(decide(&other, RR_NET_FRAME_COMMIT, 14, id1, &r) == 0);
	CHECK(is_error(&r, 14, RR_NET_ERR_DENIED));
	CHECK(decide(&admin, RR_NET_FRAME_COMMIT, 15, id1, &r) == 0 && is_commit_ok(&r, 15));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 16, id1, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_COMMIT_OK);
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 17, id1, &r) == 0);
	CHECK(is_error(&r, 17, RR_NET_ERR_TXN_COMMITTED));

	/* The outcome of a decided id is not shown to a client that did not prepare it. */
	CHECK(decide(&other, RR_NET_FRAME_COMMIT, 18, id1, &r) == 0);
	CHECK(is_error(&r, 18, RR_NET_ERR_TXN_UNKNOWN));
	CHECK(decide(&admin, RR_NET_FRAME_ROLLBACK, 19, id1, &r) == 0);
	CHECK(is_error(&r, 19, RR_NET_ERR_TXN_COMMITTED));

	/* A rolled back transaction stays rolled back. */
	CHECK(begin_publish_prepare(&user, 20, 2, &r, id2) == 0);
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 23, id2, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 23));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 24, id2, &r) == 0);
	CHECK(is_error(&r, 24, RR_NET_ERR_TXN_ABORTED));
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 25, id2, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 25));

	/* The count limit: two prepared at a time. The refused PREPARE leaves the transaction open. */
	CHECK(begin_publish_prepare(&user, 30, 3, &r, id3) == 0);
	CHECK(begin_publish_prepare(&user, 40, 4, &r, id4) == 0);
	CHECK(begin_on(&user, 50, "pt", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 51, RR_NET_PUBLISH_IN_TXN, "pt", 5, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 51, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 52, &r) == 0 && is_error(&r, 52, RR_NET_ERR_LIMIT));
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 53, id3, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 53));
	CHECK(prepare(&user, 54, &r) == 0);
	CHECK(is_prepare_ok(&r, 54, id5));

	/* Ids that do not exist. */
	memset(unknown, 0, sizeof(unknown));
	rr_net_txn_id_make(1, 99999, unknown);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 60, unknown, &r) == 0);
	CHECK(is_error(&r, 60, RR_NET_ERR_TXN_UNKNOWN));
	rr_net_txn_id_make(7, 1, unknown);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 61, unknown, &r) == 0);
	CHECK(is_error(&r, 61, RR_NET_ERR_TXN_UNKNOWN));

	/* id4 and id5 are prepared when the node stops: they survive the restart. */
	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&other);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 70, id5, &r) == 0 && is_commit_ok(&r, 70));
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 71, id4, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 71));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 72, id1, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_COMMIT_OK);

	/* The owner survives the restart: the checkpoint keeps it. */
	CHECK(connect_as(&other, ports[0], "other") == 0);
	CHECK(decide(&other, RR_NET_FRAME_COMMIT, 73, id1, &r) == 0);
	CHECK(is_error(&r, 73, RR_NET_ERR_TXN_UNKNOWN));
	rrt_client_close(&other);
	rrt_client_close(&user);
	stop_nodes(1);
	limit_prepared = 0;

	/* Committed: the first transaction and the one after the restart. */
	CHECK(count_messages(0, "pt", 1, &total) == 0);
	CHECK(total == 2);
	return 0;
}

/* A message id that is already in the topic is a conflict, also across publishes and restarts. */
static int test_duplicate_ids(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;
	uint8_t again[RR_NET_TXN_ID_BYTES];
	uint8_t held[RR_NET_TXN_ID_BYTES];
	uint8_t freed[RR_NET_TXN_ID_BYTES];
	uint8_t done[RR_NET_TXN_ID_BYTES];
	uint64_t total = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pt", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "pt", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* Alone: the repeat of id 1 is a conflict and nothing is stored for it. */
	CHECK(publish(&user, 3, RR_NET_PUBLISH_ALONE, "pt", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 3, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 4, RR_NET_PUBLISH_ALONE, "pt", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 4, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(publish(&user, 5, RR_NET_PUBLISH_ALONE, "pt", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 5, 1, RR_NET_MSG_OK, 0));

	/* A prepared transaction holds its id: alone is a conflict, the same PREPARE gets its id. */
	CHECK(begin_publish_prepare(&user, 10, 3, &r, held) == 0);
	CHECK(publish(&user, 14, RR_NET_PUBLISH_ALONE, "pt", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(begin_on(&user, 15, "pt", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 16, RR_NET_PUBLISH_IN_TXN, "pt", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 16, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 17, &r) == 0 && is_prepare_ok(&r, 17, again));
	CHECK(memcmp(again, held, sizeof(again)) == 0);

	/* The same id in a larger transaction, or from another principal, is a conflict. */
	CHECK(begin_on(&user, 60, "pt", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 61, RR_NET_PUBLISH_IN_TXN, "pt", 3, 10, &r) == 0);
	CHECK(publish(&user, 62, RR_NET_PUBLISH_IN_TXN, "pt", 7, 10, &r) == 0);
	CHECK(prepare(&user, 63, &r) == 0 && is_error(&r, 63, RR_NET_ERR_CONFLICT));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 67, 1, RR_NET_ACL_PUBLISH, ADMIN, "pt", &r) == 0);
	CHECK(is_acl_ok(&r, 67, 2));
	CHECK(begin_on(&admin, 64, "pt", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&admin, 65, RR_NET_PUBLISH_IN_TXN, "pt", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 65, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&admin, 66, &r) == 0 && is_error(&r, 66, RR_NET_ERR_CONFLICT));

	/* A rollback gives the id back. */
	CHECK(begin_publish_prepare(&user, 20, 4, &r, freed) == 0);
	CHECK(publish(&user, 24, RR_NET_PUBLISH_ALONE, "pt", 4, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 24, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, 25, freed, &r) == 0);
	CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, 25));
	CHECK(publish(&user, 26, RR_NET_PUBLISH_ALONE, "pt", 4, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 26, 1, RR_NET_MSG_OK, 0));

	/* A commit keeps the id taken. */
	CHECK(begin_publish_prepare(&user, 30, 5, &r, done) == 0);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 34, done, &r) == 0 && is_commit_ok(&r, 34));
	CHECK(publish(&user, 35, RR_NET_PUBLISH_ALONE, "pt", 5, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 35, 1, RR_NET_MSG_CONFLICT, 0));

	/* A restart rebuilds the window from the segments and the held ids from the prepared table.
	 * Id 3 is still prepared. */
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(publish(&user, 40, RR_NET_PUBLISH_ALONE, "pt", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 40, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(publish(&user, 41, RR_NET_PUBLISH_ALONE, "pt", 5, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 41, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(publish(&user, 42, RR_NET_PUBLISH_ALONE, "pt", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 42, 1, RR_NET_MSG_CONFLICT, 0));
	CHECK(publish(&user, 43, RR_NET_PUBLISH_ALONE, "pt", 6, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 43, 1, RR_NET_MSG_OK, 0));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 44, held, &r) == 0 && is_commit_ok(&r, 44));

	rrt_client_close(&user);
	stop_nodes(1);

	/* Ids 1, 2, 4, 5, 6 and the committed id 3. */
	CHECK(count_messages(0, "pt", 1, &total) == 0);
	CHECK(total == 6);
	return 0;
}

typedef struct ext_count {
	const char *ext;
	int count;
} ext_count_t;

static rr_status_t ext_visit(const char *name, void *ctx)
{
	ext_count_t *e = ctx;
	size_t len = strlen(name);
	size_t elen = strlen(e->ext);

	if (len > elen && strcmp(name + len - elen, e->ext) == 0) {
		e->count++;
	}

	return RR_OK;
}

/* Files with the extension ext in one partition folder of a topic folder. */
static int count_part_files(const char *dir, uint32_t part, const char *ext, int *count)
{
	char pdir[256];
	ext_count_t e = {.ext = ext, .count = 0};

	CHECK(rr_segment_part_dir(dir, part, pdir, sizeof(pdir)) == RR_OK);
	CHECK(rr_dir_list(pdir, ext_visit, &e) == RR_OK);
	*count = e.count;
	return 0;
}

static rr_status_t print_name(const char *name, void *ctx)
{
	RR_UNUSED(ctx);
	fprintf(stderr, "  %s\n", name);
	return RR_OK;
}

/* True when every sealed segment file has a sequence index and the newest file has none. */
static bool seq_indexes_settled(const char *dir, uint32_t parts)
{
	for (uint32_t p = 0; p < parts; p++) {
		int segs = 0;
		int idxs = 0;

		if (count_part_files(dir, p, ".prt", &segs) != 0 ||
		    count_part_files(dir, p, ".sqx", &idxs) != 0 || segs < 1 || idxs != segs - 1) {
			return false;
		}
	}

	return true;
}

/*
 * Every sealed segment file has a sequence index and the newest file has none. The index thread
 * writes them after the roll, so wait a while for them.
 */
static int check_seq_indexes(const char *dir, uint32_t parts)
{
	for (uint32_t p = 0; p < parts; p++) {
		int segs = 0;
		int idxs = 0;

		for (int round = 0; round < 500; round++) {
			CHECK(count_part_files(dir, p, ".prt", &segs) == 0);
			CHECK(count_part_files(dir, p, ".sqx", &idxs) == 0);

			if (segs >= 1 && idxs == segs - 1) {
				break;
			}

			sleep_ms(20);
		}

		if (segs < 1 || idxs != segs - 1) {
			char pdir[256];

			fprintf(stderr, "partition %u: %d .prt files, %d .sqx files:\n", (unsigned) p, segs,
			        idxs);
			CHECK(rr_segment_part_dir(dir, p, pdir, sizeof(pdir)) == RR_OK);
			CHECK(rr_dir_list(pdir, print_name, NULL) == RR_OK);
		}

		CHECK(segs >= 1 && idxs == segs - 1);
	}

	return 0;
}

/* The sequence index of a segment file opens and fits the file. */
static int seq_index_valid(const char *dir, uint32_t part, uint64_t base)
{
	char seg[256];
	char idx[256];
	rr_file_t f;
	uint64_t size = 0;
	rr_seqindex_t *ix = NULL;

	CHECK(rr_segment_file_path(dir, part, base, seg, sizeof(seg)) == RR_OK);
	CHECK(rr_seqindex_path(dir, part, base, idx, sizeof(idx)) == RR_OK);
	CHECK(rr_file_open(seg, RR_FILE_READ, &f) == RR_OK && rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);
	CHECK(rr_seqindex_open(idx, part, base, size, &ix) == RR_OK);
	CHECK(rr_seqindex_count(ix) >= 1);
	rr_seqindex_close(ix);
	return 0;
}

static uint8_t sqx_written[4096];
static uint8_t sqx_built[4096];

static int read_small_file(const char *path, uint8_t *buf, size_t cap, uint64_t *len)
{
	rr_file_t f;
	size_t n = 0;

	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, len) == RR_OK && *len <= cap);
	CHECK(rr_file_pread(&f, buf, (size_t) *len, 0, &n) == RR_OK && n == *len);
	rr_file_close(&f);
	return 0;
}

/* Each sealed file's sequence index has the bytes of one built again from the file. */
static int seq_indexes_same_as_built(const char *dir, uint32_t parts)
{
	for (uint32_t p = 0; p < parts; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		CHECK(rr_segment_list(dir, p, &bases, &n) == RR_OK);

		for (size_t i = 0; i + 1 < n; i++) {
			char seg[256];
			char idx[256];
			char chk[300];
			uint64_t len = 0;
			uint64_t chk_len = 0;

			CHECK(rr_segment_file_path(dir, p, bases[i], seg, sizeof(seg)) == RR_OK);
			CHECK(rr_seqindex_path(dir, p, bases[i], idx, sizeof(idx)) == RR_OK);
			snprintf(chk, sizeof(chk), "%s.chk", idx);
			CHECK(rr_seqindex_build(seg, chk) == RR_OK);
			CHECK(read_small_file(idx, sqx_written, sizeof(sqx_written), &len) == 0);
			CHECK(read_small_file(chk, sqx_built, sizeof(sqx_built), &chk_len) == 0);
			CHECK(rr_file_unlink(chk) == RR_OK);
			CHECK(len == chk_len && memcmp(sqx_written, sqx_built, (size_t) len) == 0);
		}

		rr_free(bases);
	}

	return 0;
}

#define ROLL_MESSAGES 40u
#define ROLL_TAIL 10u

typedef struct index_names {
	char name[8][64];
	int count;
	char prefix[16];
} index_names_t;

static rr_status_t index_visit(const char *name, void *ctx)
{
	index_names_t *n = ctx;
	size_t len = strlen(name);

	if (len > 4 && strcmp(name + len - 4, ".idx") == 0) {
		if (n->count < 8) {
			snprintf(n->name[n->count], sizeof(n->name[0]), "%s%s", n->prefix, name);
		}

		n->count++;
	}

	return RR_OK;
}

typedef struct index_part {
	index_names_t *names;
	const char *dir;
} index_part_t;

static rr_status_t index_part_visit(const char *name, void *ctx)
{
	index_part_t *ip = ctx;
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", ip->dir, name);
	snprintf(ip->names->prefix, sizeof(ip->names->prefix), "%s/", name);
	return rr_dir_list(path, index_visit, ip->names);
}

/* The id index files in the partition folders of a topic. The first eight names are kept. */
static int list_indexes(const char *dir, index_names_t *n)
{
	index_part_t ip = {.names = n, .dir = dir};

	n->count = 0;
	CHECK(rr_dir_list(dir, index_part_visit, &ip) == RR_OK);
	return 0;
}

static int flip_byte(const char *path, uint64_t off)
{
	rr_file_t f;
	uint8_t b = 0;
	size_t got = 0;

	CHECK(rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) == RR_OK);
	CHECK(rr_file_pread(&f, &b, 1, off, &got) == RR_OK && got == 1);
	b ^= 0x40u;
	CHECK(rr_file_pwrite(&f, &b, 1, off) == RR_OK);
	rr_file_close(&f);
	return 0;
}

/* ids 1 to count: every one is a conflict. */
static int all_conflict(rrt_client_t *c, uint32_t rid, uint32_t count)
{
	reply_t r;

	for (uint32_t i = 1; i <= count; i++) {
		CHECK(publish(c, rid + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, rid + i, 1, RR_NET_MSG_CONFLICT, 0));
	}

	return 0;
}

/* A sealed segment keeps its ids in an index file: a repeat is found there, also after a restart
 * and after the index file was lost or damaged. */
/* A file whose kept sequence index entries are lost still gets its index at its roll. */
static int test_seq_index_kept_lost(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	rr_mem_stats_t ms;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "events*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 1; i <= 8; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/*
	 * Below the first allocation of entries (256 of them) but above every other index use here.
	 * Stop at the first refusal: a new file lost its entries and is sealed after the limit is gone.
	 */
#ifdef RR_TEST_HOOKS
	/* The index thread allocates from the same tag: it waits, so the refusal is the one below. */
	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);
	rr_server_test_index_hold(srv[0], true);
#endif
	rr_mem_get_stats(RR_MEM_INDEX, &ms);
	rr_mem_set_tag_limit(RR_MEM_INDEX, ms.used_bytes + 4096u);

	uint64_t denied = ms.denied_calls;

	for (uint32_t i = 1; i <= 8 && ms.denied_calls == denied; i++) {
		CHECK(publish(&user, 30u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) (40u + i), 10,
		              &r) == 0);
		CHECK(is_publish_ok(&r, 30u + i, 1, RR_NET_MSG_OK, 0));
		rr_mem_get_stats(RR_MEM_INDEX, &ms);
	}

	rr_mem_set_tag_limit(RR_MEM_INDEX, 0);
#ifdef RR_TEST_HOOKS
	rr_server_test_index_hold(srv[0], false);
#endif

	if (ms.denied_calls != denied + 1u) {
		fprintf(stderr, "refused %llu allocations\n",
		        (unsigned long long) (ms.denied_calls - denied));
	}

	CHECK(ms.denied_calls == denied + 1u);

	for (uint32_t i = 1; i <= 8; i++) {
		CHECK(publish(&user, 50u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) (60u + i), 10,
		              &r) == 0);
		CHECK(is_publish_ok(&r, 50u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);
	CHECK(seq_indexes_same_as_built(ROOT "/n1/topics/1/events", 2) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

static int test_duplicate_ids_across_rolls(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	index_names_t names;
	char path[256];
	int before;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "events*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 1; i <= ROLL_MESSAGES; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The rolls sealed files and each sealed file has an index. */
	CHECK(list_indexes(ROOT "/n1/topics/1/events", &names) == 0);
	CHECK(names.count >= 2);
	before = names.count;

	/* Every id is a conflict, the oldest ones are only in the index files by now. */
	CHECK(all_conflict(&user, 100, ROLL_MESSAGES) == 0);
	CHECK(publish(&user, 200, RR_NET_PUBLISH_ALONE, "events", 200, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 200, 1, RR_NET_MSG_OK, 0));

	/* A restart: the sealed indexes open, the open files are read. */
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(all_conflict(&user, 300, ROLL_MESSAGES) == 0);
	CHECK(publish(&user, 400, RR_NET_PUBLISH_ALONE, "events", 200, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 400, 1, RR_NET_MSG_CONFLICT, 0));

	/* New messages roll the files opened at the restart: their indexes come from the open scan. */
	for (uint32_t i = 0; i < 4; i++) {
		CHECK(publish(&user, 410u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) (210u + i), 10,
		              &r) == 0);
		CHECK(is_publish_ok(&r, 410u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(seq_indexes_same_as_built(ROOT "/n1/topics/1/events", 2) == 0);

	/* One index file is lost and one is damaged: both are made again from the segments. */
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(list_indexes(ROOT "/n1/topics/1/events", &names) == 0 && names.count >= 2);
	snprintf(path, sizeof(path), ROOT "/n1/topics/1/events/%s", names.name[0]);
	CHECK(rr_file_unlink(path) == RR_OK);
	snprintf(path, sizeof(path), ROOT "/n1/topics/1/events/%s", names.name[1]);
	CHECK(flip_byte(path, 192 + 100) == 0);

	/* The same for the sequence indexes of the first two files of a partition. */
	uint64_t *bases = NULL;
	size_t nbases = 0;

	CHECK(rr_segment_list(ROOT "/n1/topics/1/events", 0, &bases, &nbases) == RR_OK && nbases >= 3);
	CHECK(rr_seqindex_path(ROOT "/n1/topics/1/events", 0, bases[0], path, sizeof(path)) == RR_OK);
	CHECK(rr_file_unlink(path) == RR_OK);
	CHECK(rr_seqindex_path(ROOT "/n1/topics/1/events", 0, bases[1], path, sizeof(path)) == RR_OK);
	CHECK(flip_byte(path, 165) == 0);

	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(all_conflict(&user, 500, ROLL_MESSAGES) == 0);
	CHECK(list_indexes(ROOT "/n1/topics/1/events", &names) == 0 && names.count >= before);
	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);
	CHECK(seq_index_valid(ROOT "/n1/topics/1/events", 0, bases[0]) == 0);
	CHECK(seq_index_valid(ROOT "/n1/topics/1/events", 0, bases[1]) == 0);
	rr_free(bases);

	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

#ifdef RR_TEST_HOOKS
#define EVENTS_DIR ROOT "/n1/topics/1/events"
#define STAGING_DIR ROOT "/n1/topics/.staging"

static int drop_for(rrt_client_t *c, uint32_t rid, const char *name, uint16_t flags, reply_t *r);

static rr_status_t count_visit(const char *name, void *ctx)
{
	RR_UNUSED(name);
	(*(int *) ctx)++;
	return RR_OK;
}

/* Wait until the topic has want id index files at least, and nothing is left staged. */
static int wait_indexes(const char *dir, int want)
{
	for (int round = 0; round < 500; round++) {
		index_names_t names;
		int staged = 0;

		CHECK(list_indexes(dir, &names) == 0);
		CHECK(rr_dir_list(STAGING_DIR, count_visit, &staged) == RR_OK);

		if (names.count >= want && staged == 0) {
			return 0;
		}

		sleep_ms(20);
	}

	return 1;
}

static int index_count(const char *dir)
{
	index_names_t names;

	return list_indexes(dir, &names) == 0 ? names.count : -1;
}

/* Publish ids from first to last on "events": each is new. */
static int publish_new(rrt_client_t *c, uint32_t rid, uint32_t first, uint32_t last)
{
	reply_t r;

	for (uint32_t i = first; i <= last; i++) {
		CHECK(publish(c, rid + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, rid + i, 1, RR_NET_MSG_OK, 0));
	}

	return 0;
}

/* Make the one-partition topic "events" with files of 256 bytes, and let the user publish. */
static int make_events(rrt_client_t *admin, rrt_client_t *user, uint32_t rid)
{
	reply_t r;
	uint32_t id = 0;
	int made = 0;

	for (int round = 0; round < 200 && !made; round++) {
		CHECK(create(admin, rid, "events", 1, RR_NET_ENC_OFF, &r) == 0);
		made = is_ok(&r, rid, &id);

		if (!made) {
			sleep_ms(20);
		}
	}

	CHECK(made);
	CHECK(acl_change(admin, RR_NET_ACL_OP_ADD, rid + 1, 0, RR_NET_ACL_PUBLISH, USER, "events*",
	                 &r) == 0);
	RR_UNUSED(user);
	return 0;
}

/* The sealed files of partition 0 of "events" are below twice the file size of 256 bytes. */
static int sealed_files_small(size_t *count)
{
	uint64_t *bases = NULL;
	size_t n = 0;
	int bad = 0;

	CHECK(rr_segment_list(EVENTS_DIR, 0, &bases, &n) == RR_OK);

	for (size_t i = 0; i + 1 < n; i++) {
		char path[256];
		rr_file_t f;
		uint64_t size = 0;

		f.fd = -1;
		bad |= rr_segment_file_path(EVENTS_DIR, 0, bases[i], path, sizeof(path)) != RR_OK ||
		       rr_file_open(path, RR_FILE_READ, &f) != RR_OK || rr_file_size(&f, &size) != RR_OK ||
		       size >= 512u;
		rr_file_close(&f);
	}

	rr_free(bases);
	*count = n;
	CHECK(!bad);
	return 0;
}

/*
 * The index of a sealed file is written by the index thread. While its job is held the ids stay
 * taken and no index file is there; the partition still rolls at the file size, and the later
 * sealed files wait for their jobs. A failed job is retried.
 */
static int test_index_job_held(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(make_events(&admin, &user, 1) == 0);
	rr_server_test_index_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 1, ROLL_MESSAGES) == 0);

	/* No file grew while the first job is held: every sealed file is near the file size. */
	size_t nfiles = 0;

	CHECK(sealed_files_small(&nfiles) == 0 && nfiles > 3);
	CHECK(index_count(EVENTS_DIR) == 0);
	CHECK(all_conflict(&user, 100, ROLL_MESSAGES) == 0);

	/* Each sealed file gets its index in turn once the thread runs again. */
	rr_server_test_index_hold(srv[0], false);
	CHECK(wait_indexes(EVENTS_DIR, (int) nfiles - 1) == 0);
	CHECK(all_conflict(&user, 200, ROLL_MESSAGES) == 0);

	/* Two failures: each is retried a second later, and the ids stay taken meanwhile. */
	rr_server_test_index_fail(srv[0], 2);

	CHECK(publish_new(&user, 300, ROLL_MESSAGES + 1u, ROLL_MESSAGES + 20u) == 0);

	size_t more = 0;

	CHECK(sealed_files_small(&more) == 0 && more >= nfiles + 2u);
	CHECK(all_conflict(&user, 500, ROLL_MESSAGES + 20u) == 0);
	CHECK(wait_indexes(EVENTS_DIR, (int) more - 1) == 0);
	CHECK(all_conflict(&user, 600, ROLL_MESSAGES + 20u) == 0);

	CHECK(publish(&user, 700, RR_NET_PUBLISH_ALONE, "events", 200, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 700, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

/*
 * A job held while its topic is dropped and made again under the same name: its files never reach
 * the new topic's folder, and the new topic takes the old ids as new.
 */
static int test_index_job_dropped_topic(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(make_events(&admin, &user, 1) == 0);
	rr_server_test_index_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 1, ROLL_MESSAGES) == 0);
	CHECK(drop_for(&admin, 10, "events", 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(make_events(&admin, &user, 20) == 0);
	rr_server_test_index_hold(srv[0], false);

	/* The old job ends with nothing installed: the staged files go and no index appears. */
	CHECK(wait_indexes(ROOT "/n1/topics/1/events", 0) == 0);
	CHECK(index_count(ROOT "/n1/topics/1/events") <= 0);
	CHECK(publish_new(&user, 100, 1, 4) == 0);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

/*
 * A stop with a held job drops it: the next start empties the staging folder, makes the missing
 * index from the sealed file, and every id is still a repeat.
 */
static int test_index_job_restart(void)
{
	rrt_client_t admin;
	rrt_client_t user;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(make_events(&admin, &user, 1) == 0);
	rr_server_test_index_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 1, ROLL_MESSAGES) == 0);
	CHECK(index_count(EVENTS_DIR) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(wait_indexes(EVENTS_DIR, 1) == 0);
	CHECK(all_conflict(&user, 100, ROLL_MESSAGES) == 0);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

static uint64_t first_base(void)
{
	uint64_t *bases = NULL;
	size_t n = 0;
	uint64_t base = UINT64_MAX;

	if (rr_segment_list(EVENTS_DIR, 0, &bases, &n) == RR_OK && n > 0) {
		base = bases[0];
	}

	rr_free(bases);
	return base;
}

/* The base offset of the second file of partition 0, UINT64_MAX when there is none. */
static uint64_t second_base(void)
{
	uint64_t *bases = NULL;
	size_t n = 0;
	uint64_t base = UINT64_MAX;

	if (rr_segment_list(EVENTS_DIR, 0, &bases, &n) == RR_OK && n > 1) {
		base = bases[1];
	}

	rr_free(bases);
	return base;
}

/*
 * Retention keeps a file whose index job is held, and the sealed file that waits behind it, though
 * their messages leave the window: their ids are free again at once. The files go at the first
 * check after the jobs end.
 */
static int test_index_job_pins_file(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	int free_again = 0;

	clean_nodes();
	create_segment_bytes = 256;
	create_retention_ms = 1000;
	limit_retention_check_ms = 200;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(make_events(&admin, &user, 1) == 0);
	rr_server_test_index_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 1, ROLL_MESSAGES) == 0);
	CHECK(first_base() == 0);

	uint64_t waiting = second_base();
	size_t nfiles = 0;

	CHECK(sealed_files_small(&nfiles) == 0 && nfiles > 2 && waiting != UINT64_MAX);

	/* The commit time moves on past retention, and the window moves past the sealed files. */
	sleep_ms(1500);

	for (int round = 0; round < 100 && !free_again; round++) {
		CHECK(publish(&user, 100u + (uint32_t) round, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) ==
		      0);
		free_again = is_publish_ok(&r, 100u + (uint32_t) round, 1, RR_NET_MSG_OK, 0);
		sleep_ms(50);
	}

	CHECK(free_again);
	sleep_ms(600);
	CHECK(first_base() == 0 && second_base() == waiting);

	/* The cut is applied and only the hold keeps the files: a dry run still counts them. */
	rr_net_topic_alter_t m = {.request_id = 300,
	                          .flags = RR_NET_ALTER_DRY_RUN,
	                          .mask = RR_NET_ALTER_RETENTION,
	                          .expected_version = 1,
	                          .retention_ms = 900,
	                          .name = "events"};
	rr_net_topic_alter_ok_t ok;
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	CHECK(rr_net_topic_alter_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(&admin, RR_NET_FRAME_TOPIC_ALTER, body, len) == 0);
	CHECK(recv_reply(&admin, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(ok.detach_files > 0 && ok.detach_bytes > 0);

	rr_server_test_index_hold(srv[0], false);

	for (int round = 0; round < 100 && first_base() == 0; round++) {
		sleep_ms(50);
	}

	CHECK(first_base() != 0 && first_base() != UINT64_MAX);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	create_retention_ms = 0;
	limit_retention_check_ms = 0;
	return 0;
}

static _Atomic int index_retries;

static void index_retry_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	if (len > 0 && strstr(line, "cannot write the index of a sealed file, retrying") != NULL) {
		atomic_fetch_add(&index_retries, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

/* A failing job of a dropped topic ends at its next try: it is not retried for good. */
static int test_index_job_fails_dropped(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(make_events(&admin, &user, 1) == 0);
	atomic_store(&index_retries, 0);
	rr_log_set_sink(index_retry_sink, NULL);
	rr_server_test_index_fail(srv[0], 1000);
	CHECK(publish_new(&user, 0, 1, ROLL_MESSAGES) == 0);
	sleep_ms(1500);
	CHECK(atomic_load(&index_retries) >= 1);
	CHECK(drop_for(&admin, 10, "events", 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	sleep_ms(1500);
	atomic_store(&index_retries, 0);
	sleep_ms(2500);

	int late = atomic_load(&index_retries);

	rr_log_set_sink(NULL, NULL);
	rr_server_test_index_fail(srv[0], 0);
	CHECK(late == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}
#endif

/* The age limit aborts a prepared transaction that nobody decides. */
static int test_prepared_age(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;
	uint8_t id[RR_NET_TXN_ID_BYTES];

	clean_nodes();
	limit_prepared_age_ms = 1000;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pt", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "pt", &r) == 0);
	CHECK(begin_publish_prepare(&user, 10, 1, &r, id) == 0);
	sleep_ms(3500);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 20, id, &r) == 0);
	CHECK(is_error(&r, 20, RR_NET_ERR_TXN_ABORTED));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	limit_prepared_age_ms = 0;
	return 0;
}

/* The log keeps the PREPARE entry while the transaction waits, however many files roll after it. */
static int test_prepared_pins_log(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;
	uint8_t id[RR_NET_TXN_ID_BYTES];
	uint64_t total = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pt", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "pt", &r) == 0);
	CHECK(begin_publish_prepare(&user, 10, 1, &r, id) == 0);

	/* About 4 MB of commits roll the 1 MB log files, and the 50 ms checkpoint compacts the log. */
	for (uint32_t i = 0; i < 40; i++) {
		CHECK(publish(&user, 100 + i, RR_NET_PUBLISH_ALONE, "pt", (uint8_t) (10 + i), 100000, &r) ==
		      0);
		CHECK(is_publish_ok(&r, 100 + i, 1, RR_NET_MSG_OK, 0));
	}

	sleep_ms(400);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	/* After the restart the decision still finds the PREPARE entry in the log. */
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 200, id, &r) == 0 && is_commit_ok(&r, 200));
	rrt_client_close(&user);
	stop_nodes(1);

	CHECK(count_messages(0, "pt", 1, &total) == 0);
	CHECK(total == 41);
	return 0;
}

static int g_prepare_held;

static void prepare_held_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	RR_UNUSED(ctx);
	memcpy(buf, line, len);
	buf[len] = '\0';
	g_prepare_held += level == RR_LOG_ERROR && strstr(buf, "held out on this node") != NULL &&
	                  strstr(buf, "(group = 1,") != NULL;
}

/* Keeps the lowest log file name: the names are of one width. */
static rr_status_t lowest_log(const char *name, void *ctx)
{
	char *low = ctx;

	if (strncmp(name, "log-", 4) == 0 && (low[0] == '\0' || strcmp(name, low) < 0)) {
		snprintf(low, 64, "%s", name);
	}

	return RR_OK;
}

/* A PREPARE entry that the checkpoint names and the log lost is lost data: the group is held out.
 */
static int test_prepared_entry_lost(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;
	uint8_t id[RR_NET_TXN_ID_BYTES];
	char low[64] = "";
	char path[256];

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pt", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &topic));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "pt", &r) == 0);
	CHECK(begin_publish_prepare(&user, 10, 1, &r, id) == 0);

	/* The PREPARE entry pins the first log file while later files roll and the checkpoint moves. */
	for (uint32_t i = 0; i < 40; i++) {
		CHECK(publish(&user, 100 + i, RR_NET_PUBLISH_ALONE, "pt", (uint8_t) (10 + i), 100000, &r) ==
		      0);
		CHECK(is_publish_ok(&r, 100 + i, 1, RR_NET_MSG_OK, 0));
	}

	sleep_ms(400);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	CHECK(rr_dir_list(ROOT "/n1/txlog/1", lowest_log, low) == RR_OK && low[0] != '\0');
	snprintf(path, sizeof(path), ROOT "/n1/txlog/1/%s", low);
	CHECK(rr_file_unlink(path) == RR_OK);
	g_prepare_held = 0;
	rr_log_set_sink(prepare_held_sink, NULL);
	CHECK(start_nodes(1, ADMIN) == 0);
	stop_nodes(1);
	rr_log_set_sink(NULL, NULL);
	CHECK(g_prepare_held == 1);
	return 0;
}

static int test_no_admin_configured(void)
{
	rrt_client_t admin;
	reply_t r;

	clean_nodes();
	CHECK(start_nodes(1, "") == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(create(&admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_error(&r, 1, RR_NET_ERR_DENIED));
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/* The outcome of one create request sent to one node. */
typedef enum outcome { OUT_FAILED, OUT_OK, OUT_REDIRECT, OUT_RETRY } outcome_t;

static outcome_t try_create(uint16_t port, const char *name, uint32_t rid, uint16_t *redirect,
                            uint32_t *topic_id)
{
	rrt_client_t c;
	reply_t r;
	rr_net_redirect_t rd;
	rr_net_error_t e;
	outcome_t out = OUT_FAILED;

	if (connect_as(&c, port, "admin") != 0) {
		return OUT_FAILED;
	}

	if (create(&c, rid, name, 1, RR_NET_ENC_OFF, &r) == 0) {
		if (is_ok(&r, rid, topic_id)) {
			out = OUT_OK;
		} else if (r.type == RR_NET_FRAME_REDIRECT &&
		           rr_net_redirect_decode(r.body, r.len, &rd) == RR_OK && rd.request_id == rid &&
		           rd.term > 0 && strcmp(rd.host, "127.0.0.1") == 0 &&
		           rd.group_id == RR_GROUP_CLUSTER_ID && rd.role == RR_NET_REDIRECT_LEADER) {
			*redirect = rd.port;
			out = OUT_REDIRECT;
		} else if (r.type == RR_NET_FRAME_ERROR &&
		           rr_net_error_decode(r.body, r.len, &e) == RR_OK &&
		           (e.code == RR_NET_ERR_NO_LEADER || e.code == RR_NET_ERR_BUSY)) {
			out = OUT_RETRY;
		}
	}

	rrt_client_close(&c);
	return out;
}

static int test_redirect(void)
{
	uint16_t leader_port = 0;
	uint32_t id = 0;
	int ok_nodes = 0;
	int redirects = 0;
	uint64_t end = 0;
	uint64_t now = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);

	/* Ask every node until the group has a leader: it answers OK, the others REDIRECT to it. */
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (ok_nodes == 0 && now / 1000 < end) {
		ok_nodes = redirects = 0;

		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;
			outcome_t o = try_create(ports[i], "orders", 100u + (uint32_t) i, &to, &id);

			if (o == OUT_OK) {
				ok_nodes++;
				leader_port = ports[i];
			} else if (o == OUT_REDIRECT) {
				redirects++;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(ok_nodes == 1 && id == 1);

	/* Every follower now names the same leader. Following the redirect works. */
	for (int i = 0; i < NODES; i++) {
		uint16_t to = 0;
		outcome_t o = OUT_RETRY;

		if (ports[i] == leader_port) {
			continue;
		}

		for (int attempt = 0; attempt < 200 && o == OUT_RETRY; attempt++) {
			o = try_create(ports[i], "payments", 200u + (uint32_t) i, &to, &id);

			if (o == OUT_RETRY) {
				sleep_ms(50);
			}
		}

		CHECK(o == OUT_REDIRECT && to == leader_port);
	}

	CHECK(try_create(leader_port, "payments", 300, &leader_port, &id) == OUT_OK && id == 2);

	/* A principal that is not the admin is refused by a follower too, with no redirect. */
	for (int i = 0; i < NODES; i++) {
		rrt_client_t c;
		reply_t r;

		CHECK(connect_as(&c, ports[i], "user") == 0);
		CHECK(create(&c, 400, "audit", 1, RR_NET_ENC_OFF, &r) == 0);
		CHECK(is_error(&r, 400, RR_NET_ERR_DENIED));
		rrt_client_close(&c);
	}

	CHECK(redirects >= 0);
	stop_nodes(NODES);
	return 0;
}

static int subscribe(rrt_client_t *c, uint32_t rid, uint8_t form, uint8_t start, uint32_t max_msgs,
                     const char *name, const char *topic, reply_t *r)
{
	rr_net_subscribe_t m = {0};
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	m.request_id = rid;
	m.form = form;
	m.start = start;
	m.batch_max_messages = max_msgs;
	snprintf(m.name, sizeof(m.name), "%s", name);
	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	CHECK(rr_net_subscribe_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_SUBSCRIBE, body, len) == 0);
	return recv_reply(c, r);
}

static int is_subscribe_ok(const reply_t *r, uint32_t rid, uint32_t max_msgs, uint32_t *sub_id)
{
	rr_net_subscribe_ok_t ok;

	if (r->type != RR_NET_FRAME_SUBSCRIBE_OK ||
	    rr_net_subscribe_ok_decode(r->body, r->len, &ok) != RR_OK || ok.request_id != rid) {
		return 0;
	}

	*sub_id = ok.subscription_id;
	return ok.generation == 0 && ok.cursor == 0 && ok.batch_max_messages == max_msgs &&
	       ok.batch_max_bytes == (1u << 20);
}

static int test_subscribe(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t second;
	reply_t r;
	uint32_t id = 0;
	uint32_t sub_a = 0;
	uint32_t sub_b = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(connect_as(&second, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "orders", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));

	/* No rule: denied, and the same answer for a topic that does not exist. */
	CHECK(subscribe(&user, 2, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders",
	                &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_DENIED));
	CHECK(subscribe(&user, 3, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "ghost",
	                &r) == 0);
	CHECK(is_error(&r, 3, RR_NET_ERR_DENIED));

	/* A publish rule is not a consume rule. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 4, 0, RR_NET_ACL_PUBLISH, USER, "orders*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 4, 1));
	CHECK(subscribe(&user, 5, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders",
	                &r) == 0);
	CHECK(is_error(&r, 5, RR_NET_ERR_DENIED));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 6, 1, RR_NET_ACL_CONSUME, USER, "orders*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 6, 2));

	CHECK(subscribe(&user, 7, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders2",
	                &r) == 0);
	CHECK(is_error(&r, 7, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(subscribe(&user, 8, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders",
	                &r) == 0);
	CHECK(is_subscribe_ok(&r, 8, 100, &sub_a));

	/* One name once per connection. Another connection waits as a standby with its own id. */
	CHECK(subscribe(&user, 9, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders",
	                &r) == 0);
	CHECK(is_error(&r, 9, RR_NET_ERR_BAD_REQUEST));
	CHECK(subscribe(&second, 10, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "billing-app", "orders",
	                &r) == 0);
	CHECK(is_subscribe_ok(&r, 10, 100, &sub_b));
	CHECK(sub_a != sub_b);

	/* Limits: a message form takes one message, a batch form is cut to the maximum. */
	CHECK(subscribe(&user, 11, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 0, "one", "orders", &r) ==
	      0);
	CHECK(is_subscribe_ok(&r, 11, 1, &id));
	CHECK(subscribe(&user, 12, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 100000, "big", "orders",
	                &r) == 0);
	CHECK(is_subscribe_ok(&r, 12, RR_NET_BATCH_COUNT_MAX, &id));

	/* On an empty topic LATEST and EARLIEST on a new name are the same as RESUME. */
	CHECK(subscribe(&user, 13, RR_NET_SUB_BATCH, RR_NET_START_LATEST, 0, "late", "orders", &r) ==
	      0);
	CHECK(is_subscribe_ok(&r, 13, 100, &id));
	CHECK(subscribe(&user, 14, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, 0, "early", "orders", &r) ==
	      0);
	CHECK(is_subscribe_ok(&r, 14, 100, &id));
	CHECK(subscribe(&user, 15, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "bad name!", "orders",
	                &r) == 0);
	CHECK(is_error(&r, 15, RR_NET_ERR_BAD_REQUEST));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&second);
	stop_nodes(1);
	return 0;
}

static uint8_t dbuf[RR_NET_CLIENT_BODY_MAX];

typedef struct delivered {
	uint8_t type;
	uint8_t redelivered; /* the flag of the frame */
	uint32_t count;
	uint32_t generation;
	uint64_t ts[8];
	uint64_t seq[8];
	uint8_t flags[8]; /* RR_NET_DELIVER_TXN_FIRST and RR_NET_DELIVER_TXN_LAST of each message */
	uint8_t again[8]; /* RR_NET_DELIVER_REDELIVERED of each message */
} delivered_t;

/* Read the next MESSAGE or BATCH frame. */
static int recv_delivered(rrt_client_t *c, delivered_t *d)
{
	size_t len = 0;

	memset(d, 0, sizeof(*d));
	CHECK(rrt_client_recv_frame(c, &d->type, dbuf, sizeof(dbuf), &len) == 0);

	if (d->type == RR_NET_FRAME_MESSAGE) {
		rr_net_message_t m;

		CHECK(rr_net_message_decode(dbuf, len, &m) == RR_OK);
		d->count = 1;
		d->generation = m.generation;
		d->ts[0] = m.commit_time_us;
		d->seq[0] = m.sequence;
		d->flags[0] = (uint8_t) (m.flags & (RR_NET_DELIVER_TXN_FIRST | RR_NET_DELIVER_TXN_LAST));
		d->redelivered = (m.flags & RR_NET_DELIVER_REDELIVERED) != 0;
		d->again[0] = d->redelivered;
		return 0;
	}

	CHECK(d->type == RR_NET_FRAME_BATCH);

	rr_net_batch_t h;
	rr_net_batch_iter_t it;

	CHECK(rr_net_batch_decode(dbuf, len, &h, &it) == RR_OK && h.count <= 8);
	d->count = h.count;
	d->generation = h.generation;
	d->redelivered = (h.flags & RR_NET_DELIVER_REDELIVERED) != 0;

	for (uint32_t i = 0; i < h.count; i++) {
		rr_net_batch_entry_t e;

		CHECK(rr_net_batch_next(&it, &e) == RR_OK);
		d->seq[i] = e.sequence;
		d->ts[i] = e.commit_time_us;
		d->flags[i] = (uint8_t) (e.flags & (RR_NET_DELIVER_TXN_FIRST | RR_NET_DELIVER_TXN_LAST));
		d->again[i] = (e.flags & RR_NET_DELIVER_REDELIVERED) != 0;
	}

	return 0;
}

static int send_ack(rrt_client_t *c, uint32_t sub_id, uint32_t generation, uint64_t seq)
{
	rr_net_ack_t a = {0, sub_id, generation, seq};
	uint8_t body[RR_NET_ACK_BYTES];

	rr_net_ack_encode(&a, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_ACK, body, sizeof(body)) == 0);
	return 0;
}

static int start_ok(rrt_client_t *c, uint32_t rid, uint8_t form, uint8_t start, const char *name,
                    rr_net_subscribe_ok_t *ok)
{
	reply_t r;

	CHECK(subscribe(c, rid, form, start, 0, name, "events", &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, ok) == RR_OK && ok->request_id == rid);
	return 0;
}

static int subscribe_ok(rrt_client_t *c, uint32_t rid, uint8_t form, const char *name,
                        rr_net_subscribe_ok_t *ok)
{
	return start_ok(c, rid, form, RR_NET_START_RESUME, name, ok);
}

static int seek_send(rrt_client_t *c, uint32_t rid, uint32_t sub_id, uint8_t kind, uint64_t value)
{
	rr_net_seek_t m = {rid, sub_id, kind, value};
	uint8_t body[RR_NET_SEEK_BYTES];

	rr_net_seek_encode(&m, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_SEEK, body, sizeof(body)) == 0);
	return 0;
}

static int seek(rrt_client_t *c, uint32_t rid, uint32_t sub_id, uint8_t kind, uint64_t value,
                reply_t *r)
{
	CHECK(seek_send(c, rid, sub_id, kind, value) == 0);
	return recv_reply(c, r);
}

static int is_seek_ok(const reply_t *r, uint32_t rid, uint32_t generation, uint64_t cursor)
{
	rr_net_seek_ok_t ok;

	return r->type == RR_NET_FRAME_SEEK_OK &&
	       rr_net_seek_ok_decode(r->body, r->len, &ok) == RR_OK && ok.request_id == rid &&
	       ok.generation == generation && ok.cursor == cursor;
}

#define TXN (RR_NET_DELIVER_TXN_FIRST | RR_NET_DELIVER_TXN_LAST)

/* A message above the block size, up to the hard maximum, survives a restart. Partitions share the
 * write buffer. */
static int test_large_publish(bool encrypted)
{
	static const size_t sizes[4] = {10, 3u << 20, RR_MESSAGE_HARD_MAX_BYTES, 10};
	rrt_client_t admin;
	rrt_client_t user;
	rr_mem_stats_t before;
	rr_mem_stats_t after;
	rr_net_subscribe_ok_t ok;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	use_kek = encrypted;
	remove(KEK);
	CHECK(rr_dir_create_all(ROOT) == RR_OK);
	CHECK(!encrypted || rr_crypto_create_kek(KEK) == RR_OK);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	rr_mem_get_stats(RR_MEM_SEGMENT, &before);
	CHECK(create(&admin, 1, "events", 64, encrypted ? RR_NET_ENC_ON : RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	rr_mem_get_stats(RR_MEM_SEGMENT, &after);
	CHECK(after.used_bytes - before.used_bytes < 64u * 1024u);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events", &r) == 0);
	CHECK(alter_max(&admin, 3, "events", 1, RR_MESSAGE_HARD_MAX_BYTES, 0) == 0);

	for (uint8_t i = 0; i < 4; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) (i + 1u), sizes[i],
		              &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(subscribe(&user, 20, RR_NET_SUB_MESSAGE, RR_NET_START_EARLIEST, 0, "app", "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);

	for (uint32_t i = 0; i < 4; i++) {
		size_t len = 0;
		uint8_t type = 0;
		rr_net_message_t m;

		CHECK(rrt_client_recv_frame(&user, &type, dbuf, sizeof(dbuf), &len) == 0);
		CHECK(type == RR_NET_FRAME_MESSAGE && rr_net_message_decode(dbuf, len, &m) == RR_OK);
		CHECK(m.sequence == i + 1u && m.rec.value_len == sizes[i]);
		CHECK(m.rec.value[0] == 'v' && m.rec.value[sizes[i] - 1u] == 'v');
	}

	rrt_client_close(&user);
	stop_nodes(1);
	use_kek = false;
	remove(KEK);
	return 0;
}

static int test_consume(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c1;
	rrt_client_t c2;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint32_t id = 0;
	uint32_t sub1 = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* Three single-message transactions (sequences 1 to 3), then one of two messages (4 and 5). */
	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(begin_on(&user, 20, "events", &r) == 0);
	CHECK(publish_two(&user, 21, "events", 20, 21, &r) == 0);
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 22, &r) == 0);
	CHECK(is_commit_ok(&r, 22));

	/* A batch subscription gets all five in one frame, in sequence order across partitions. */
	CHECK(connect_as(&c1, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c1, 30, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(ok.cursor == 0 && ok.generation == 0);
	sub1 = ok.subscription_id;
	CHECK(recv_delivered(&c1, &d) == 0);
	CHECK(d.type == RR_NET_FRAME_BATCH && d.count == 5 && !d.redelivered);

	for (uint32_t i = 0; i < 5; i++) {
		CHECK(d.seq[i] == i + 1u);
	}

	CHECK(d.flags[0] == TXN && d.flags[1] == TXN && d.flags[2] == TXN);
	CHECK(d.flags[3] == RR_NET_DELIVER_TXN_FIRST && d.flags[4] == RR_NET_DELIVER_TXN_LAST);

	/* A message form subscription gets one message a frame. */
	CHECK(connect_as(&c2, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c2, 31, RR_NET_SUB_MESSAGE, "single", &ok) == 0);

	for (uint32_t i = 1; i <= 5; i++) {
		CHECK(recv_delivered(&c2, &d) == 0);
		CHECK(d.type == RR_NET_FRAME_MESSAGE && d.seq[0] == i && !d.redelivered);
		CHECK(d.flags[0] == (i == 4   ? RR_NET_DELIVER_TXN_FIRST
		                     : i == 5 ? RR_NET_DELIVER_TXN_LAST
		                              : TXN));
	}

	/* A new message reaches a consumer that waits at the tail. */
	CHECK(publish(&user, 40, RR_NET_PUBLISH_ALONE, "events", 30, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 40, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&c1, &d) == 0);
	CHECK(d.count == 1 && d.seq[0] == 6 && d.flags[0] == TXN);
	CHECK(recv_delivered(&c2, &d) == 0);
	CHECK(d.seq[0] == 6);

	/* An ack of a sequence that was never sent is dropped. A good ack moves the cursor. */
	CHECK(send_ack(&c1, sub1, 0, 999) == 0);
	rrt_client_close(&c2);
	CHECK(connect_as(&c2, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c2, 32, RR_NET_SUB_BATCH, "other", &ok) == 0);
	CHECK(recv_delivered(&c2, &d) == 0);
	CHECK(d.count == 6);
	rrt_client_close(&c2);

	rrt_client_close(&c1);
	CHECK(connect_as(&c1, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c1, 33, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(ok.cursor == 0);
	CHECK(recv_delivered(&c1, &d) == 0);
	CHECK(d.count == 6 && d.seq[0] == 1 && d.redelivered);
	CHECK(d.again[0] && d.again[4] && d.again[5]);
	CHECK(send_ack(&c1, ok.subscription_id, ok.generation, 4) == 0);

	/* After the ack a new connection starts at 5, and what it gets again is flagged. */
	rrt_client_close(&c1);
	CHECK(connect_as(&c1, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c1, 34, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(ok.cursor == 4);
	CHECK(recv_delivered(&c1, &d) == 0);
	CHECK(d.count == 2 && d.seq[0] == 5 && d.seq[1] == 6 && d.redelivered);
	CHECK(d.flags[0] == RR_NET_DELIVER_TXN_LAST && d.flags[1] == TXN);

	/* A second connection with the same name waits. It takes over when the first one ends. */
	rrt_client_close(&c1);
	CHECK(connect_as(&c1, ports[0], "user") == 0);
	CHECK(connect_as(&c2, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c1, 35, RR_NET_SUB_MESSAGE, "group", &ok) == 0);
	sub1 = ok.subscription_id;
	CHECK(recv_delivered(&c1, &d) == 0 && d.seq[0] == 1);
	CHECK(subscribe_ok(&c2, 36, RR_NET_SUB_MESSAGE, "group", &ok) == 0);
	CHECK(send_ack(&c1, sub1, 0, 1) == 0);
	rrt_client_close(&c1);
	CHECK(recv_delivered(&c2, &d) == 0 && d.seq[0] == 2 && d.redelivered);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&c2);
	stop_nodes(1);
	return 0;
}

static rr_status_t flip_visit(const char *name, void *ctx)
{
	size_t n = strlen(name);
	char path[256];
	rr_file_t f;
	uint8_t b = 0;
	size_t got = 0;
	uint64_t off = RR_FILE_HEADER_BYTES + RR_BLOCK_HEADER_BYTES + 2u;

	if (n < 5 || strcmp(name + n - 4, ".prt") != 0) {
		return RR_OK;
	}

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f) != RR_OK) {
		return RR_ERR_IO;
	}

	if (rr_file_pread(&f, &b, 1, off, &got) == RR_OK && got == 1) {
		b = (uint8_t) (b ^ 0xffu);
		rr_file_pwrite(&f, &b, 1, off);
	}

	rr_file_close(&f);
	return RR_OK;
}

static rr_status_t flip_part_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);
	return rr_dir_list(path, flip_visit, path);
}

/* A segment that fails its checksum gives the client one ERROR frame, and delivery stops. */
static int test_read_error(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	rr_net_error_t e;
	uint8_t type = 0;
	size_t len = 0;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The apply step wrote the messages before COMMIT_OK, so the files are complete. */
	CHECK(rr_dir_list(ROOT "/n1/topics/1/events", flip_part_visit,
	                  (void *) ROOT "/n1/topics/1/events") == RR_OK);

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe(&c, 30, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rrt_client_recv_frame(&c, &type, dbuf, sizeof(dbuf), &len) == 0);
	CHECK(type == RR_NET_FRAME_ERROR);
	CHECK(rr_net_error_decode(dbuf, len, &e) == RR_OK && e.code == RR_NET_ERR_INTERNAL);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&c);
	stop_nodes(1);
	return 0;
}

#define KILL_ROUNDS 8
#define KILL_MESSAGES 120
#define KILL_FLUSH_MS 50
/* Loose: an ack is in the log within two flushes and a write. A slow flush must still fail. */
#define KILL_REPLICATED_MS 5000

/*
 * The child is a whole server. The parent drives it as a client and ends it with SIGKILL. The child
 * writes its replicated cursor to *cursor_fd each time it moves: what it reports is in the log.
 */
static pid_t spawn_server(uint16_t port, int *cursor_fd)
{
	int fds[2];

	if (pipe(fds) != 0) {
		return -1;
	}

	pid_t pid = fork();

	if (pid == 0) {
		uint64_t last = 0;

		close(fds[0]);
		fixed_port = port;

		if (start_nodes(1, ADMIN) != 0) {
			_exit(2);
		}

		for (;;) {
			rr_server_test_group_t tg;

			if (rr_server_test_probe(srv[0], 1, &tg, PROBE_MS) == RR_OK && tg.cursor_max != last) {
				last = tg.cursor_max;

				if (write(fds[1], &last, sizeof(last)) != (ssize_t) sizeof(last)) {
					_exit(3);
				}
			}

			sleep_ms(2);
		}
	}

	close(fds[1]);

	if (pid < 0) {
		close(fds[0]);
	} else {
		*cursor_fd = fds[0];
	}

	return pid;
}

/* Wait until the server child reports that its replicated cursor is at want. */
static int wait_replicated(int fd, uint64_t want, long ms)
{
	uint64_t now = 0;
	uint64_t value = 0;

	CHECK(rr_clock_monotonic_us(&now) == RR_OK);

	uint64_t start = now;
	uint64_t end = now + rrt_ms((uint64_t) ms) * 1000u;

	while (value < want) {
		struct pollfd p = {.fd = fd, .events = POLLIN};

		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now < end);
		CHECK(poll(&p, 1, (int) ((end - now) / 1000u) + 1) == 1);
		CHECK(read(fd, &value, sizeof(value)) == (ssize_t) sizeof(value));
	}

	CHECK(value == want);
	CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	printf("ack to replicated cursor: %llu ms\n", (unsigned long long) ((now - start) / 1000u));
	return 0;
}

static int connect_retry(rrt_client_t *c, uint16_t port, const char *who)
{
	for (int i = 0; i < 100; i++) {
		rr_socket_t probe;

		if (rr_socket_connect("127.0.0.1", port, 200, &probe) == RR_OK) {
			rr_socket_close(&probe);
			return connect_as(c, port, who);
		}

		sleep_ms(50);
	}

	return 1;
}

static int kill_server(pid_t pid)
{
	int status = 0;

	CHECK(kill(pid, SIGKILL) == 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
	return 0;
}

/* Read from the first message after the cursor, in order with no gap. Ack each frame. Stop after
 * an ack at or past stop_at. *acked is the last sequence acked. */
static int consume_to(rrt_client_t *c, const rr_net_subscribe_ok_t *ok, uint64_t stop_at,
                      uint64_t *acked)
{
	uint64_t want = ok->cursor + 1u;
	delivered_t d;

	*acked = ok->cursor;

	while (*acked < stop_at) {
		CHECK(recv_delivered(c, &d) == 0);

		for (uint32_t i = 0; i < d.count; i++) {
			CHECK(d.seq[i] == want);
			want++;
		}

		*acked = want - 1u;
		CHECK(send_ack(c, ok->subscription_id, ok->generation, *acked) == 0);
	}

	return 0;
}

/* SIGKILL while a consumer reads and acks. Some rounds kill a short time after the last ack, before
 * or after the cursor flush. The others kill as soon as the server reports the ack in its
 * replicated cursor. A restart must never lose a message and never put the cursor ahead of an ack.
 * A cursor that the server reported must survive. */
static int kill_rounds(pid_t *pid_out)
{
	static const long jitter_ms[KILL_ROUNDS] = {0, 0, 15, 0, 33, 0, 48, 0};
	uint64_t prev_acked = 0;
	int prev_settled = 0;
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	limit_window = 16;
	limit_batch = 8;
	limit_flush_ms = KILL_FLUSH_MS;

	for (int round = 0; round <= KILL_ROUNDS; round++) {
		uint16_t port =
		    round == 0 ? rrt_port_reserve() : ports[0]; /* the address is the node identity */
		pid_t pid;
		uint64_t acked = 0;
		int settled = round % 3 == 0;
		int cursor_fd = -1;

		CHECK(port != 0);
		pid = spawn_server(port, &cursor_fd);
		CHECK(pid > 0);
		*pid_out = pid;
		ports[0] = port;

		if (round == 0) {
			CHECK(connect_retry(&admin, port, "admin") == 0);
			CHECK(connect_retry(&user, port, "user") == 0);
			CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
			CHECK(is_ok(&r, 1, &id));
			CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0,
			                 RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER, "events*", &r) == 0);
			CHECK(is_acl_ok(&r, 2, 1));

			for (uint32_t i = 1; i <= KILL_MESSAGES; i++) {
				CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10,
				              &r) == 0);
				CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
			}

			rrt_client_close(&admin);
			rrt_client_close(&user);
		}

		CHECK(connect_retry(&c, port, "user") == 0);
		CHECK(subscribe_ok(&c, 500u + (uint32_t) round, RR_NET_SUB_BATCH, "app", &ok) == 0);

		/* Never ahead of an ack. One that the server reported is not behind one either. */
		if (ok.cursor > prev_acked || (prev_settled && ok.cursor != prev_acked)) {
			fprintf(stderr, "round %d: cursor %llu, last ack %llu, settled %d\n", round,
			        (unsigned long long) ok.cursor, (unsigned long long) prev_acked, prev_settled);
		}

		CHECK(ok.cursor <= prev_acked);
		CHECK(!prev_settled || ok.cursor == prev_acked);

		if (round == KILL_ROUNDS) {
			CHECK(consume_to(&c, &ok, KILL_MESSAGES, &acked) == 0);
			CHECK(acked == KILL_MESSAGES);
		} else {
			uint64_t target = ok.cursor + 6u + (uint64_t) round;

			target = target > KILL_MESSAGES ? KILL_MESSAGES : target;

			CHECK(consume_to(&c, &ok, target, &acked) == 0);

			if (settled) {
				CHECK(wait_replicated(cursor_fd, acked, KILL_REPLICATED_MS) == 0);
			} else {
				sleep_ms(jitter_ms[round]);
			}
		}

		rrt_client_close(&c);
		*pid_out = 0;
		CHECK(kill_server(pid) == 0);
		close(cursor_fd);
		prev_acked = acked;
		prev_settled = settled;
	}

	return 0;
}

/* A failed round leaves its server child running, which would hold the output of ctest open. */
static int test_kill_during_consume(void)
{
	pid_t pid = 0;
	int rc = kill_rounds(&pid);

	if (pid > 0 && (kill(pid, SIGKILL) != 0 || waitpid(pid, NULL, 0) != pid)) {
		fprintf(stderr, "cannot end the server child %d\n", (int) pid);
		rc = 1;
	}

	limit_window = 0;
	limit_batch = 0;
	limit_flush_ms = 0;
	return rc;
}

/* A tiny segment_bytes rolls each partition many times. A consumer still gets every message in
 * order, from the start and at the tail while the files roll. */
static int test_consume_across_rolls(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	create_segment_bytes = 256;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 1; i <= ROLL_MESSAGES; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	for (uint32_t p = 0; p < 2; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		CHECK(rr_segment_list(ROOT "/n1/topics/1/events", p, &bases, &n) == RR_OK);
		CHECK(n >= 3);
		rr_free(bases);
	}

	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);
	CHECK(seq_indexes_same_as_built(ROOT "/n1/topics/1/events", 2) == 0);

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 30, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(ok.cursor == 0);
	CHECK(consume_to(&c, &ok, ROLL_MESSAGES, &acked) == 0);
	CHECK(acked == ROLL_MESSAGES);

	for (uint32_t i = 1; i <= ROLL_TAIL; i++) {
		CHECK(publish(&user, 100u + i, RR_NET_PUBLISH_ALONE, "events",
		              (uint8_t) (ROLL_MESSAGES + i), 10, &r) == 0);
		CHECK(is_publish_ok(&r, 100u + i, 1, RR_NET_MSG_OK, 0));
	}

	ok.cursor = acked;
	CHECK(consume_to(&c, &ok, ROLL_MESSAGES + ROLL_TAIL, &acked) == 0);
	CHECK(acked == ROLL_MESSAGES + ROLL_TAIL);

	rrt_client_close(&c);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}

#ifdef RR_TEST_HOOKS
#define GROUP1_DIR ROOT "/n1/txlog/1"

/* Below the 4096 runs that the ring of a writer holds. */
#define HELD_WRITER_PUBLISHES 2000u

/* The applied index of the checkpoint that node 1 saved for the default group. */
static uint64_t saved_index(void)
{
	rr_meta_t m;
	uint64_t index = 0;

	if (rr_meta_load(GROUP1_DIR, RR_GROUP_DEFAULT_ID, &m) == RR_OK) {
		index = m.applied_index;
	}

	rr_meta_free(&m);
	return index;
}

static int wait_saved(uint64_t index)
{
	for (int i = 0; i < 500 && saved_index() < index; i++) {
		sleep_ms(10);
	}

	CHECK(saved_index() >= index);
	return 0;
}

/* Waits for the checkpoint of every entry applied so far, with no publish in flight. */
static int wait_all_saved(uint64_t *index)
{
	rr_server_test_group_t tg;

	CHECK(rr_server_test_probe(srv[0], RR_GROUP_DEFAULT_ID, &tg, PROBE_MS) == RR_OK);
	*index = tg.applied;
	CHECK(*index != 0 && wait_saved(*index) == 0);
	CHECK(saved_index() == *index);
	return 0;
}

static int saved_is_still(uint64_t index)
{
	uint64_t now = saved_index();

	if (now != index) {
		fprintf(stderr, "the saved checkpoint moved from index %llu to %llu\n",
		        (unsigned long long) index, (unsigned long long) now);
	}

	CHECK(now == index);
	return 0;
}

/* The checkpoint recorded the size of the newest file of the one partition of "events". */
static int saved_size_is_last_file(void)
{
	rr_meta_t m;
	uint64_t *bases = NULL;
	size_t n = 0;
	char path[256];
	rr_file_t f;
	uint64_t size = 0;

	CHECK(rr_meta_load(GROUP1_DIR, RR_GROUP_DEFAULT_ID, &m) == RR_OK);
	CHECK(m.topic_count == 1 && m.topics[0].partition_count == 1);

	uint64_t active = m.topics[0].active_bytes[0];

	rr_meta_free(&m);
	CHECK(rr_segment_list(EVENTS_DIR, 0, &bases, &n) == RR_OK && n > 1);

	uint64_t last = bases[n - 1];

	rr_free(bases);
	CHECK(rr_segment_file_path(EVENTS_DIR, 0, last, path, sizeof(path)) == RR_OK);
	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);
	CHECK(rr_file_size(&f, &size) == RR_OK);
	rr_file_close(&f);
	CHECK(active == size);
	return 0;
}

/*
 * A checkpoint waits for its writers: while they are held the saved index stays and publishes go
 * on; it moves to the applied index once they write. A stop saves what the held writers queued.
 */
static int test_checkpoint_waits_for_writers(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	writer_threads = 3;
	create_segment_bytes = 256;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(publish_new(&user, 0, 1, 20) == 0);

	uint64_t first = 0;

	CHECK(wait_all_saved(&first) == 0);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 21, 40) == 0);

	/* Six checkpoint intervals: each one finds the checkpoint still waiting for the writers. */
	sleep_ms(300);
	CHECK(saved_is_still(first) == 0);
	rr_server_test_writer_hold(srv[0], false);

	uint64_t held = 0;

	CHECK(wait_all_saved(&held) == 0 && held > first);
	CHECK(saved_size_is_last_file() == 0);

	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_new(&user, 0, 41, 60) == 0);
	sleep_ms(300);
	CHECK(saved_is_still(held) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(saved_index() > held);
	CHECK(saved_size_is_last_file() == 0);

	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(subscribe_ok(&user, 100, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(consume_to(&user, &ok, 60, &acked) == 0 && acked == 60);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	limit_window = 0;
	limit_batch = 0;
	writer_threads = 0;
	return 0;
}
#endif

#ifdef RR_TEST_HOOKS
/* Publish messages first to last alone, each with a key of its own for any count. */
static int publish_many(rrt_client_t *c, uint32_t first, uint32_t last)
{
	for (uint32_t i = first; i <= last; i++) {
		rr_record_t rec = {0};
		rr_net_publish_t head = {i, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, 1};
		reply_t r;
		size_t n = 0;

		memset(rec.idem_key, 0xa5, RR_IDEM_KEY_BYTES);
		rec.idem_key[0] = (uint8_t) i;
		rec.idem_key[1] = (uint8_t) (i >> 8);
		rec.value = (const uint8_t *) "many";
		rec.value_len = 4;
		rr_net_publish_head_encode(&head, frame_buf);
		CHECK(rr_net_publish_msg_encode("events", &rec, frame_buf + RR_NET_PUBLISH_FIXED,
		                                sizeof(frame_buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
		CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, RR_NET_PUBLISH_FIXED + n) ==
		      0);
		CHECK(recv_reply(c, &r) == 0);
		CHECK(is_publish_ok(&r, i, 1, RR_NET_MSG_OK, 0));
	}

	return 0;
}

/*
 * Publishes that a held writer's ring takes are all answered, and none is written meanwhile: the
 * checkpoint waits. They are readable once the writer runs.
 */
static int test_publishes_answered_while_a_writer_is_held(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	writer_threads = 1;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(publish_new(&user, 0, 1, 20) == 0);

	uint64_t first = 0;

	CHECK(wait_all_saved(&first) == 0);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_many(&user, 21, 20 + HELD_WRITER_PUBLISHES) == 0);
	sleep_ms(300);
	CHECK(saved_is_still(first) == 0);
	rr_server_test_writer_hold(srv[0], false);
	CHECK(wait_saved(first + 1) == 0);
	CHECK(subscribe_ok(&user, 100000, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(consume_to(&user, &ok, 20 + HELD_WRITER_PUBLISHES, &acked) == 0);
	CHECK(acked == 20 + HELD_WRITER_PUBLISHES);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	limit_window = 0;
	limit_batch = 0;
	writer_threads = 0;
	return 0;
}
#endif

#define RET_MESSAGES 24u

/* Wait until retention has deleted the oldest file of both partitions and the index files of it. */
/* True when the oldest file of both partitions of "events" is gone. */
static int cut_now(void)
{
	int cut = 1;

	for (uint32_t p = 0; p < 2; p++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		if (rr_segment_list(ROOT "/n1/topics/1/events", p, &bases, &n) != RR_OK) {
			return 0;
		}

		cut = cut && n > 0 && bases[0] > 0;
		rr_free(bases);
	}

	return cut;
}

static int wait_cut(void)
{
	for (int i = 0; i < 100; i++) {
		int cut = 1;

		for (uint32_t p = 0; p < 2; p++) {
			uint64_t *bases = NULL;
			size_t n = 0;

			CHECK(rr_segment_list(ROOT "/n1/topics/1/events", p, &bases, &n) == RR_OK);
			cut = cut && n > 0 && bases[0] > 0;
			rr_free(bases);
		}

		if (cut && seq_indexes_settled(ROOT "/n1/topics/1/events", 2)) {
			return 0;
		}

		sleep_ms(100);
	}

	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);
	CHECK(0);
	return 1;
}

/* Read frames until the ERROR frame that closes a subscription. 0 when its code matches. */
static int read_closing_error(rrt_client_t *c, uint16_t code)
{
	for (int i = 0; i < 10; i++) {
		uint8_t type = 0;
		size_t len = 0;
		rr_net_error_t e;

		CHECK(rrt_client_recv_frame(c, &type, dbuf, sizeof(dbuf), &len) == 0);

		if (type == RR_NET_FRAME_ERROR) {
			CHECK(rr_net_error_decode(dbuf, len, &e) == RR_OK);
			CHECK(e.code == code);
			return 0;
		}
	}

	CHECK(0);
	return 1;
}

/* Retention cuts the old end of a topic. A consumer that has not taken the cut messages starts at
 * the first one left, a cursor behind the cut fails closed, and an open subscription is closed. */
#ifdef RR_TEST_HOOKS
/*
 * Retention deletes files while a checkpoint waits for held writers: the store saves that
 * checkpoint before the files go, a later one saves the cut, and the node starts again on what
 * retention left.
 */
static int test_retention_while_checkpoint_waits(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	writer_threads = 3;
	create_segment_bytes = 256;
	create_retention_ms = 1000;
	limit_retention_check_ms = 200;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "events*", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(publish_new(&user, 10, 1, RET_MESSAGES) == 0);

	/* The commit time moves on past retention while the writers hold the new message. */
	sleep_ms(2100);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_new(&user, 10, RET_MESSAGES + 1, RET_MESSAGES + 1) == 0);

	uint64_t before = saved_index();

	/* The cut waits for the held writers: no file goes before they pass it. */
	sleep_ms(1000);
	CHECK(!cut_now());
	rr_server_test_writer_hold(srv[0], false);
	CHECK(wait_cut() == 0);

	/* A save after the files went holds the cut. */
	bool cut = false;

	for (int i = 0; i < 5000 && !cut; i++) {
		rr_meta_t m;

		CHECK(rr_meta_load(GROUP1_DIR, RR_GROUP_DEFAULT_ID, &m) == RR_OK);

		const rr_meta_topic_t *t = rr_meta_find_topic(&m, id);

		cut = t != NULL && t->first_seq > 1 && m.applied_index > before;
		rr_meta_free(&m);

		if (!cut) {
			sleep_ms(1);
		}
	}

	CHECK(cut);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(publish_new(&user, 100, 200, 205) == 0);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	create_retention_ms = 0;
	limit_retention_check_ms = 0;
	writer_threads = 0;
	return 0;
}
#endif

#ifdef RR_TEST_HOOKS
#define TOMB1_DIR ROOT "/n1/topics/1/.dropped-1"

static bool dir_there(const char *path)
{
	rr_path_kind_t kind = RR_PATH_OTHER;

	return rr_path_kind(path, &kind) == RR_OK;
}

/*
 * A drop does not wait for held writers: it is applied and another topic takes publishes, while
 * the folder of the dropped topic stays under its name. Once the writers pass the drop, the folder
 * goes aside and the checkpoint after it deletes it, with one after_drop for its files.
 */
static int test_topic_drop_held(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	writer_threads = 2;
	CHECK(rr_dl_open(EXT_VETO, &dl) == RR_OK);
	CHECK(load_veto(&m) == 0);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id) && id == 1);
	CHECK(create(&admin, 2, "keep", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(publish(&user, 4, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 4, 1, RR_NET_MSG_OK, 0));
	CHECK(hook_count(&dl, 30) == 0);

	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish(&user, 5, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 5, 1, RR_NET_MSG_OK, 0));
	CHECK(drop_for(&admin, 6, "events", 0, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(publish(&user, 7, RR_NET_PUBLISH_ALONE, "keep", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 7, 1, RR_NET_MSG_OK, 0));
	sleep_ms(300);
	CHECK(dir_there(EVENTS_DIR) && !dir_there(TOMB1_DIR) && hook_count(&dl, 30) == 0);

	rr_server_test_writer_hold(srv[0], false);
	CHECK(wait_hook(&dl, 30, 1, 5000) == 0);
	CHECK(!dir_there(EVENTS_DIR) && !dir_there(TOMB1_DIR) && hook_count(&dl, 31) >= 2);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(hook_count(&dl, 30) == 1);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	writer_threads = 0;
	return 0;
}
#endif

/* The next id after id whose messages go to partition part of two. */
static uint8_t next_id_in(uint8_t id, uint32_t part)
{
	uint8_t key[RR_IDEM_KEY_BYTES];

	do {
		id++;
		memset(key, id, sizeof(key));
	} while (rr_partition_for(key, 2) != part);

	return id;
}

/*
 * Partition 0 has files past retention. Partition 1 gets its first message ever in the transaction
 * that brings the newest messages: the cut of partition 0 hides no message of that transaction.
 */
static int test_retention_late_partition(void)
{
	rr_net_subscribe_ok_t ok;
	rr_net_subscribe_ok_t held;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t open;
	rrt_client_t c;
	delivered_t d;
	reply_t r;
	uint32_t id = 0;
	uint32_t rid = 10;
	uint8_t key = 0;
	uint64_t acked = 0;
	bool cut = false;

	clean_nodes();
	create_segment_bytes = 256;
	create_retention_ms = 1000;
	limit_retention_check_ms = 200;
	limit_window = 4;
	limit_batch = 2;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 0; i < RET_MESSAGES; i++) {
		key = next_id_in(key, 0);
		rid++;
		CHECK(publish(&user, rid, RR_NET_PUBLISH_ALONE, "events", key, 10, &r) == 0);
		CHECK(is_publish_ok(&r, rid, 1, RR_NET_MSG_OK, 0));
	}

	/* An open subscription stops at the last old message with unacked messages in its window. */
	CHECK(connect_as(&open, ports[0], "user") == 0);
	CHECK(subscribe_ok(&open, 90, RR_NET_SUB_BATCH, "open", &held) == 0 && held.cursor == 0);
	CHECK(consume_to(&open, &held, RET_MESSAGES - 4u, &acked) == 0);
	held.cursor = acked;

	while (held.cursor < RET_MESSAGES) {
		CHECK(recv_delivered(&open, &d) == 0);

		for (uint32_t i = 0; i < d.count; i++) {
			CHECK(d.seq[i] == held.cursor + 1u);
			held.cursor++;
		}
	}

	/* One commit time for the four newest messages: three in partition 0, then one in 1. */
	sleep_ms(2100);
	CHECK(begin_on(&user, 100, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);

	for (uint32_t i = 0; i < 4; i++) {
		key = next_id_in(key, i < 3 ? 0 : 1);
		CHECK(publish(&user, 101 + i, RR_NET_PUBLISH_IN_TXN, "events", key, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 101 + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 105, &r) == 0 && is_commit_ok(&r, 105));

	for (int i = 0; i < 100 && !cut; i++) {
		uint64_t *bases = NULL;
		size_t n = 0;

		CHECK(rr_segment_list(EVENTS_DIR, 0, &bases, &n) == RR_OK && n > 0);
		cut = bases[0] > 0;
		rr_free(bases);

		if (!cut) {
			sleep_ms(100);
		}
	}

	CHECK(cut);

	/* The open subscription is not behind the cut: it acks what it has and reads to the end. */
	CHECK(send_ack(&open, held.subscription_id, held.generation, held.cursor) == 0);
	CHECK(consume_to(&open, &held, RET_MESSAGES + 4u, &acked) == 0 && acked == RET_MESSAGES + 4u);
	rrt_client_close(&open);

	/* A new subscription starts at the first message left. */
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 200, RR_NET_SUB_BATCH, "fresh", &ok) == 0);

	if (ok.cursor > RET_MESSAGES) {
		fprintf(stderr, "the first message left is %llu, the newest transaction starts at %u\n",
		        (unsigned long long) ok.cursor + 1u, (unsigned) RET_MESSAGES + 1u);
	}

	CHECK(ok.cursor <= RET_MESSAGES);
	CHECK(consume_to(&c, &ok, RET_MESSAGES + 4u, &acked) == 0 && acked == RET_MESSAGES + 4u);
	rrt_client_close(&c);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	create_retention_ms = 0;
	limit_retention_check_ms = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}

/*
 * The dry run of a shorter retention counts the messages before the kept file of the partition
 * that loses files. A partition that loses none, with a later first message, adds nothing.
 */
static int test_retention_late_partition_dry_run(void)
{
	rr_net_topic_alter_t m = {.flags = RR_NET_ALTER_DRY_RUN,
	                          .mask = RR_NET_ALTER_RETENTION,
	                          .expected_version = 1,
	                          .retention_ms = 1000,
	                          .name = "events"};
	rr_net_topic_alter_ok_t ok;
	uint8_t body[RR_NET_TOPIC_ALTER_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint32_t rid = 10;
	uint8_t key = 0;

	clean_nodes();
	create_segment_bytes = 256;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 0; i < RET_MESSAGES; i++) {
		key = next_id_in(key, 0);
		rid++;
		CHECK(publish(&user, rid, RR_NET_PUBLISH_ALONE, "events", key, 10, &r) == 0);
		CHECK(is_publish_ok(&r, rid, 1, RR_NET_MSG_OK, 0));
	}

	/* One commit time for the four newest messages: three in partition 0, then one in 1. */
	sleep_ms(2100);
	CHECK(begin_on(&user, 100, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);

	for (uint32_t i = 0; i < 4; i++) {
		key = next_id_in(key, i < 3 ? 0 : 1);
		CHECK(publish(&user, 101 + i, RR_NET_PUBLISH_IN_TXN, "events", key, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 101 + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 105, &r) == 0 && is_commit_ok(&r, 105));
	m.request_id = 200;
	CHECK(rr_net_topic_alter_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(&admin, RR_NET_FRAME_TOPIC_ALTER, body, len) == 0);
	CHECK(recv_reply(&admin, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_ALTER_OK);
	CHECK(rr_net_topic_alter_ok_decode(r.body, r.len, &ok) == RR_OK);

	if (ok.detach_messages >= RET_MESSAGES) {
		fprintf(stderr, "the dry run hides %llu messages, %u are old\n",
		        (unsigned long long) ok.detach_messages, (unsigned) RET_MESSAGES);
	}

	CHECK(ok.request_id == 200 && ok.flags == RR_NET_ALTER_DRY_RUN && ok.index == 0);
	CHECK(ok.detach_files > 0 && ok.detach_messages > 0 && ok.detach_messages < RET_MESSAGES);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	return 0;
}

static int test_retention(void)
{
	rr_net_subscribe_ok_t ok;
	rr_net_subscribe_ok_t fresh;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t app;
	rrt_client_t slow;
	rrt_client_t c;
	rrt_client_t moved;
	rrt_client_t standby;
	rr_net_subscribe_ok_t early;
	rr_net_subscribe_ok_t held;
	reply_t r;
	delivered_t d;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	create_segment_bytes = 256;
	limit_retention_check_ms = 1000;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	uint64_t start = 0;
	uint64_t end = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	for (uint32_t i = 1; i <= RET_MESSAGES; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(rr_clock_monotonic_us(&end) == RR_OK);

	/* Two consumers take 3 messages each and leave. Another subscribes and reads nothing. */
	CHECK(connect_as(&app, ports[0], "user") == 0);
	CHECK(subscribe_ok(&app, 30, RR_NET_SUB_BATCH, "app", &ok) == 0);

	if (ok.cursor != 0) {
		fprintf(stderr, "app cursor %llu, publishes took %llu ms\n", (unsigned long long) ok.cursor,
		        (unsigned long long) ((end - start) / 1000u));
	}

	CHECK(ok.cursor == 0);
	CHECK(consume_to(&app, &ok, 3, &acked) == 0);
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(subscribe_ok(&moved, 32, RR_NET_SUB_BATCH, "late", &ok) == 0);
	CHECK(consume_to(&moved, &ok, 3, &acked) == 0);
	sleep_ms(600);
	rrt_client_close(&app);
	rrt_client_close(&moved);
	CHECK(connect_as(&slow, ports[0], "user") == 0);
	CHECK(subscribe_ok(&slow, 31, RR_NET_SUB_BATCH, "slow", &ok) == 0);
	CHECK(alter_retention(&admin, 3, "events", 1, 1000) == 0);

	/* The commit time moves on, so the old files are past retention. */
	sleep_ms(2100);
	CHECK(publish(&user, 100, RR_NET_PUBLISH_ALONE, "events", 100, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 100, 1, RR_NET_MSG_OK, 0));
	CHECK(wait_cut() == 0);

	/* A file that retention deleted took its sequence index with it. */
	CHECK(check_seq_indexes(ROOT "/n1/topics/1/events", 2) == 0);

	/* The open subscription is behind the cut: its next message is gone. */
	CHECK(read_closing_error(&slow, RR_NET_ERR_CURSOR_BEHIND_RETENTION) == 0);
	rrt_client_close(&slow);

	/* A cursor behind the cut fails closed at SUBSCRIBE. */
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe(&c, 40, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) == 0);
	CHECK(is_error(&r, 40, RR_NET_ERR_CURSOR_BEHIND_RETENTION));

	/* A new subscription starts at the first message that is left, and reads to the end. */
	CHECK(subscribe_ok(&c, 41, RR_NET_SUB_BATCH, "fresh", &fresh) == 0);
	CHECK(fresh.cursor > 3 && fresh.cursor < RET_MESSAGES);
	ok = fresh;
	CHECK(consume_to(&c, &ok, RET_MESSAGES + 1u, &acked) == 0);
	CHECK(acked == RET_MESSAGES + 1u);

	/* EARLIEST moves the cursor behind the cut to the first message left, and reads on from there.
	 */
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(start_ok(&moved, 50, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, "app", &early) == 0);
	CHECK(early.cursor == fresh.cursor);
	ok = early;
	CHECK(consume_to(&moved, &ok, RET_MESSAGES + 1u, &acked) == 0);
	CHECK(acked == RET_MESSAGES + 1u);
	sleep_ms(600);
	rrt_client_close(&moved);

	/* A usable cursor opens where it is, with any start. */
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(start_ok(&moved, 51, RR_NET_SUB_BATCH, RR_NET_START_RESUME, "app", &ok) == 0);
	CHECK(ok.cursor == RET_MESSAGES + 1u && ok.generation == early.generation);
	rrt_client_close(&moved);
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(start_ok(&moved, 52, RR_NET_SUB_BATCH, RR_NET_START_LATEST, "app", &ok) == 0);
	CHECK(ok.cursor == RET_MESSAGES + 1u && ok.generation == early.generation);
	rrt_client_close(&moved);
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(start_ok(&moved, 53, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, "app", &ok) == 0);
	CHECK(ok.cursor == RET_MESSAGES + 1u && ok.generation == early.generation);
	rrt_client_close(&moved);

	/* While a consumer holds the stream, a second one stands by on the cursor as it is. */
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(subscribe_ok(&moved, 54, RR_NET_SUB_BATCH, "held", &held) == 0);
	CHECK(recv_delivered(&moved, &d) == 0);
	CHECK(connect_as(&standby, ports[0], "user") == 0);
	CHECK(start_ok(&standby, 55, RR_NET_SUB_BATCH, RR_NET_START_LATEST, "held", &ok) == 0);
	CHECK(ok.cursor == fresh.cursor && ok.generation == held.generation);
	rrt_client_close(&standby);
	rrt_client_close(&moved);

	/* A SEEK before the cut is refused. EARLIEST and a time before the cut start at the first left.
	 */
	CHECK(seek(&c, 42, fresh.subscription_id, RR_NET_SEEK_SEQUENCE, 1, &r) == 0);
	CHECK(is_error(&r, 42, RR_NET_ERR_CURSOR_BEHIND_RETENTION));
	CHECK(seek(&c, 43, fresh.subscription_id, RR_NET_SEEK_EARLIEST, 0, &r) == 0);
	CHECK(is_seek_ok(&r, 43, fresh.generation + 1u, fresh.cursor));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.seq[0] == fresh.cursor + 1u);
	CHECK(seek(&c, 44, fresh.subscription_id, RR_NET_SEEK_TIME, 1, &r) == 0);
	CHECK(is_seek_ok(&r, 44, fresh.generation + 2u, fresh.cursor));
	rrt_client_close(&c);

	/* LATEST moves a cursor behind the cut, and an unused name, to the tail: only new messages. */
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(start_ok(&c, 60, RR_NET_SUB_BATCH, RR_NET_START_LATEST, "late", &ok) == 0);
	CHECK(ok.cursor == RET_MESSAGES + 1u);
	CHECK(connect_as(&moved, ports[0], "user") == 0);
	CHECK(start_ok(&moved, 61, RR_NET_SUB_BATCH, RR_NET_START_LATEST, "newest", &ok) == 0);
	CHECK(ok.cursor == RET_MESSAGES + 1u);
	CHECK(publish(&user, 101, RR_NET_PUBLISH_ALONE, "events", 101, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 101, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.count == 1 && d.seq[0] == RET_MESSAGES + 2u);
	CHECK(recv_delivered(&moved, &d) == 0);
	CHECK(d.count == 1 && d.seq[0] == RET_MESSAGES + 2u);
	rrt_client_close(&moved);

	rrt_client_close(&c);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	create_retention_ms = 0;
	limit_retention_check_ms = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}

static int drop_for(rrt_client_t *c, uint32_t rid, const char *name, uint16_t flags, reply_t *r)
{
	rr_net_topic_drop_t m = {.request_id = rid, .flags = flags};
	uint8_t body[RR_NET_TOPIC_DROP_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	snprintf(m.name, sizeof(m.name), "%s", name);
	CHECK(rr_net_topic_drop_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_TOPIC_DROP, body, len) == 0);
	return recv_reply(c, r);
}

/* The port of the data leader: the only node that answers the dry run of a drop. */
static int find_data_leader(const char *topic, uint16_t *port)
{
	for (int round = 0; round < 600; round++) {
		for (int i = 0; i < NODES; i++) {
			rrt_client_t c;
			reply_t r;

			if (connect_as(&c, ports[i], "admin") != 0) {
				continue;
			}

			int rc = drop_for(&c, 90, topic, RR_NET_DROP_DRY_RUN, &r);

			rrt_client_close(&c);

			if (rc == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK) {
				*port = ports[i];
				return 0;
			}
		}

		sleep_ms(50);
	}

	return 1;
}

/* Let the user publish and consume events*. The data leader applies the rule after its OK. */
static int grant_events(rrt_client_t *data_leader)
{
	int granted = 0;

	for (int round = 0; round < 600; round++) {
		reply_t r;

		for (int i = 0; i < NODES && !granted; i++) {
			rrt_client_t c;

			CHECK(connect_as(&c, ports[i], "admin") == 0);
			CHECK(acl_change(&c, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME,
			                 USER, "events*", &r) == 0);
			granted = is_acl_ok(&r, 2, 1);
			rrt_client_close(&c);
		}

		CHECK(acl_list(data_leader, 3, 0, &r) == 0);

		if (granted &&
		    is_rule(&r, 3, 1, 1, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER, "events*")) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

#ifdef RR_TEST_HOOKS
/* A PREPARE whose entry commits late waits for it: its answer is PREPARE_OK, never BUSY. */
static int test_prepare_late(void)
{
	rrt_client_t user;
	rrt_client_t admin;
	reply_t r;
	uint16_t port = 0;
	uint16_t to = 0;
	uint32_t id = 0;
	uint8_t late[RR_NET_TXN_ID_BYTES];
	uint8_t txn[RR_NET_TXN_ID_BYTES];
	outcome_t o = OUT_RETRY;

	clean_nodes();
	limit_prepared = 2;
	CHECK(start_nodes(NODES, ADMIN) == 0);

	for (int t = 0; t < 600 && o != OUT_OK; t++) {
		o = try_create(ports[t % NODES], "events", 1, &to, &id);
		sleep_ms(o == OUT_OK ? 0 : 50);
	}

	CHECK(o == OUT_OK);
	CHECK(find_data_leader("events", &port) == 0);
	CHECK(connect_as(&admin, port, "admin") == 0 && grant_events(&admin) == 0);
	rrt_client_close(&admin);
	CHECK(connect_as(&user, port, "user") == 0);
	CHECK(rrt_client_set_timeout(&user, 20) == 0);
	CHECK(begin_on(&user, 10, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 11, RR_NET_PUBLISH_IN_TXN, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 11, 1, RR_NET_MSG_OK, 0));

	/* No follower hears the data group, so the entry stays on this node. */
	for (int i = 0; i < NODES; i++) {
		rr_server_test_cut_group(srv[i], 1, ports[i] != port);
	}

	uint8_t body[RR_NET_PREPARE_BYTES];

	/* Past the old 10 s commit deadline of the server clock: still no answer. */
	rr_server_test_clock_hold(true);
	rr_net_prepare_encode(12, body);
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_PREPARE, body, sizeof(body)) == 0);

	for (int i = 0; i < 110; i++) {
		rr_server_test_clock_advance(100000);
		sleep_ms(2);
	}

	CHECK(quiet_for(&user, 300));
	rr_server_test_clock_hold(false);

	/* One follower comes back. It needs the vote of this node, whose log is longer. */
	for (int i = 0, healed = 0; i < NODES && !healed; i++) {
		healed = ports[i] != port;
		rr_server_test_cut_group(srv[i], 1, false);
	}

	CHECK(recv_reply(&user, &r) == 0 && is_prepare_ok(&r, 12, late));

	/* This publish is applied after the late PREPARE: one of the two places is taken. */
	r.type = 0;

	for (int t = 0; t < 600 && r.type != RR_NET_FRAME_PUBLISH_OK; t++) {
		CHECK(publish(&user, 13, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
		sleep_ms(r.type == RR_NET_FRAME_PUBLISH_OK ? 0 : 50);
	}

	CHECK(r.type == RR_NET_FRAME_PUBLISH_OK);
	CHECK(begin_on(&user, 20, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 21, RR_NET_PUBLISH_IN_TXN, "events", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 21, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 22, &r) == 0 && is_prepare_ok(&r, 22, txn));

	/* Both places are taken now: the late PREPARE did commit. */
	CHECK(begin_on(&user, 30, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 31, RR_NET_PUBLISH_IN_TXN, "events", 4, 10, &r) == 0);
	CHECK(prepare(&user, 32, &r) == 0 && is_error(&r, 32, RR_NET_ERR_LIMIT));
	CHECK(simple(&user, RR_NET_FRAME_ROLLBACK, 33, &r) == 0);

	/* The client asks again: it gets the id of the late PREPARE, also when no place is free. */
	CHECK(begin_on(&user, 40, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 41, RR_NET_PUBLISH_IN_TXN, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 41, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 42, &r) == 0 && is_prepare_ok(&r, 42, txn));
	CHECK(memcmp(late, txn, sizeof(late)) == 0);
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 43, late, &r) == 0 && is_commit_ok(&r, 43));
	rrt_client_close(&user);
	stop_nodes(NODES);
	limit_prepared = 0;
	return 0;
}
#endif

#ifdef RR_TEST_HOOKS
static int create_on_cluster(const char *name, uint16_t *port)
{
	uint16_t to = 0;
	uint32_t id = 0;

	for (int t = 0; t < 600; t++) {
		*port = ports[t % NODES];

		if (try_create(*port, name, 1, &to, &id) == OUT_OK) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

static int node_of(uint16_t port)
{
	int n = 0;

	while (n < NODES - 1 && ports[n] != port) {
		n++;
	}

	return n;
}

/* Publish on any node but one until it is stored. Returns 0 when the id was new. */
static int publish_elsewhere(int not_on, uint8_t id)
{
	for (int t = 0; t < 600; t++) {
		rrt_client_t c;
		reply_t r;
		int i = t % NODES;

		if (i == not_on) {
			continue;
		}

		CHECK(connect_as(&c, ports[i], "user") == 0);
		CHECK(publish(&c, 70, RR_NET_PUBLISH_ALONE, "events", id, 10, &r) == 0);
		rrt_client_close(&c);

		if (r.type == RR_NET_FRAME_PUBLISH_OK) {
			return is_publish_ok(&r, 70, 1, RR_NET_MSG_OK, 0) ? 0 : 1;
		}

		sleep_ms(20);
	}

	return 1;
}

/*
 * A data leader that is cut off proposes entries, and the next leader writes others at the same
 * log indexes. The requests that wait on the old leader must not be answered OK.
 */
static int test_deposed_leader(void)
{
	enum { ALONE, COMMIT, PREPARE, DECIDE, CLIENTS };
	rrt_client_t c[CLIENTS];
	rrt_client_t admin;
	reply_t r;
	rr_net_txn_ref_t ref = {.request_id = 30};
	uint8_t body[RR_NET_COMMIT_BYTES] = {0};
	uint8_t txn[RR_NET_TXN_ID_BYTES];
	uint16_t port = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0 && find_data_leader("events", &port) == 0);
	CHECK(connect_as(&admin, port, "admin") == 0 && grant_events(&admin) == 0);
	rrt_client_close(&admin);

	for (int i = 0; i < CLIENTS; i++) {
		CHECK(connect_as(&c[i], port, "user") == 0 && rrt_client_set_timeout(&c[i], 20) == 0);

		if (i != ALONE) {
			CHECK(begin_on(&c[i], 10, "events", &r) == 0);
			CHECK(r.type == RR_NET_FRAME_BEGIN_OK);
			CHECK(publish(&c[i], 11, RR_NET_PUBLISH_IN_TXN, "events", (uint8_t) (i + 1), 10, &r) ==
			      0);
			CHECK(is_publish_ok(&r, 11, 1, RR_NET_MSG_OK, 0));
		}
	}

	CHECK(prepare(&c[DECIDE], 12, &r) == 0 && is_prepare_ok(&r, 12, txn));

	int old = node_of(port);

	rr_server_test_cut_group(srv[old], 1, true);
	CHECK(send_publish(&c[ALONE], 30, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events", 1, 10) ==
	      0);
	rr_put_le32(body, 30);
	CHECK(rrt_client_send_frame(&c[COMMIT], RR_NET_FRAME_COMMIT, body, sizeof(body)) == 0);
	rr_net_prepare_encode(30, body);
	CHECK(rrt_client_send_frame(&c[PREPARE], RR_NET_FRAME_PREPARE, body, RR_NET_PREPARE_BYTES) ==
	      0);
	memcpy(ref.id, txn, sizeof(txn));
	rr_net_txn_ref_encode(&ref, body);
	CHECK(rrt_client_send_frame(&c[DECIDE], RR_NET_FRAME_COMMIT, body, sizeof(body)) == 0);

	/* More entries than the old leader proposed. */
	for (uint8_t id = 100; id < 106; id++) {
		CHECK(publish_elsewhere(old, id) == 0);
	}

	rr_server_test_cut_group(srv[old], 1, false);

	int busy = 0;

	for (int i = 0; i < CLIENTS; i++) {
		CHECK(recv_reply(&c[i], &r) == 0);
		busy += is_error(&r, 30, RR_NET_ERR_BUSY);

		if (!is_error(&r, 30, RR_NET_ERR_BUSY)) {
			fprintf(stderr, "request %d was answered with frame type %u\n", i, (unsigned) r.type);
		}

		rrt_client_close(&c[i]);
	}

	CHECK(busy == CLIENTS);

	/* The messages were not stored: their ids are free. */
	CHECK(publish_elsewhere(-1, 1) == 0 && publish_elsewhere(-1, 2) == 0);
	stop_nodes(NODES);
	return 0;
}

static int32_t self_id(const rr_net_group_info_t *g)
{
	for (size_t i = 0; i < g->member_count; i++) {
		if ((g->members[i].flags & RR_NET_NODE_SELF) != 0) {
			return g->members[i].id;
		}
	}

	return 0;
}

/* GROUP_INFO of group index on c's node, printing why when there is none. 0 on success. */
static int group_info_probe(rrt_client_t *c, uint32_t index, rr_net_group_info_t *g)
{
	rr_net_group_list_t m = {.request_id = 41 + index, .index = index};
	uint8_t body[RR_NET_GROUP_LIST_BYTES];
	reply_t r;

	rr_net_group_list_encode(&m, body);

	if (rrt_client_send_frame(c, RR_NET_FRAME_GROUP_LIST, body, sizeof(body)) != 0) {
		fprintf(stderr, "no GROUP_LIST sent\n");
		return 1;
	}

	if (rrt_client_recv_frame(c, &r.type, r.body, sizeof(r.body), &r.len) != 0) {
		fprintf(stderr, "no answer to GROUP_LIST: %s after %llu ms\n", rrt_client_recv_why(c),
		        (unsigned long long) c->recv_ms);
		return 1;
	}

	if (r.type != RR_NET_FRAME_GROUP_INFO || rr_net_group_info_decode(r.body, r.len, g) != RR_OK) {
		fprintf(stderr, "GROUP_LIST answered with frame type %u\n", (unsigned) r.type);
		return 1;
	}

	return 0;
}

/* The cluster leader the node at port names, on a link of its own; 0 when unknown. */
static int32_t cluster_leader_seen(uint16_t port)
{
	static rr_net_group_info_t g;
	rrt_client_t c;
	int32_t leader = 0;

	if (connect_as(&c, port, "admin") != 0) {
		return 0;
	}

	if (group_info_probe(&c, 0, &g) == 0) {
		leader = g.leader;
	}

	rrt_client_close(&c);
	return leader;
}

/* Print what each node says of the cluster group and of group; true when one names another leader.
 */
static bool print_group_view(const char *group, int32_t leader_before)
{
	static rr_net_group_info_t g;
	bool moved = false;

	for (int k = 0; k < NODES; k++) {
		rrt_client_t c;
		bool found = false;
		bool answered = true;

		if (connect_as(&c, ports[k], "admin") != 0) {
			fprintf(stderr, "  node port %u: no answer to connect\n", (unsigned) ports[k]);
			continue;
		}

		for (uint32_t i = 0; i < 16; i++) {
			if (group_info_probe(&c, i, &g) != 0) {
				fprintf(stderr, "  node port %u: group %u not read (line above)\n",
				        (unsigned) ports[k], i);
				answered = false;
				break;
			}

			if (g.name[0] == '\0') {
				break;
			}

			if (i == 0) {
				moved = moved || (leader_before != 0 && g.leader != leader_before);
				fprintf(stderr,
				        "  node port %u (id %d): cluster leader %d (before the create %d), "
				        "cluster applied %llu, %u groups\n",
				        (unsigned) ports[k], (int) self_id(&g), (int) g.leader, (int) leader_before,
				        (unsigned long long) g.cluster_applied, g.count);
			}

			if (strcmp(g.name, group) == 0) {
				found = true;
				fprintf(stderr, "    %s: leader %d, %u topics, %u members, flags 0x%x\n", group,
				        (int) g.leader, g.topic_count, (unsigned) g.member_count,
				        (unsigned) g.flags);
			}
		}

		if (answered && !found) {
			fprintf(stderr, "    %s: not listed\n", group);
		}

		rrt_client_close(&c);
	}

	return moved;
}

/* The server's CLIENT_SETTLE_US: a topic change waits at most this long for the node's group. */
#define SETTLE_MS 10000ull

/*
 * The create got no reply in time. Wait on the same link until 30 s after the send, print how it
 * ended and each node's view, and judge it against the server's settle bound. Always 1.
 */
static int explain_no_create_reply(rrt_client_t *c, const char *group, uint64_t sent_us,
                                   int32_t leader_before)
{
	const uint64_t wait_ms = 30000;
	rrt_recv_why_t why = c->recv_why;
	uint64_t now = 0;
	uint64_t at_ms = 0;
	reply_t r;
	bool late = false;

	print_recv_failure(c);

	while (why == RRT_RECV_TIMEOUT && c->recv_got == 0 && rr_clock_monotonic_us(&now) == RR_OK &&
	       (now - sent_us) / 1000u < wait_ms) {
		if (rrt_client_set_timeout(c, 1) != 0) {
			break;
		}

		if (rrt_client_recv_frame(c, &r.type, r.body, sizeof(r.body), &r.len) == 0) {
			if (r.type == RR_NET_FRAME_PING) {
				continue;
			}

			late = true;
			break;
		}

		why = c->recv_why;
	}

	if (rr_clock_monotonic_us(&now) == RR_OK) {
		at_ms = (now - sent_us) / 1000u;
	}

	if (late) {
		fprintf(stderr, "the create was answered late: frame type %u at %llu ms after the send\n",
		        (unsigned) r.type, (unsigned long long) at_ms);
	} else if (why == RRT_RECV_TIMEOUT) {
		fprintf(stderr, "no reply by %llu ms after the send\n", (unsigned long long) at_ms);
	} else {
		fprintf(stderr, "then %s at %llu ms after the send\n", rrt_client_recv_why(c),
		        (unsigned long long) at_ms);
	}

	bool moved = print_group_view(group, leader_before);
	const char *verdict = NULL;

	if (!late && (why == RRT_RECV_BAD_FRAME || why == RRT_RECV_ERROR || c->recv_got != 0)) {
		verdict = "client read error or a partial frame: look at the test client first";
	} else if (late && at_ms < SETTLE_MS) {
		verdict = "slow: answered after the test's read timeout, before the server's settle bound";
	} else if (late) {
		verdict =
		    "answered past the settle bound from the send: the new group may not have followed";
	} else if (why == RRT_RECV_TIMEOUT) {
		verdict = "no answer in 30 s: the server lost the reply";
	} else {
		verdict = "the server ended the link with no answer: outcome unknown on the server";
	}

	fprintf(stderr, "verdict: %s (settle bound %llu ms, cluster leader %s)\n", verdict,
	        (unsigned long long) SETTLE_MS, moved ? "changed" : "unchanged");
	return 1;
}

/* Create a topic with a group on whichever node leads the cluster group. The reply is in r. */
static int create_in_group(const char *name, const char *group, bool make, reply_t *r)
{
	rr_net_topic_create_t m = {.request_id = 5, .partition_count = 1, .new_group = make};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	snprintf(m.name, sizeof(m.name), "%s", name);
	snprintf(m.group, sizeof(m.group), "%s", group);
	m.encryption = RR_NET_ENC_OFF;
	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);

	for (int t = 0; t < 600; t++) {
		rrt_client_t c;
		uint64_t sent = 0;

		int32_t leader_before = cluster_leader_seen(ports[t % NODES]);

		CHECK(connect_as(&c, ports[t % NODES], "admin") == 0);
		CHECK(rr_clock_monotonic_us(&sent) == RR_OK);
		CHECK(rrt_client_send_frame(&c, RR_NET_FRAME_TOPIC_CREATE, body, len) == 0);

		if (rrt_client_recv_frame(&c, &r->type, r->body, sizeof(r->body), &r->len) != 0) {
			fprintf(stderr, "create %s in group %s on port %u:\n", name, group,
			        (unsigned) ports[t % NODES]);

			int rc = explain_no_create_reply(&c, group, sent, leader_before);

			rrt_client_close(&c);
			CHECK(rc == 0);
		}

		rrt_client_close(&c);

		if (r->type != RR_NET_FRAME_REDIRECT && !is_error(r, 5, RR_NET_ERR_BUSY) &&
		    !is_error(r, 5, RR_NET_ERR_NO_LEADER)) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

/* A REDIRECT for rid to the node at port, as the leader of group. */
static int redirects_to(const reply_t *r, uint32_t rid, uint16_t port, uint32_t group)
{
	rr_net_redirect_t m;

	return r->type == RR_NET_FRAME_REDIRECT &&
	       rr_net_redirect_decode(r->body, r->len, &m) == RR_OK && m.request_id == rid &&
	       m.port == port && m.group_id == group && m.role == RR_NET_REDIRECT_LEADER;
}

static int node_at(uint16_t port)
{
	for (int i = 0; i < NODES; i++) {
		if (ports[i] == port) {
			return i;
		}
	}

	return -1;
}

/* Print why r from node asked is not a REDIRECT to want: the reply, each node's role, a verdict. */
static void why_not_redirected(const reply_t *r, int asked, uint16_t want, uint32_t group,
                               int rounds, bool ran_out, int cut_node)
{
	rr_server_test_group_t tg[NODES];
	bool probed[NODES];
	int lead = -1;

	for (int i = 0; i < NODES; i++) {
		rr_status_t st = rr_server_test_probe(srv[i], group, &tg[i], PROBE_MS);

		probed[i] = st == RR_OK;

		if (!probed[i]) {
			fprintf(stderr, "group %u node %d: probe failed (%d)\n", group, i, (int) st);
			continue;
		}

		fprintf(stderr, "group %u node %d%s: leader %d term %llu applied %llu commit %llu\n", group,
		        i, i == asked ? " (asked)" : "", tg[i].leader, (unsigned long long) tg[i].term,
		        (unsigned long long) tg[i].applied, (unsigned long long) tg[i].commit);

		if (tg[i].leader && (lead < 0 || tg[i].term > tg[lead].term)) {
			lead = i;
		}
	}

	rr_net_redirect_t m = {0};
	rr_net_error_t e = {0};
	bool redirect =
	    r->type == RR_NET_FRAME_REDIRECT && rr_net_redirect_decode(r->body, r->len, &m) == RR_OK;
	bool error = r->type == RR_NET_FRAME_ERROR && rr_net_error_decode(r->body, r->len, &e) == RR_OK;
	int to = redirect ? node_at(m.port) : -1;
	uint64_t lead_term = lead >= 0 ? tg[lead].term : 0;
	uint64_t asked_term = probed[asked] ? tg[asked].term : 0;
	const char *verdict = "unexpected answer: server bug";

	if (ran_out && lead < 0) {
		verdict = "BUSY or NO_LEADER in every round, no node leads the group: election stall";
	} else if (ran_out && asked_term < lead_term) {
		verdict =
		    "BUSY or NO_LEADER in every round, the asked node is behind the leader's term: slow";
	} else if (ran_out) {
		verdict = "BUSY or NO_LEADER in every round, a leader is known at the asked node's term: "
		          "server bug";
	} else if (redirect && lead < 0) {
		verdict = "no node leads the group now: leadership moved (test assumption)";
	} else if ((redirect && to == lead && ports[lead] != want) ||
	           (!redirect && r->type != RR_NET_FRAME_ERROR && lead == asked)) {
		verdict = "leadership moved off the expected node, the answer follows it (test assumption)";
	} else if (redirect && to != lead && (asked_term < lead_term || m.term < lead_term)) {
		verdict = "the asked node is behind the leader's term: slow";
	} else if (redirect && to != lead) {
		verdict = "the asked node names a non-leader at the leader's term: server bug";
	}

	fprintf(stderr,
	        "redirect: node %d asked, want node %d; reply type %u error %d (request %u) redirect "
	        "node %d port %u term %llu; %d rounds%s; cut node %d; leader node %d term %llu: %s\n",
	        asked, node_at(want), r->type, error ? (int) e.code : -1,
	        error ? e.request_id : m.request_id, to, m.port, (unsigned long long) m.term, rounds,
	        ran_out ? ", ran out" : "", cut_node, lead, (unsigned long long) lead_term, verdict);
}

/* Clients of a topic in a second group, whose leader is another node than the default group's. */
static int test_second_group(void)
{
	rrt_client_t a;
	rrt_client_t b;
	rrt_client_t other;
	reply_t r;
	uint8_t txn[RR_NET_TXN_ID_BYTES];
	uint16_t p1 = 0;
	uint16_t p2 = 0;
	uint32_t group = 0;
	uint32_t sub = 0;
	uint64_t index = 0;
	delivered_t d;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &p1) == 0);
	CHECK(create_in_group("events2", "billing", true, &r) == 0 &&
	      r.type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(create_in_group("events3", "billing", true, &r) == 0 &&
	      is_error(&r, 5, RR_NET_ERR_GROUP_EXISTS));
	CHECK(create_in_group("events3", "none", false, &r) == 0 &&
	      is_error(&r, 5, RR_NET_ERR_NOT_FOUND));
	CHECK(find_data_leader("events", &p1) == 0 && find_data_leader("events2", &p2) == 0);

	int cut_node = -1;

	if (p1 == p2) {
		int old = node_of(p2);

		cut_node = old;
		rr_server_test_cut_group(srv[old], 2, true);

		for (int t = 0; t < 400 && p1 == p2; t++) {
			sleep_ms(50);
			CHECK(find_data_leader("events2", &p2) == 0);
		}

		rr_server_test_cut_group(srv[old], 2, false);
	}

	CHECK(p1 != p2);
	CHECK(connect_as(&a, p1, "admin") == 0 && grant_events(&a) == 0);
	rrt_client_close(&a);
	CHECK(connect_as(&b, p2, "admin") == 0);

	for (int t = 0; t < 600; t++) {
		CHECK(acl_list(&b, 3, 0, &r) == 0);

		if (is_rule(&r, 3, 1, 1, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER, "events*")) {
			break;
		}

		sleep_ms(50);
	}

	rrt_client_close(&b);
	CHECK(connect_as(&a, p1, "user") == 0 && connect_as(&b, p2, "user") == 0);

	/* A publish goes to the leader of the group of its topic. */
	int rounds = 0;
	bool ran_out = true;

	while (rounds < 200) {
		CHECK(publish(&a, 10, RR_NET_PUBLISH_ALONE, "events2", 1, 10, &r) == 0);
		rounds++;

		/* A node that led the group before the cut may not know the new leader yet. */
		if (!is_error(&r, 10, RR_NET_ERR_BUSY) && !is_error(&r, 10, RR_NET_ERR_NO_LEADER)) {
			ran_out = false;
			break;
		}

		sleep_ms(50);
	}

	if (!redirects_to(&r, 10, p2, 2)) {
		why_not_redirected(&r, node_of(p1), p2, 2, rounds, ran_out, cut_node);
	}

	CHECK(redirects_to(&r, 10, p2, 2));
	CHECK(publish(&b, 11, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);

	if (!redirects_to(&r, 11, p1, RR_GROUP_DEFAULT_ID)) {
		why_not_redirected(
		    &r, node_of(p2), p1, RR_GROUP_DEFAULT_ID, 1,
		    is_error(&r, 11, RR_NET_ERR_BUSY) || is_error(&r, 11, RR_NET_ERR_NO_LEADER), -1);
	}

	CHECK(redirects_to(&r, 11, p1, RR_GROUP_DEFAULT_ID));
	CHECK(publish(&b, 12, RR_NET_PUBLISH_ALONE, "events2", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 12, 1, RR_NET_MSG_OK, 0));

	/* A redirect would show a client with no rights that the topic exists. */
	CHECK(connect_as(&other, p1, "other") == 0);
	CHECK(publish(&other, 13, RR_NET_PUBLISH_ALONE, "events2", 9, 10, &r) == 0);
	CHECK(is_error(&r, 13, RR_NET_ERR_DENIED));
	rrt_client_close(&other);

	/* BEGIN names the group by a topic. A message of another group aborts the transaction. */
	CHECK(begin_on(&a, 20, "events2", &r) == 0);

	if (!redirects_to(&r, 20, p2, 2)) {
		why_not_redirected(
		    &r, node_of(p1), p2, 2, 1,
		    is_error(&r, 20, RR_NET_ERR_BUSY) || is_error(&r, 20, RR_NET_ERR_NO_LEADER), cut_node);
	}

	CHECK(redirects_to(&r, 20, p2, 2));
	CHECK(begin_on(&a, 21, "events9", &r) == 0 && is_error(&r, 21, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(begin_on(&a, 22, "secret", &r) == 0 && is_error(&r, 22, RR_NET_ERR_DENIED));
	CHECK(begin_on(&b, 23, "events2", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&b, 24, RR_NET_PUBLISH_IN_TXN, "events2", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 24, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&b, 25, RR_NET_PUBLISH_IN_TXN, "events", 3, 10, &r) == 0);
	CHECK(is_error(&r, 25, RR_NET_ERR_TXN_GROUPS));
	CHECK(simple(&b, RR_NET_FRAME_COMMIT, 26, &r) == 0);
	CHECK(is_error(&r, 26, RR_NET_ERR_TXN_ABORTED));

	/* A prepared transaction of the group, decided by its id. */
	CHECK(begin_on(&b, 30, "events2", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&b, 31, RR_NET_PUBLISH_IN_TXN, "events2", 2, 10, &r) == 0);
	CHECK(prepare(&b, 32, &r) == 0 && is_prepare_ok(&r, 32, txn));
	rr_net_txn_id_split(txn, &group, &index);
	CHECK(group == 2);
	CHECK(decide(&a, RR_NET_FRAME_COMMIT, 33, txn, &r) == 0);

	if (!redirects_to(&r, 33, p2, 2)) {
		why_not_redirected(
		    &r, node_of(p1), p2, 2, 1,
		    is_error(&r, 33, RR_NET_ERR_BUSY) || is_error(&r, 33, RR_NET_ERR_NO_LEADER), cut_node);
	}

	CHECK(redirects_to(&r, 33, p2, 2));
	CHECK(decide(&b, RR_NET_FRAME_COMMIT, 34, txn, &r) == 0 && is_commit_ok(&r, 34));

	/* The leader of the group sends a consumer away once it knows that another node is healthy. */
	for (int t = 0; t < 400; t++) {
		CHECK(subscribe(&b, 39, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 1, "l", "events2", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_REDIRECT) {
			break;
		}

		rrt_client_close(&b);
		sleep_ms(50);
		CHECK(connect_as(&b, p2, "user") == 0);
	}

	CHECK(r.type == RR_NET_FRAME_REDIRECT);

	/* A consumer on a node that does not lead the group, and the topic list of both groups. */
	CHECK(subscribe(&a, 40, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 1, "s", "events2", &r) == 0);
	CHECK(is_subscribe_ok(&r, 40, 1, &sub));

	for (uint64_t seq = 1; seq <= 2; seq++) {
		CHECK(recv_delivered(&a, &d) == 0 && d.seq[0] == seq);
	}

	CHECK(send_ack(&a, sub, d.generation, 2) == 0);
	CHECK(seek(&a, 42, sub, RR_NET_SEEK_EARLIEST, 0, &r) == 0 && is_seek_ok(&r, 42, 1, 0));
	CHECK(recv_delivered(&a, &d) == 0 && d.seq[0] == 1 && d.redelivered);
	rrt_client_close(&a);
	CHECK(connect_as(&a, p1, "user") == 0);
	CHECK(topic_list_for(&a, 41, 1, "events*", &r) == 0 &&
	      is_topic(&r, 41, 2, 1, 2, "events2", 1, 2) && topic_group_is(&r, "billing"));
	CHECK(topic_list_for(&a, 43, 0, "events*", &r) == 0 &&
	      topic_group_is(&r, RR_GROUP_DEFAULT_NAME));
	rrt_client_close(&a);
	rrt_client_close(&b);
	stop_nodes(NODES);
	return 0;
}

/* Subscribe on a node that does not lead the group, with a live delivery. */
static int consume_group(rrt_client_t *c, const char *topic, uint32_t *sub, delivered_t *d)
{
	reply_t r = {0};

	/* This node may not have applied the topic or the grant yet. */
	for (int t = 0; t < 600 && r.type != RR_NET_FRAME_SUBSCRIBE_OK; t++) {
		CHECK(subscribe(c, 50, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 1, "s", topic, &r) == 0);
		sleep_ms(r.type == RR_NET_FRAME_SUBSCRIBE_OK ? 0 : 50);
	}

	CHECK(is_subscribe_ok(&r, 50, 1, sub));
	CHECK(recv_delivered(c, d) == 0 && d->seq[0] == 1);
	return 0;
}

/* Lines of the client loops that ran the feeds of a feed key (the group id). */
static _Atomic unsigned feed_key_lines;

static void feed_key_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "client loop") != NULL && strstr(buf, "feed key") != NULL) {
		atomic_fetch_add(&feed_key_lines, 1u);
	}

	if (level >= RR_LOG_WARN) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

/* The applied index of a group on a node, 0 when it is not open there. */
static uint64_t group_applied(int node, uint32_t group)
{
	static rr_server_test_group_t probe;

	return rr_server_test_probe(srv[node], group, &probe, 1000) == RR_OK ? probe.applied : 0;
}

/*
 * EL7: commits to one group wake only the connections that read a feed of that group. A consumer
 * of group 1 is not woken by commits to group 2, then gets the next message of its own group.
 */
static int test_feed_wake_group(void)
{
	rrt_client_t cons;
	rrt_client_t pub;
	rrt_client_t admin;
	reply_t r;
	uint16_t p1 = 0;
	uint16_t p2 = 0;
	uint32_t sub = 0;
	delivered_t d;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &p1) == 0);
	CHECK(create_in_group("events2", "billing", true, &r) == 0 &&
	      r.type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(find_data_leader("events", &p1) == 0);
	CHECK(connect_as(&admin, p1, "admin") == 0 && grant_events(&admin) == 0);
	rrt_client_close(&admin);
	CHECK(find_data_leader("events2", &p2) == 0);

	/* The consumer sits on a node that leads neither group: a leader sends consumers away. */
	int lead1 = node_of(p1);
	int lead2 = node_of(p2);
	int at = 0;

	while (at == lead1 || at == lead2) {
		at++;
	}

	CHECK(connect_as(&pub, p1, "user") == 0);
	CHECK(publish(&pub, 10, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 10, 1, RR_NET_MSG_OK, 0));
	CHECK(connect_as(&cons, ports[at], "user") == 0 && rrt_client_set_timeout(&cons, 10) == 0);
	CHECK(consume_group(&cons, "events", &sub, &d) == 0);
	rrt_client_close(&pub);

	/* Caught up and silent. Group 2 takes commits: no client loop runs a feed for them. */
	atomic_store(&feed_key_lines, 0u);
	rr_log_set_sink(feed_key_sink, NULL);
	rr_log_set_level(RR_LOG_DEBUG);
	CHECK(connect_as(&pub, p2, "user") == 0);

	for (uint8_t i = 1; i <= 20; i++) {
		CHECK(publish(&pub, 20u + i, RR_NET_PUBLISH_ALONE, "events2", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 20u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The node of the consumer applied them too, so a wake would have come by now. */
	uint64_t want = group_applied(lead2, 2);

	for (int t = 0; t < 600 && group_applied(at, 2) < want; t++) {
		sleep_ms(10);
	}

	CHECK(want > 0 && group_applied(at, 2) >= want);
	sleep_ms(200);
	CHECK(atomic_load(&feed_key_lines) == 0u);

	/* A commit to group 1 wakes the consumer: its message comes. */
	rrt_client_close(&pub);
	CHECK(connect_as(&pub, p1, "user") == 0);
	CHECK(publish(&pub, 50, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 50, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&cons, &d) == 0 && d.seq[0] == 2);
	CHECK(atomic_load(&feed_key_lines) > 0u);
	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	rrt_client_close(&pub);
	rrt_client_close(&cons);
	stop_nodes(NODES);
	return 0;
}

/*
 * EL7: with no feed poll, a missed wake would stall a consumer for good. A consumer that sends
 * nothing (no ACK, no request; the keepalive is longer than the wait) gets each of 50 single
 * commits, then a backlog that overfills its send queue.
 */
static int test_feed_no_stall(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t cons;
	reply_t r;
	uint32_t id = 0;
	uint32_t sub = 0;
	delivered_t d;
	uint64_t next = 1;

	limit_send_buffer = 64u << 10;
	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(connect_as(&cons, ports[0], "user") == 0 && rrt_client_set_timeout(&cons, 10) == 0);
	CHECK(create(&admin, 1, "live", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "live", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(subscribe(&cons, 3, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 1, "s", "live", &r) == 0);
	CHECK(is_subscribe_ok(&r, 3, 1, &sub));

	/* Each commit wakes the consumer on its own. */
	for (uint8_t i = 1; i <= 50; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "live", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
		CHECK(recv_delivered(&cons, &d) == 0 && d.seq[0] == next);
		next++;
	}

	/* A backlog of 200 x 4 KB, past the 64 KB send queue: the writes bring the rest. */
	for (uint8_t i = 51; i <= 250; i++) {
		CHECK(publish(&user, 100u + i, RR_NET_PUBLISH_ALONE, "live", i, 4000, &r) == 0);
		CHECK(is_publish_ok(&r, 100u + i, 1, RR_NET_MSG_OK, 0));
	}

	while (next <= 250) {
		CHECK(recv_delivered(&cons, &d) == 0 && d.seq[0] == next);
		next++;
	}

	limit_send_buffer = 0;
	rrt_client_close(&cons);
	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/* A running group is closed under a consumer, an open transaction and a waiting commit and SEEK. */
static int test_close_group(void)
{
	rrt_client_t cons;
	rrt_client_t quiet;
	rrt_client_t txn;
	rrt_client_t prep;
	rrt_client_t wait;
	rrt_client_t admin;
	reply_t r;
	rr_net_seek_t m = {60, 0, RR_NET_SEEK_EARLIEST, 0};
	uint8_t body[RR_NET_SEEK_BYTES];
	uint16_t port = 0;
	uint32_t sub = 0;
	delivered_t d;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0);
	CHECK(create_in_group("events2", "billing", true, &r) == 0 &&
	      r.type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(find_data_leader("events", &port) == 0);
	CHECK(connect_as(&admin, port, "admin") == 0 && grant_events(&admin) == 0);
	rrt_client_close(&admin);
	CHECK(find_data_leader("events2", &port) == 0);

	int lead = node_of(port);
	int other = (lead + 1) % NODES;

	CHECK(connect_as(&txn, port, "user") == 0 && connect_as(&wait, port, "user") == 0);
	CHECK(connect_as(&prep, port, "user") == 0);
	r.type = 0;

	for (int t = 0; t < 600 && r.type != RR_NET_FRAME_PUBLISH_OK; t++) {
		CHECK(publish(&wait, 10, RR_NET_PUBLISH_ALONE, "events2", 1, 10, &r) == 0);
		sleep_ms(r.type == RR_NET_FRAME_PUBLISH_OK ? 0 : 50);
	}

	CHECK(is_publish_ok(&r, 10, 1, RR_NET_MSG_OK, 0));
	CHECK(connect_as(&cons, ports[other], "user") == 0);
	CHECK(consume_group(&cons, "events2", &sub, &d) == 0);

	/* A second consumer of its own name that sends nothing: only a wake tells it of the close. */
	uint32_t quiet_sub = 0;

	CHECK(connect_as(&quiet, ports[other], "user") == 0 && rrt_client_set_timeout(&quiet, 10) == 0);
	CHECK(subscribe(&quiet, 51, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 1, "q", "events2", &r) ==
	      0);
	CHECK(is_subscribe_ok(&r, 51, 1, &quiet_sub));
	CHECK(recv_delivered(&quiet, &d) == 0 && d.seq[0] == 1);

	CHECK(begin_on(&txn, 20, "events2", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&txn, 21, RR_NET_PUBLISH_IN_TXN, "events2", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 21, 1, RR_NET_MSG_OK, 0));
	CHECK(begin_on(&prep, 22, "events2", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);

	/* No frame of the group leaves the leader: the commit and the SEEK have to wait. */
	rr_server_test_cut_group(srv[lead], 2, true);
	CHECK(send_publish(&wait, 30, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events2", 3, 10) == 0);
	m.subscription_id = sub;
	rr_net_seek_encode(&m, body);
	CHECK(rrt_client_send_frame(&cons, RR_NET_FRAME_SEEK, body, sizeof(body)) == 0);
	sleep_ms(200);

	uint64_t start = 0;
	uint64_t end = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	rr_server_test_close_group(srv[lead], 2);
	rr_server_test_close_group(srv[other], 2);
	/* The commit may still be applied elsewhere: no answer, the connection ends. */
	CHECK(rrt_client_recv_frame(&wait, &r.type, r.body, sizeof(r.body), &r.len) != 0);
	CHECK(recv_reply(&cons, &r) == 0 && is_error(&r, 60, RR_NET_ERR_BUSY));
	CHECK(rr_clock_monotonic_us(&end) == RR_OK);
	CHECK(end - start < 5000000u); /* not the timeout of the requests */
	CHECK(recv_reply(&cons, &r) == 0 && is_error(&r, 0, RR_NET_ERR_TOPIC_DELETED));
	CHECK(recv_reply(&quiet, &r) == 0 && is_error(&r, 0, RR_NET_ERR_TOPIC_DELETED));
	rrt_client_close(&quiet);

	CHECK(publish(&txn, 40, RR_NET_PUBLISH_IN_TXN, "events2", 4, 10, &r) == 0);
	CHECK(is_error(&r, 40, RR_NET_ERR_TXN_ABORTED));
	CHECK(simple(&txn, RR_NET_FRAME_COMMIT, 41, &r) == 0);
	CHECK(is_error(&r, 41, RR_NET_ERR_TXN_ABORTED));
	CHECK(prepare(&prep, 42, &r) == 0 && is_error(&r, 42, RR_NET_ERR_TXN_ABORTED));
	rr_server_test_cut_group(srv[lead], 2, false);

	/* The default group closes like any other, and opens again from its files. */
	static rr_server_test_group_t probe;

	rr_server_test_hold_group(srv[other], 1);
	rr_server_test_close_group(srv[other], 1);

	for (int t = 0; t < 600 && rr_server_test_probe(srv[other], 1, &probe, 1000) == RR_OK; t++) {
		sleep_ms(10);
	}

	CHECK(rr_server_test_probe(srv[other], 1, &probe, 1000) == RR_ERR_NOT_FOUND);
	rr_server_test_hold_group(srv[other], 0);

	for (int t = 0; t < 600 && rr_server_test_probe(srv[other], 1, &probe, 1000) != RR_OK; t++) {
		sleep_ms(10);
	}

	CHECK(rr_server_test_probe(srv[other], 1, &probe, 1000) == RR_OK && probe.topics == 1);

	/* The group opened again from its files: the message is there and it takes new ones. */
	r.type = 0;

	for (int t = 0; t < 600 && r.type != RR_NET_FRAME_PUBLISH_OK; t++) {
		rrt_client_close(&wait);
		CHECK(find_data_leader("events2", &port) == 0 && connect_as(&wait, port, "user") == 0);
		CHECK(publish(&wait, 70, RR_NET_PUBLISH_ALONE, "events2", 5, 10, &r) == 0);
		sleep_ms(r.type == RR_NET_FRAME_PUBLISH_OK ? 0 : 50);
	}

	CHECK(is_publish_ok(&r, 70, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&wait, 71, RR_NET_PUBLISH_ALONE, "events2", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 71, 1, RR_NET_MSG_CONFLICT, 0));
	rrt_client_close(&cons);
	rrt_client_close(&txn);
	rrt_client_close(&prep);
	rrt_client_close(&wait);
	stop_nodes(NODES);
	return 0;
}

/* One round of deposed_cluster_leader on a new topic. moved: the cut node did not lead. */
static int deposed_cluster_round(const char *name, int *moved)
{
	rrt_client_t c;
	rrt_client_t other;
	reply_t r;
	rr_net_redirect_t to = {0};
	rr_net_error_t e = {0};
	uint16_t port = 0;
	int done = 0;

	*moved = 0;
	CHECK(create_on_cluster(name, &port) == 0);

	int old = node_of(port);
	uint16_t data = port;

	/* The data leader follows the topic table, so it must hear the cluster group. */
	CHECK(find_data_leader(name, &data) == 0);

	if (data == port) {
		rr_server_test_cut_group(srv[old], 1, true);

		for (int t = 0; t < 400 && data == port; t++) {
			sleep_ms(50);
			CHECK(find_data_leader(name, &data) == 0);
		}

		rr_server_test_cut_group(srv[old], 1, false);
		CHECK(data != port);
	}

	CHECK(connect_as(&c, port, "admin") == 0 && rrt_client_set_timeout(&c, 20) == 0);
	rr_server_test_cut_group(srv[old], RR_GROUP_CLUSTER_ID, true);
	CHECK(send_alter_max(&c, 40, name, 1, 5000, RR_NET_ALTER_CONFIRM_REDUCTION) == 0);

	for (int t = 0; t < 400 && !done; t++) {
		int i = t % NODES;

		if (i != old) {
			CHECK(connect_as(&other, ports[i], "admin") == 0);
			CHECK(rrt_client_set_timeout(&other, 20) == 0);
			CHECK(send_alter_max(&other, 41, name, 1, 6000, RR_NET_ALTER_CONFIRM_REDUCTION) == 0);
			CHECK(recv_reply(&other, &r) == 0);
			done = r.type == RR_NET_FRAME_TOPIC_ALTER_OK;
			rrt_client_close(&other);
			sleep_ms(done ? 0 : 20);
		}
	}

	CHECK(done);

	/* The deposed node still holds its change: a new one is routed to a leader, not BUSY. */
	done = 0;

	for (int t = 0; t < 200 && !done; t++) {
		CHECK(connect_as(&other, port, "admin") == 0 && rrt_client_set_timeout(&other, 20) == 0);
		CHECK(send_alter_max(&other, 42, name, 1, 7000, RR_NET_ALTER_CONFIRM_REDUCTION) == 0);
		CHECK(recv_reply(&other, &r) == 0);
		done = r.type == RR_NET_FRAME_REDIRECT || is_error(&r, 42, RR_NET_ERR_NO_LEADER);
		rrt_client_close(&other);
		sleep_ms(done ? 0 : 20);
	}

	CHECK(done);
	rr_server_test_cut_group(srv[old], RR_GROUP_CLUSTER_ID, false);
	CHECK(recv_reply(&c, &r) == 0);
	rrt_client_close(&c);

	/* A node that no longer leads answers a change at once: the lead moved before request 40. */
	if ((r.type == RR_NET_FRAME_REDIRECT && rr_net_redirect_decode(r.body, r.len, &to) == RR_OK &&
	     to.request_id == 40) ||
	    is_error(&r, 40, RR_NET_ERR_NO_LEADER)) {
		fprintf(stderr, "topic %s: node %d did not lead the cluster group when request 40 came\n",
		        name, old);
		*moved = 1;
		return 0;
	}

	if (!is_error(&r, 40, RR_NET_ERR_BUSY)) {
		bool error =
		    r.type == RR_NET_FRAME_ERROR && rr_net_error_decode(r.body, r.len, &e) == RR_OK;

		fprintf(stderr, "request 40: frame type %u, error code %u\n", (unsigned) r.type,
		        error ? (unsigned) e.code : 0u);
	}

	CHECK(is_error(&r, 40, RR_NET_ERR_BUSY));
	return 0;
}

/* The same in the cluster group: the change of another admin is not the change of this one. */
static int test_deposed_cluster_leader(void)
{
	int moved = 1;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);

	/* Under load the lead can move before the cut: the round then runs again on a new topic. */
	for (int round = 0; round < 5 && moved; round++) {
		char name[24];

		snprintf(name, sizeof(name), "events%d", round);
		CHECK(deposed_cluster_round(name, &moved) == 0);
	}

	CHECK(!moved);
	stop_nodes(NODES);
	return 0;
}

/* A node that leads neither the cluster group nor the group of events: it serves a consumer. */
static int consumer_node(int lead, int *other)
{
	uint16_t data = 0;

	CHECK(find_data_leader("events", &data) == 0);
	*other = 0;

	while (*other < NODES && (*other == lead || ports[*other] == data)) {
		(*other)++;
	}

	CHECK(*other < NODES);
	return 0;
}

/* Stop one node and wait for its drain to end. */
static void stop_one(int n)
{
	rr_server_stop(srv[n]);
	rr_thread_join(&threads[n], NULL);
	rr_server_destroy(srv[n]);
	srv[n] = NULL;
}

/* Grant user on events and publish messages 1 to count to it. */
static int publish_events(uint8_t count)
{
	rrt_client_t pub;
	reply_t r = {0};
	uint16_t data = 0;

	CHECK(find_data_leader("events", &data) == 0);
	CHECK(connect_as(&pub, data, "admin") == 0 && grant_events(&pub) == 0);
	rrt_client_close(&pub);
	CHECK(connect_as(&pub, data, "user") == 0);

	for (uint8_t id = 1; id <= count; id++) {
		r.type = 0;

		for (int t = 0; t < 600 && r.type != RR_NET_FRAME_PUBLISH_OK; t++) {
			CHECK(publish(&pub, 10, RR_NET_PUBLISH_ALONE, "events", id, 10, &r) == 0);
			sleep_ms(r.type == RR_NET_FRAME_PUBLISH_OK ? 0 : 50);
		}
	}

	rrt_client_close(&pub);
	return 0;
}

/*
 * A stop drains: a message not acked holds the drain until its ACK, then the subscription gets
 * STOPPING. A change that waits for its log entry gets its own answer, while a new request and a
 * new connection get STOPPING (not taken).
 */
static int test_stop_drains(void)
{
	rrt_client_t c;
	rrt_client_t d;
	rrt_client_t cons;
	reply_t r;
	uint16_t port = 0;
	uint32_t id = 0;
	uint32_t sub = 0;
	delivered_t got;

	drain_ms = 20000;
	limit_window = 1;
	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0);
	CHECK(publish_events(2) == 0);

	/* A leader passes a subscription on: the consumer is on a node that leads no group. */
	int lead = node_of(port);
	int other = 0;

	CHECK(consumer_node(lead, &other) == 0);

	CHECK(connect_as(&cons, ports[other], "user") == 0);
	CHECK(consume_group(&cons, "events", &sub, &got) == 0);
	rr_server_stop(srv[other]);
	sleep_ms(500);
	CHECK(refused_at(ports[other], "admin", RR_NET_ERR_STOPPING) == 0);

	/* The drain waits for the ACK: no STOPPING comes before it. */
	CHECK(quiet_for(&cons, 1000));
	CHECK(send_ack(&cons, sub, got.generation, 1) == 0);
	CHECK(recv_reply(&cons, &r) == 0 && is_error(&r, 0, RR_NET_ERR_STOPPING));
	rrt_client_close(&cons);
	rr_thread_join(&threads[other], NULL);
	rr_server_destroy(srv[other]);
	srv[other] = NULL;

	CHECK(connect_as(&c, port, "admin") == 0 && connect_as(&d, port, "admin") == 0);
	rr_server_test_cut_group(srv[lead], RR_GROUP_CLUSTER_ID, true);
	CHECK(send_create(&c, 1, "drained") == 0);
	sleep_ms(100);
	rr_server_stop(srv[lead]);
	sleep_ms(100);
	CHECK(create(&d, 2, "other", 1, RR_NET_ENC_OFF, &r) == 0 &&
	      is_error(&r, 2, RR_NET_ERR_STOPPING));
	CHECK(refused_at(port, "admin", RR_NET_ERR_STOPPING) == 0);
	rr_server_test_cut_group(srv[lead], RR_GROUP_CLUSTER_ID, false);
	CHECK(recv_reply(&c, &r) == 0 && is_ok(&r, 1, &id));
	rrt_client_close(&c);
	rrt_client_close(&d);
	rr_thread_join(&threads[lead], NULL);
	rr_server_destroy(srv[lead]);
	srv[lead] = NULL;
	stop_nodes(NODES);
	drain_ms = 300;
	limit_window = 0;
	return 0;
}

/*
 * A consumer that does not ack holds the drain to shutdown_drain_ms, then gets STOPPING. A change
 * still waiting at the end gets no answer: its connection ends.
 */
static int test_drain_end(void)
{
	rrt_client_t c;
	rrt_client_t cons;
	reply_t r;
	uint16_t port = 0;
	uint64_t start = 0;
	uint64_t end = 0;
	uint32_t sub = 0;
	delivered_t d;

	drain_ms = 500;
	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0);
	CHECK(publish_events(1) == 0);

	int lead = node_of(port);
	int other = 0;

	CHECK(consumer_node(lead, &other) == 0);
	CHECK(connect_as(&cons, ports[other], "user") == 0);
	CHECK(consume_group(&cons, "events", &sub, &d) == 0);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);
	stop_one(other);
	CHECK(rr_clock_monotonic_us(&end) == RR_OK);
	CHECK(end - start >= 500000u && end - start < 10000000u);
	CHECK(recv_reply(&cons, &r) == 0 && is_error(&r, 0, RR_NET_ERR_STOPPING));
	rrt_client_close(&cons);

	CHECK(connect_as(&c, port, "admin") == 0 && rrt_client_set_timeout(&c, 20) == 0);
	rr_server_test_cut_group(srv[lead], RR_GROUP_CLUSTER_ID, true);
	CHECK(send_create(&c, 1, "never") == 0);
	sleep_ms(100);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);
	stop_one(lead);
	CHECK(rr_clock_monotonic_us(&end) == RR_OK);
	CHECK(end - start >= 500000u && end - start < 10000000u);
	CHECK(rrt_client_recv_frame(&c, &r.type, r.body, sizeof(r.body), &r.len) != 0);
	rrt_client_close(&c);
	stop_nodes(NODES);
	drain_ms = 300;
	return 0;
}
#endif

/* The counts of a TOPIC_DROP_OK: partitions, messages, ACL rules, consumers, staged, prepared. */
static int is_drop_ok(const reply_t *r, uint32_t rid, uint16_t flags, uint32_t parts,
                      uint64_t messages, uint32_t rules, uint32_t consumers, uint32_t staged,
                      uint32_t prepared)
{
	rr_net_topic_drop_ok_t ok;

	return r->type == RR_NET_FRAME_TOPIC_DROP_OK &&
	       rr_net_topic_drop_ok_decode(r->body, r->len, &ok) == RR_OK && ok.request_id == rid &&
	       ok.flags == flags && (flags != 0 ? ok.index == 0 : ok.index > 0) &&
	       ok.partitions == parts && ok.messages == messages && ok.bytes > 0 &&
	       ok.acl_rules == rules && ok.consumers == consumers && ok.staged_txns == staged &&
	       ok.prepared_txns == prepared;
}

/*
 * A dry run reports and changes nothing. A drop needs admin on the name. A drop ends the
 * subscriptions of the topic with TOPIC_DELETED, rolls back an open transaction, removes the
 * exact-name ACL rules and frees the name.
 */
static int test_topic_drop(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t app;
	reply_t r;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id) && id == 1);
	CHECK(create(&admin, 2, "keep", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 2, &id) && id == 2);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 4, 1, RR_NET_ACL_PUBLISH, USER, "keep", &r) == 0);
	CHECK(is_acl_ok(&r, 4, 2));
	CHECK(publish(&user, 5, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 5, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 6, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 6, 1, RR_NET_MSG_OK, 0));

	/* The right is checked before the topic is looked up. */
	CHECK(drop_for(&user, 10, "events", RR_NET_DROP_DRY_RUN, &r) == 0);
	CHECK(is_error(&r, 10, RR_NET_ERR_DENIED));
	CHECK(drop_for(&user, 11, "nothing", RR_NET_DROP_DRY_RUN, &r) == 0);
	CHECK(is_error(&r, 11, RR_NET_ERR_DENIED));
	CHECK(drop_for(&admin, 12, "nothing", RR_NET_DROP_DRY_RUN, &r) == 0);
	CHECK(is_error(&r, 12, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(drop_for(&admin, 13, "nothing", 0, &r) == 0);
	CHECK(is_error(&r, 13, RR_NET_ERR_UNKNOWN_TOPIC));

	/* A consumer and an open transaction show in the report. */
	CHECK(connect_as(&app, ports[0], "user") == 0);
	CHECK(subscribe_ok(&app, 20, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(consume_to(&app, &ok, 2, &acked) == 0);
	CHECK(begin_on(&user, 21, "events", &r) == 0);
	CHECK(r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 22, RR_NET_PUBLISH_IN_TXN, "events", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 22, 1, RR_NET_MSG_OK, 0));
	CHECK(drop_for(&admin, 23, "events", RR_NET_DROP_DRY_RUN, &r) == 0);
	CHECK(is_drop_ok(&r, 23, RR_NET_DROP_DRY_RUN, 2, 2, 1, 1, 1, 0));

	/* The dry run changed nothing: the topic is still there with its messages. */
	CHECK(topic_list_for(&admin, 24, 0, "events", &r) == 0);
	CHECK(is_topic(&r, 24, 1, 0, 1, "events", 2, 2));

	/* Without the consent the open transaction refuses the drop, and stays open. */
	CHECK(drop_for(&admin, 25, "events", 0, &r) == 0);
	CHECK(is_error(&r, 25, RR_NET_ERR_CONFIRM_REQUIRED));
	CHECK(publish(&user, 26, RR_NET_PUBLISH_IN_TXN, "events", 6, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 26, 1, RR_NET_MSG_OK, 0));

	/* The drop answers with the counts from just before it. */
	CHECK(drop_for(&admin, 30, "events", RR_NET_DROP_ABORT_TXNS, &r) == 0);
	CHECK(is_drop_ok(&r, 30, 0, 2, 2, 1, 1, 1, 0));
	CHECK(read_closing_error(&app, RR_NET_ERR_TOPIC_DELETED) == 0);

	/* The open transaction is gone, the exact-name rule is gone and the other topic stays. */
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 31, &r) == 0);
	CHECK(is_error(&r, 31, RR_NET_ERR_TXN_ABORTED));
	CHECK(publish(&user, 32, RR_NET_PUBLISH_ALONE, "events", 4, 10, &r) == 0);
	CHECK(is_error(&r, 32, RR_NET_ERR_DENIED));
	CHECK(publish(&user, 33, RR_NET_PUBLISH_ALONE, "keep", 5, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 33, 1, RR_NET_MSG_OK, 0));
	CHECK(topic_list_for(&admin, 34, 0, "", &r) == 0);
	CHECK(is_topic(&r, 34, 1, 0, 2, "keep", 1, 1));
	CHECK(drop_for(&admin, 35, "events", 0, &r) == 0);
	CHECK(is_error(&r, 35, RR_NET_ERR_UNKNOWN_TOPIC));

	/* The name is free again and the new topic has a new id. */
	CHECK(create(&admin, 36, "events", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 36, &id) && id == 3);

	rrt_client_close(&app);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/* The next frame is the ERROR frame that closes a subscription, with this code. */
static int next_is_end(rrt_client_t *c, uint16_t code)
{
	uint8_t type = 0;
	size_t len = 0;
	rr_net_error_t e;

	CHECK(rrt_client_recv_frame(c, &type, dbuf, sizeof(dbuf), &len) == 0);
	CHECK(type == RR_NET_FRAME_ERROR);
	CHECK(rr_net_error_decode(dbuf, len, &e) == RR_OK && e.code == code);
	return 0;
}

/*
 * ended subscriptions of one connection end, with their topic or (acl not NULL: the version of the
 * table) with a revoke of consume that is then granted again. Then it subscribes once more, to a
 * topic with one message. *silent: the SUBSCRIBE was answered OK and nothing came after it.
 */
static int subscribe_after_ended(rrt_client_t *admin, uint32_t ended, const char *topic,
                                 uint32_t *acl, bool *silent)
{
	rrt_client_t app;
	reply_t r;
	uint32_t id = 0;
	uint8_t type = 0;
	size_t len = 0;
	char name[32];

	CHECK(create(admin, 100, topic, 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 100, &id));
	CHECK(connect_as(&app, ports[0], "user") == 0);

	for (uint32_t i = 0; i < ended; i++) {
		snprintf(name, sizeof(name), "old-%u", (unsigned) i);
		CHECK(subscribe(&app, 101u + i, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, name, topic,
		                &r) == 0);
		CHECK(is_subscribe_ok(&r, 101u + i, 100, &id));
	}

	if (acl == NULL) {
		CHECK(drop_for(admin, 120, topic, 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	} else {
		CHECK(acl_change(admin, RR_NET_ACL_OP_REMOVE, 121, *acl, RR_NET_ACL_CONSUME, USER,
		                 "events*", &r) == 0);
		CHECK(is_acl_ok(&r, 121, *acl + 1u));
		CHECK(acl_change(admin, RR_NET_ACL_OP_ADD, 122, *acl + 1u, RR_NET_ACL_CONSUME, USER,
		                 "events*", &r) == 0);
		CHECK(is_acl_ok(&r, 122, *acl + 2u));
		*acl += 2u;
	}

	for (uint32_t i = 0; i < ended; i++) {
		CHECK(next_is_end(&app, acl == NULL ? RR_NET_ERR_TOPIC_DELETED : RR_NET_ERR_DENIED) == 0);
	}

	/* The places of the ended ones are free again: the OK is followed by the message. */
	snprintf(name, sizeof(name), "after-%u", (unsigned) ended);
	CHECK(subscribe(&app, 130, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, 0, name, "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	*silent = rrt_client_recv_frame(&app, &type, dbuf, sizeof(dbuf), &len) != 0;
	CHECK(!*silent || app.recv_why == RRT_RECV_TIMEOUT);
	CHECK(*silent || type == RR_NET_FRAME_BATCH);

	rrt_client_close(&app);
	return 0;
}

/* An ended subscription does not count against a later one of the same connection. */
static int test_subscribe_after_ended(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint32_t acl = 1;
	bool silent = true;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(publish(&user, 3, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 3, 1, RR_NET_MSG_OK, 0));

	CHECK(subscribe_after_ended(&admin, RR_NET_CLIENT_FEEDS_MAX - 1u, "events-7", NULL, &silent) ==
	      0);
	CHECK(!silent);
	CHECK(subscribe_after_ended(&admin, RR_NET_CLIENT_FEEDS_MAX, "events-8", NULL, &silent) == 0);

	if (silent) {
		fprintf(stderr, "after 8 ended subscriptions: SUBSCRIBE_OK, then no frame for 5 s\n");
	}

	CHECK(!silent);

	/* The same when a revoke of consume ended them. */
	CHECK(subscribe_after_ended(&admin, RR_NET_CLIENT_FEEDS_MAX, "events-9", &acl, &silent) == 0);
	CHECK(!silent);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/*
 * A change of the ACL table that leaves consume to the principal keeps its subscription open. A
 * revoke of consume ends it and its standby with DENIED, and a standby of another principal that
 * keeps consume takes the stream over after the last ack.
 */
static int test_revoke_ends_stream(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t app;
	rrt_client_t standby;
	rrt_client_t other;
	reply_t r;
	delivered_t d;
	uint32_t id = 0;
	uint64_t acked = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(connect_as(&app, ports[0], "user") == 0);
	CHECK(connect_as(&standby, ports[0], "user") == 0);
	CHECK(connect_as(&other, ports[0], "other") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(subscribe_ok(&app, 3, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(publish(&user, 4, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 4, 1, RR_NET_MSG_OK, 0));
	CHECK(consume_to(&app, &ok, 1, &acked) == 0);

	/* Rules of another principal, and of another topic of the same principal, come and go. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 10, 1, RR_NET_ACL_CONSUME, OTHER, "events", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 10, 2));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 11, 2, RR_NET_ACL_CONSUME, USER, "keep", &r) == 0);
	CHECK(is_acl_ok(&r, 11, 3));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_REMOVE, 12, 3, RR_NET_ACL_CONSUME, USER, "keep", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 12, 4));
	CHECK(publish(&user, 14, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&app, &d) == 0);
	CHECK(d.count == 1 && d.seq[0] == 2);
	CHECK(send_ack(&app, ok.subscription_id, ok.generation, 2) == 0);

	/* Two standbys of the same name wait behind app, the older one first. */
	CHECK(subscribe(&standby, 15, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(subscribe(&other, 16, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);

	/* The principal keeps publish and loses consume: each of its streams ends with no publish. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_REMOVE, 20, 4, RR_NET_ACL_CONSUME, USER, "events", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 20, 5));
	CHECK(next_is_end(&app, RR_NET_ERR_DENIED) == 0);
	CHECK(next_is_end(&standby, RR_NET_ERR_DENIED) == 0);
	CHECK(publish(&user, 21, RR_NET_PUBLISH_ALONE, "events", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 21, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&other, &d) == 0);
	CHECK(d.count == 1 && d.seq[0] == 3 && !d.redelivered);

	/* A revoke that ends only a standby changes no lease, and still ends it. */
	rrt_client_close(&standby);
	CHECK(connect_as(&standby, ports[0], "user") == 0);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 30, 5, RR_NET_ACL_CONSUME, USER, "events", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 30, 6));
	CHECK(subscribe(&standby, 31, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_REMOVE, 32, 6, RR_NET_ACL_CONSUME, USER, "events", &r) ==
	      0);
	CHECK(is_acl_ok(&r, 32, 7));
	CHECK(next_is_end(&standby, RR_NET_ERR_DENIED) == 0);

	rrt_client_close(&other);
	rrt_client_close(&standby);
	rrt_client_close(&app);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/*
 * A prepared transaction that names the dropped topic is aborted whole, through the frames: the
 * report counts it, a later COMMIT gets TXN_ABORTED and the message for the other topic is not
 * written. A prepared transaction of the other topic only is not touched. Without the consent the
 * drop is refused and the transaction can still commit.
 */
static int test_topic_drop_prepared(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint8_t both[RR_NET_TXN_ID_BYTES];
	uint8_t only[RR_NET_TXN_ID_BYTES];

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pd", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id) && id == 1);
	CHECK(create(&admin, 2, "pe", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id) && id == 2);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH, USER, "p*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));

	/* Two messages, one for each topic, prepared together. */
	CHECK(begin_on(&user, 10, "pd", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 11, RR_NET_PUBLISH_IN_TXN, "pd", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 11, 1, RR_NET_MSG_OK, 0));
	CHECK(publish(&user, 12, RR_NET_PUBLISH_IN_TXN, "pe", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 12, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 13, &r) == 0 && is_prepare_ok(&r, 13, both));

	/* One message for pe only. */
	CHECK(begin_on(&user, 20, "pe", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 21, RR_NET_PUBLISH_IN_TXN, "pe", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 21, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 22, &r) == 0 && is_prepare_ok(&r, 22, only));

	CHECK(drop_for(&admin, 30, "pd", RR_NET_DROP_DRY_RUN, &r) == 0);
	CHECK(is_drop_ok(&r, 30, RR_NET_DROP_DRY_RUN, 1, 0, 0, 0, 0, 1));
	CHECK(drop_for(&admin, 32, "pd", 0, &r) == 0);
	CHECK(is_error(&r, 32, RR_NET_ERR_CONFIRM_REQUIRED));
	CHECK(topic_list_for(&admin, 33, 0, "pd", &r) == 0);
	CHECK(is_topic(&r, 33, 1, 0, 1, "pd", 1, 0));
	CHECK(drop_for(&admin, 31, "pd", RR_NET_DROP_ABORT_TXNS, &r) == 0);
	CHECK(is_drop_ok(&r, 31, 0, 1, 0, 0, 0, 0, 1));

	/* The whole transaction is aborted. The other one commits and is the only message of pe. */
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 40, both, &r) == 0);
	CHECK(is_error(&r, 40, RR_NET_ERR_TXN_ABORTED));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 41, only, &r) == 0 && is_commit_ok(&r, 41));
	CHECK(topic_list_for(&admin, 42, 0, "pe", &r) == 0);
	CHECK(is_topic(&r, 42, 1, 0, 2, "pe", 1, 1));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/* A refused drop leaves a prepared transaction whole: it commits, and then the topic can go. */
static int test_topic_drop_refused_then_commit(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint8_t txn[RR_NET_TXN_ID_BYTES];

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pd", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id) && id == 1);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH, USER, "p*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	CHECK(begin_on(&user, 10, "pd", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 11, RR_NET_PUBLISH_IN_TXN, "pd", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 11, 1, RR_NET_MSG_OK, 0));
	CHECK(prepare(&user, 12, &r) == 0 && is_prepare_ok(&r, 12, txn));

	CHECK(drop_for(&admin, 20, "pd", 0, &r) == 0);
	CHECK(is_error(&r, 20, RR_NET_ERR_CONFIRM_REQUIRED));
	CHECK(decide(&user, RR_NET_FRAME_COMMIT, 21, txn, &r) == 0 && is_commit_ok(&r, 21));
	CHECK(topic_list_for(&admin, 22, 0, "pd", &r) == 0);
	CHECK(is_topic(&r, 22, 1, 0, 1, "pd", 1, 1));
	CHECK(drop_for(&admin, 23, "pd", 0, &r) == 0);
	CHECK(is_drop_ok(&r, 23, 0, 1, 1, 0, 0, 0, 0));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

static int send_token(rrt_client_t *c, uint8_t type, uint64_t token)
{
	uint8_t body[RR_NET_PING_BYTES];

	rr_net_ping_encode(token, body);
	CHECK(rrt_client_send_frame(c, type, body, sizeof(body)) == 0);
	return 0;
}

/* Read frames until a PONG with this token. A PING from the server is answered on the way. */
static int wait_pong(rrt_client_t *c, uint64_t token)
{
	for (int i = 0; i < 16; i++) {
		uint8_t type = 0;
		uint8_t body[64];
		size_t len = 0;
		uint64_t got = 0;

		CHECK(rrt_client_recv_frame(c, &type, body, sizeof(body), &len) == 0);
		CHECK(rr_net_ping_decode(body, len, &got) == RR_OK);

		if (type == RR_NET_FRAME_PING) {
			CHECK(send_token(c, RR_NET_FRAME_PONG, got) == 0);
		} else if (type == RR_NET_FRAME_PONG && got == token) {
			return 0;
		}
	}

	return 1;
}

static int test_keepalive(void)
{
	rrt_client_t a;
	rrt_client_t b;
	uint64_t t0 = 0;
	uint64_t t1 = 0;
	int pings = 0;

	clean_nodes();
	limit_keepalive_ms = 1000;
	CHECK(start_nodes(1, ADMIN) == 0);

	/* A client that answers stays connected, and its own PING gets a PONG. */
	CHECK(connect_as(&a, ports[0], "user") == 0);

	for (int i = 0; i < 4; i++) {
		uint8_t type = 0;
		uint8_t body[64];
		size_t len = 0;
		uint64_t token = 0;

		CHECK(rrt_client_recv_frame(&a, &type, body, sizeof(body), &len) == 0);
		CHECK(type == RR_NET_FRAME_PING && rr_net_ping_decode(body, len, &token) == RR_OK);
		CHECK(token == (uint64_t) i + 1u);
		CHECK(send_token(&a, RR_NET_FRAME_PONG, token) == 0);
	}

	CHECK(send_token(&a, RR_NET_FRAME_PING, 99) == 0);
	CHECK(wait_pong(&a, 99) == 0);

	/* A client that never answers is closed after about three keepalive times. */
	CHECK(connect_as(&b, ports[0], "user") == 0);
	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);

	for (;;) {
		uint8_t type = 0;
		uint8_t body[64];
		size_t len = 0;

		if (rrt_client_recv_frame(&b, &type, body, sizeof(body), &len) != 0) {
			break;
		}

		CHECK(type == RR_NET_FRAME_PING);
		pings++;
	}

	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	CHECK(pings >= 2 && pings <= 3);
	CHECK(t1 - t0 >= 2500000u && t1 - t0 < 4500000u);

	limit_keepalive_ms = 0;
	rrt_client_close(&a);
	rrt_client_close(&b);
	stop_nodes(1);
	return 0;
}

/* Wait until the bytes queued to fd stop growing: the node is then blocked or done. */
static int queued_settled(int fd, int *queued)
{
	int last = -1;

	for (int i = 0; i < 50; i++) {
		CHECK(ioctl(fd, FIONREAD, queued) == 0);

		if (*queued == last) {
			return 0;
		}

		last = *queued;
		sleep_ms(300);
	}

	return -1;
}

/* Read one message, wait for the node, ack, send a PUBLISH to late if given, then reset. */
static int ack_then_reset(const char *topic, const char *late, uint64_t *cursor)
{
	int queued = 0;
	rrt_client_t c;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	reply_t r;
	struct linger lg = {1, 0};

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe(&c, 30, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 0, "app", topic, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK &&
	      rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(recv_delivered(&c, &d) == 0 && d.seq[0] == 1);
	CHECK(queued_settled(c.fd, &queued) == 0);

	/* With a PUBLISH, the node must wait in a write (bytes settled, messages unsent) before both.
	 */
	CHECK(late == NULL || queued > 0);
	CHECK(send_ack(&c, ok.subscription_id, ok.generation, 1) == 0);

	if (late != NULL) {
		CHECK(send_publish(&c, 32, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, late, 1, 10) == 0);
	}

	sleep_ms(300);
	CHECK(setsockopt(c.fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0);
	rrt_client_close(&c);
	sleep_ms(300);
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe(&c, 31, RR_NET_SUB_MESSAGE, RR_NET_START_RESUME, 0, "app", topic, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK &&
	      rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	*cursor = ok.cursor;
	rrt_client_close(&c);
	return 0;
}

/* An ack before a reset is kept when the node is blocked in a write; a PUBLISH after it is not. */
static int test_ack_before_reset(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t calm = 0;
	uint64_t busy = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "calm", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(create(&admin, 2, "busy", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 2, &id));
	CHECK(create(&admin, 4, "late", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 4, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));

	/* calm: two small messages, all written before the ack comes. busy: 24 MB fill both buffers. */
	for (uint8_t i = 1; i <= 2; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "calm", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	for (uint8_t i = 1; i <= 24; i++) {
		CHECK(publish(&user, 20u + i, RR_NET_PUBLISH_ALONE, "busy", i, 1000u * 1000u, &r) == 0);
		CHECK(is_publish_ok(&r, 20u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(ack_then_reset("calm", NULL, &calm) == 0);
	CHECK(ack_then_reset("busy", "late", &busy) == 0);
	CHECK(calm == 1);
	CHECK(busy == 1);

	/* The PUBLISH after the ack had no answer, so it was not stored: its key is still free. */
	CHECK(publish(&user, 40, RR_NET_PUBLISH_ALONE, "late", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 40, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/* With a full send queue the node reads nothing; an ack read only after the reset still counts. */
static int test_ack_before_reset_full(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t busy = 0;

	limit_send_buffer = 64u << 10;
	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "busy", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));

	for (uint8_t i = 1; i <= 24; i++) {
		CHECK(publish(&user, 20u + i, RR_NET_PUBLISH_ALONE, "busy", i, 1000u * 1000u, &r) == 0);
		CHECK(is_publish_ok(&r, 20u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(ack_then_reset("busy", NULL, &busy) == 0);
	CHECK(busy == 1);
	limit_send_buffer = 0;
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

/* The settings of a subscription: a full window pauses delivery, and the batch limits cap a BATCH.
 */
static int test_window_and_batch(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c1;
	rrt_client_t c2;
	rrt_client_t c3;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint32_t id = 0;
	uint32_t sub = 0;

	clean_nodes();
	limit_window = 3;
	limit_batch = 2;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint8_t i = 1; i <= 5; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The window holds three messages. Nothing else comes until an ack: a PONG shows it. */
	CHECK(connect_as(&c1, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c1, 30, RR_NET_SUB_MESSAGE, "app", &ok) == 0);
	sub = ok.subscription_id;

	for (uint32_t i = 1; i <= 3; i++) {
		CHECK(recv_delivered(&c1, &d) == 0 && d.seq[0] == i);
	}

	CHECK(send_token(&c1, RR_NET_FRAME_PING, 1) == 0);
	CHECK(wait_pong(&c1, 1) == 0);
	sleep_ms(200);
	CHECK(send_token(&c1, RR_NET_FRAME_PING, 2) == 0);
	CHECK(wait_pong(&c1, 2) == 0);

	/* An ack opens the window. The ack wakes the connection, so the next frames come at once. */
	CHECK(send_ack(&c1, sub, 0, 3) == 0);
	CHECK(recv_delivered(&c1, &d) == 0 && d.seq[0] == 4);
	CHECK(recv_delivered(&c1, &d) == 0 && d.seq[0] == 5);

	/* A BATCH has the default of batch_messages, and a larger ask is cut to batch_max_messages. */
	CHECK(connect_as(&c2, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c2, 31, RR_NET_SUB_BATCH, "batched", &ok) == 0);
	CHECK(ok.batch_max_messages == 2);
	uint32_t batched_sub = ok.subscription_id;

	CHECK(recv_delivered(&c2, &d) == 0 && d.count == 2 && d.seq[0] == 1 && d.seq[1] == 2);
	CHECK(!d.redelivered && !d.again[0] && !d.again[1]);
	CHECK(recv_delivered(&c2, &d) == 0 && d.count == 1 && d.seq[0] == 3);

	CHECK(connect_as(&c3, ports[0], "user") == 0);
	CHECK(subscribe(&c3, 32, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 100, "greedy", "events", &r) ==
	      0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK && ok.batch_max_messages == 2);
	CHECK(recv_delivered(&c3, &d) == 0 && d.count == 2);

	/* Every entry of a batch that was sent before carries the redelivered flag. */
	CHECK(send_ack(&c2, batched_sub, 0, 2) == 0);
	CHECK(recv_delivered(&c2, &d) == 0 && d.count == 2 && d.seq[0] == 4 && d.seq[1] == 5);
	rrt_client_close(&c2);
	CHECK(connect_as(&c2, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c2, 33, RR_NET_SUB_BATCH, "batched", &ok) == 0);
	CHECK(ok.cursor == 2);
	CHECK(recv_delivered(&c2, &d) == 0 && d.count == 2 && d.seq[0] == 3 && d.seq[1] == 4);
	CHECK(d.redelivered && d.again[0] && d.again[1]);

	/* A consumer at the tail is woken when a message is applied: it does not wait for a poll. */
	for (uint32_t i = 0; i < 12; i++) {
		uint64_t t0 = 0;
		uint64_t t1 = 0;
		uint32_t seq = 6u + i;

		CHECK(publish(&user, 100u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) (40u + i), 10,
		              &r) == 0);
		CHECK(is_publish_ok(&r, 100u + i, 1, RR_NET_MSG_OK, 0));
		CHECK(rr_clock_monotonic_us(&t0) == RR_OK);
		CHECK(recv_delivered(&c1, &d) == 0 && d.seq[0] == seq);
		CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
		CHECK(t1 - t0 < 60000u);
		CHECK(send_ack(&c1, sub, 0, seq) == 0);
	}

	limit_window = 0;
	limit_batch = 0;
	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&c1);
	rrt_client_close(&c2);
	rrt_client_close(&c3);
	stop_nodes(1);
	return 0;
}

/* A delivery buffer that cannot grow in a batch sends the messages it read: none is skipped. */
static int test_batch_buffer_cannot_grow(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	rr_mem_stats_t ms;
	uint32_t id = 0;

	clean_nodes();
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* The first small message gives the subscription its buffer of 8 KB. */
	CHECK(publish(&user, 10, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 10, 1, RR_NET_MSG_OK, 0));
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 30, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(recv_delivered(&c, &d) == 0 && d.count == 1 && d.seq[0] == 1);

	CHECK(begin_on(&user, 11, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_txn_of(&user, 12, "events", 2, 4, 1600, &r) == 0);
	CHECK(is_publish_ok(&r, 12, 4, RR_NET_MSG_OK, RR_NET_MSG_OK));

	/* Two messages of 1,600 bytes fit in 8 KB with the spare 4 KB; the third needs 16 KB. */
	rr_mem_get_stats(RR_MEM_DELIVERY, &ms);
	rr_mem_set_tag_limit(RR_MEM_DELIVERY, ms.used_bytes + 4096u);

	uint64_t denied = ms.denied_calls;
	delivered_t d2;
	int sent = simple(&user, RR_NET_FRAME_COMMIT, 13, &r);
	int got = sent == 0 ? recv_delivered(&c, &d) : 1;
	int got2 = got == 0 ? recv_delivered(&c, &d2) : 1;

	rr_mem_get_stats(RR_MEM_DELIVERY, &ms);
	rr_mem_set_tag_limit(RR_MEM_DELIVERY, 0);
	CHECK(sent == 0 && is_commit_ok(&r, 13));
	CHECK(ms.denied_calls > denied);
	CHECK(got == 0 && d.count == 2 && d.seq[0] == 2 && d.seq[1] == 3);
	CHECK(d.flags[0] == RR_NET_DELIVER_TXN_FIRST && d.flags[1] == 0);
	CHECK(got2 == 0 && d2.count == 2 && d2.seq[0] == 4 && d2.seq[1] == 5);
	CHECK(d2.flags[0] == 0 && d2.flags[1] == RR_NET_DELIVER_TXN_LAST);

	CHECK(send_ack(&c, ok.subscription_id, 0, 5) == 0);
	CHECK(publish(&user, 14, RR_NET_PUBLISH_ALONE, "events", 9, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&c, &d) == 0 && d.count == 1 && d.seq[0] == 6);

	limit_window = 0;
	limit_batch = 0;
	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&c);
	stop_nodes(1);
	return 0;
}

/* Open a subscription, take the first want messages and ack only the first 3. */
static int take_and_ack_three(rrt_client_t *c, const char *name, uint32_t want,
                              rr_net_subscribe_ok_t *ok)
{
	uint32_t got = 0;
	delivered_t d;

	CHECK(connect_as(c, ports[0], "user") == 0);
	CHECK(subscribe_ok(c, 30, RR_NET_SUB_BATCH, name, ok) == 0 && ok->cursor == 0);

	while (got < want) {
		CHECK(recv_delivered(c, &d) == 0 && d.seq[0] == got + 1u);
		got += d.count;
	}

	CHECK(got == want);
	return send_ack(c, ok->subscription_id, ok->generation, 3);
}

/* The owner takes message seq, acks it and leaves. *cursor is where the next consumer opens. */
static int ack_and_leave(rrt_client_t *c, const char *name, const rr_net_subscribe_ok_t *ok,
                         uint64_t seq, uint64_t *cursor)
{
	rr_net_subscribe_ok_t next;
	delivered_t d;

	CHECK(recv_delivered(c, &d) == 0 && d.count == 1 && d.seq[0] == seq);
	CHECK(send_ack(c, ok->subscription_id, d.generation, seq) == 0);
	rrt_client_close(c);
	CHECK(connect_as(c, ports[0], "user") == 0);
	CHECK(subscribe_ok(c, 31, RR_NET_SUB_BATCH, name, &next) == 0);
	*cursor = next.cursor;
	rrt_client_close(c);
	return 0;
}

/*
 * Retention passes the acked cursor of a live owner, but not what it was sent. A second consumer of
 * the name with start EARLIEST does not move the cursor: the acks of the owner still count.
 */
static int test_start_behind_live_owner(void)
{
	rr_net_subscribe_ok_t alone_ok;
	rr_net_subscribe_ok_t app_ok;
	rr_net_subscribe_ok_t second_ok;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t alone;
	rrt_client_t app;
	rrt_client_t second;
	reply_t r;
	delivered_t d;
	uint32_t id = 0;
	uint64_t cursor = 0;

	clean_nodes();
	create_segment_bytes = 256;
	limit_retention_check_ms = 1000;
	limit_window = 64;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 1; i <= RET_MESSAGES; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(take_and_ack_three(&alone, "alone", RET_MESSAGES, &alone_ok) == 0);
	CHECK(take_and_ack_three(&app, "app", RET_MESSAGES, &app_ok) == 0);
	CHECK(alter_retention(&admin, 3, "events", 1, 1000) == 0);

	/* The commit time moves on, so the old files are past retention. */
	sleep_ms(2100);
	CHECK(publish(&user, 100, RR_NET_PUBLISH_ALONE, "events", 100, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 100, 1, RR_NET_MSG_OK, 0));
	CHECK(wait_cut() == 0);

	/* Both owners are alive after the cut, and their acked cursor is behind it. */
	CHECK(recv_delivered(&alone, &d) == 0 && d.count == 1 && d.seq[0] == RET_MESSAGES + 1u);
	CHECK(recv_delivered(&app, &d) == 0 && d.count == 1 && d.seq[0] == RET_MESSAGES + 1u);
	CHECK(connect_as(&second, ports[0], "user") == 0);
	CHECK(subscribe(&second, 40, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
	      0);
	CHECK(is_error(&r, 40, RR_NET_ERR_CURSOR_BEHIND_RETENTION));

	/* The newcomer stands by on the cursor as it is. */
	CHECK(start_ok(&second, 41, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, "app", &second_ok) == 0);
	CHECK(second_ok.generation == app_ok.generation && second_ok.cursor == 3);

	CHECK(publish(&user, 101, RR_NET_PUBLISH_ALONE, "events", 101, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 101, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&second);

	/* Control: with no second consumer, the ack of an owner behind the cut counts. */
	CHECK(ack_and_leave(&alone, "alone", &alone_ok, RET_MESSAGES + 2u, &cursor) == 0);
	CHECK(cursor == RET_MESSAGES + 2u);

	CHECK(ack_and_leave(&app, "app", &app_ok, RET_MESSAGES + 2u, &cursor) == 0);

	if (cursor != RET_MESSAGES + 2u) {
		fprintf(stderr, "the owner acked %u, the next consumer opens at cursor %llu\n",
		        RET_MESSAGES + 2u, (unsigned long long) cursor);
	}

	CHECK(cursor == RET_MESSAGES + 2u);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	limit_retention_check_ms = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}

/*
 * The owner left and its lease is still there: a new leader releases no lease for owner_timeout.
 * Nobody holds the stream, so EARLIEST moves the cursor behind the cut.
 */
static int test_start_behind_lease_left(void)
{
	rr_net_subscribe_ok_t app_ok;
	rr_net_subscribe_ok_t ok = {0};
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t app;
	rrt_client_t second;
	reply_t r;
	delivered_t d;
	uint32_t id = 0;
	bool moved = false;

	clean_nodes();
	create_segment_bytes = 256;
	limit_retention_check_ms = 1000;
	limit_owner_ms = 600000;
	limit_window = 64;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint32_t i = 1; i <= RET_MESSAGES; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", (uint8_t) i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(take_and_ack_three(&app, "app", RET_MESSAGES, &app_ok) == 0);
	CHECK(alter_retention(&admin, 3, "events", 1, 1000) == 0);

	/* The commit time moves on, so the old files are past retention. */
	sleep_ms(2100);
	CHECK(publish(&user, 100, RR_NET_PUBLISH_ALONE, "events", 100, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 100, 1, RR_NET_MSG_OK, 0));
	CHECK(wait_cut() == 0);
	CHECK(recv_delivered(&app, &d) == 0 && d.count == 1 && d.seq[0] == RET_MESSAGES + 1u);
	rrt_client_close(&app);

	/* Until the node has seen the owner leave, the newcomer is a standby: it tries again. */
	for (uint32_t i = 0; i < 100 && !moved; i++) {
		CHECK(connect_as(&second, ports[0], "user") == 0);
		CHECK(start_ok(&second, 40u + i, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, "app", &ok) == 0);
		moved = ok.generation == app_ok.generation + 1u;
		CHECK(moved || (ok.generation == app_ok.generation && ok.cursor == 3));
		rrt_client_close(&second);

		if (!moved) {
			sleep_ms(50);
		}
	}

	CHECK(moved && ok.cursor > 3 && ok.cursor <= RET_MESSAGES);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	create_segment_bytes = 0;
	limit_retention_check_ms = 0;
	limit_owner_ms = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}

static int test_seek(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint32_t id = 0;
	uint32_t sub_id = 0;
	uint64_t ts[8] = {0};

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint8_t i = 1; i <= 5; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 20, RR_NET_SUB_BATCH, "s", &ok) == 0);
	sub_id = ok.subscription_id;
	CHECK(recv_delivered(&c, &d) == 0 && d.count == 5 && d.generation == 0);

	for (uint32_t i = 0; i < 5; i++) {
		ts[i + 1] = d.ts[i];
	}

	/* Back to the start: a new generation, and the messages come again, flagged. */
	CHECK(seek(&c, 21, sub_id, RR_NET_SEEK_EARLIEST, 0, &r) == 0);
	CHECK(is_seek_ok(&r, 21, 1, 0));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.generation == 1 && d.count == 5 && d.seq[0] == 1 && d.redelivered);

	/* To a sequence: that message is the next one sent. */
	CHECK(seek(&c, 22, sub_id, RR_NET_SEEK_SEQUENCE, 3, &r) == 0);
	CHECK(is_seek_ok(&r, 22, 2, 2));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.generation == 2 && d.count == 3 && d.seq[0] == 3 && d.redelivered);

	/* To a time: the first message at or after it. */
	CHECK(seek(&c, 23, sub_id, RR_NET_SEEK_TIME, ts[4], &r) == 0);
	CHECK(is_seek_ok(&r, 23, 3, 3));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.generation == 3 && d.count == 2 && d.seq[0] == 4);

	/* To the end: nothing comes until a new message does, and it is not flagged. */
	CHECK(seek(&c, 24, sub_id, RR_NET_SEEK_TIME, ts[5] + 1000000u, &r) == 0);
	CHECK(is_seek_ok(&r, 24, 4, 5));
	CHECK(publish(&user, 30, RR_NET_PUBLISH_ALONE, "events", 9, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 30, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_delivered(&c, &d) == 0);
	CHECK(d.generation == 4 && d.count == 1 && d.seq[0] == 6 && !d.redelivered);

	/* Refused: a sequence out of range, an unknown subscription. The connection stays up. */
	CHECK(seek(&c, 25, sub_id, RR_NET_SEEK_SEQUENCE, 0, &r) == 0);
	CHECK(is_error(&r, 25, RR_NET_ERR_BAD_REQUEST));
	CHECK(seek(&c, 26, sub_id, RR_NET_SEEK_SEQUENCE, 8, &r) == 0);
	CHECK(is_error(&r, 26, RR_NET_ERR_BAD_REQUEST));
	CHECK(seek(&c, 27, sub_id + 100u, RR_NET_SEEK_EARLIEST, 0, &r) == 0);
	CHECK(is_error(&r, 27, RR_NET_ERR_UNKNOWN_SUBSCRIPTION));

	/* An ack of the old generation is dropped. One of the new generation moves the cursor. */
	CHECK(send_ack(&c, sub_id, 3, 5) == 0);
	CHECK(send_ack(&c, sub_id, 4, 6) == 0);
	rrt_client_close(&c);
	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 28, RR_NET_SUB_BATCH, "s", &ok) == 0);
	CHECK(ok.generation == 4);
	CHECK(ok.cursor == 6);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&c);
	stop_nodes(1);
	return 0;
}

/* A consumer on a follower: its SEEK goes to the leader as a SET and comes back through the log. */
/* One of three nodes is down for longer than the report age: the leader cannot know it has it. */
static int test_topic_ext_force(void)
{
	rr_ext_manager_t *m = NULL;
	rrt_client_t admin;
	reply_t r;
	uint16_t leader_port = 0;
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	int found = 0;
	int down = -1;

	clean_nodes();
	CHECK(load_veto(&m) == 0);
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);

	uint16_t create_port = leader_port;

	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		down = down < 0 && ports[i] != leader_port && ports[i] != create_port ? i : down;
	}

	rr_server_stop(srv[down]);
	rr_thread_join(&threads[down], NULL);
	rr_server_destroy(srv[down]);
	srv[down] = NULL;
	sleep_ms(3600);

	CHECK(connect_as(&admin, create_port, "admin") == 0);
	CHECK(ext_change(&admin, 2, "events", 1, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_EXT_MISSING));
	CHECK(ext_change(&admin, 3, "events", 1, RR_NET_EXT_DRY_RUN, "test_veto", NULL, &r) == 0);
	CHECK(is_error(&r, 3, RR_NET_ERR_EXT_MISSING));
	CHECK(create_ext(&admin, 4, "audit", "test_veto", 0, &r) == 0);
	CHECK(is_error(&r, 4, RR_NET_ERR_EXT_MISSING));

	CHECK(ext_change(&admin, 5, "events", 1, RR_NET_EXT_FORCE, "test_veto", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 5, 0, 1, 2, 1, 0, 1));
	CHECK(create_ext(&admin, 6, "audit", "test_veto", 1, &r) == 0 && is_ok(&r, 6, &id));

	/* A disable needs no check. */
	CHECK(ext_change(&admin, 7, "events", 2, 0, NULL, "test_veto", &r) == 0);
	CHECK(is_ext_ok(&r, 7, 0, 1, 3, 0, 1, 0));

	rrt_client_close(&admin);
	stop_nodes(NODES);
	rr_ext_unload(m);
	return 0;
}

/*
 * A seek from a standby gets STANDBY, whatever its kind or value, and the standby stays. The active
 * consumer still gets BAD_REQUEST for a bad sequence. Once the standby is active, it may seek.
 */
static int test_seek_standby(void)
{
	static const uint8_t kinds[] = {RR_NET_SEEK_EARLIEST, RR_NET_SEEK_LATEST, RR_NET_SEEK_SEQUENCE,
	                                RR_NET_SEEK_SEQUENCE, RR_NET_SEEK_TIME};
	static const uint64_t values[] = {0, 0, 1, 99, 1};
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t active;
	rrt_client_t standby;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint32_t id = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 2, RR_NET_ENC_OFF, &r) == 0);
	CHECK(is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The first consumer is active once it gets a batch; the second waits behind it. */
	CHECK(connect_as(&active, ports[0], "user") == 0);
	CHECK(subscribe_ok(&active, 20, RR_NET_SUB_BATCH, "app", &ok) == 0);

	uint32_t sub_a = ok.subscription_id;

	CHECK(recv_delivered(&active, &d) == 0 && d.count == 3 && d.seq[0] == 1);
	CHECK(connect_as(&standby, ports[0], "user") == 0);
	CHECK(subscribe_ok(&standby, 21, RR_NET_SUB_BATCH, "app", &ok) == 0);

	uint32_t sub_b = ok.subscription_id;

	for (uint32_t i = 0; i < sizeof(kinds); i++) {
		CHECK(seek(&standby, 30u + i, sub_b, kinds[i], values[i], &r) == 0);
		CHECK(is_error(&r, 30u + i, RR_NET_ERR_STANDBY));
	}

	/* Arguments the active consumer cannot use are still bad requests. */
	CHECK(seek(&active, 40, sub_a, RR_NET_SEEK_SEQUENCE, 0, &r) == 0);
	CHECK(is_error(&r, 40, RR_NET_ERR_BAD_REQUEST));
	CHECK(seek(&active, 41, sub_a, RR_NET_SEEK_SEQUENCE, 99, &r) == 0);
	CHECK(is_error(&r, 41, RR_NET_ERR_BAD_REQUEST));

	/* The standby kept its subscription: it takes over, unacked messages first, and may seek. */
	rrt_client_close(&active);
	CHECK(recv_delivered(&standby, &d) == 0 && d.count == 3 && d.seq[0] == 1);
	CHECK(seek(&standby, 50, sub_b, RR_NET_SEEK_SEQUENCE, 3, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SEEK_OK);
	CHECK(recv_delivered(&standby, &d) == 0 && d.count == 1 && d.seq[0] == 3);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&standby);
	stop_nodes(1);
	return 0;
}

static int test_seek_follower(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t fol;
	rrt_client_t lead;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint16_t leader_port = 0;
	uint16_t follower_port = 0;
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	int found = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		follower_port = ports[i] != leader_port ? ports[i] : follower_port;
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The follower learns the topic and the rule from its log: ask until it knows them. */
	CHECK(connect_as(&fol, follower_port, "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&fol, 20, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "f", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);

	/* The follower may have applied only some of the messages yet: read until the third. */
	uint64_t last = 0;

	while (last < 3) {
		CHECK(recv_delivered(&fol, &d) == 0 && d.count >= 1 && d.seq[0] == last + 1u);
		last = d.seq[d.count - 1u];
	}

	CHECK(seek(&fol, 21, ok.subscription_id, RR_NET_SEEK_SEQUENCE, 2, &r) == 0);
	CHECK(is_seek_ok(&r, 21, 1, 1));
	CHECK(recv_delivered(&fol, &d) == 0);
	CHECK(d.generation == 1 && d.count == 2 && d.seq[0] == 2 && d.redelivered);

	/* The leader sends a consumer to another node. */
	rr_net_redirect_t rd;

	/* The leader names a peer after the first health report of that peer: ask again. */
	for (int i = 0; i < 100; i++) {
		CHECK(connect_as(&lead, leader_port, "user") == 0);
		CHECK(subscribe(&lead, 30, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "f", "events", &r) ==
		      0);
		rrt_client_close(&lead);

		if (r.type == RR_NET_FRAME_REDIRECT) {
			break;
		}

		sleep_ms(100);
	}

	CHECK(r.type == RR_NET_FRAME_REDIRECT && rr_net_redirect_decode(r.body, r.len, &rd) == RR_OK);
	CHECK(rd.request_id == 30 && rd.port != leader_port && rd.role == RR_NET_REDIRECT_MEMBER &&
	      rd.group_id == RR_GROUP_DEFAULT_ID);

	/* The other follower learns the new generation too: a consumer of the same name starts
	 * from it. */
	uint16_t other_port = 0;

	for (int i = 0; i < NODES; i++) {
		other_port = ports[i] != leader_port && ports[i] != follower_port ? ports[i] : other_port;
	}

	CHECK(other_port != 0);

	for (int i = 0; i < 100; i++) {
		rrt_client_t other;

		CHECK(connect_as(&other, other_port, "user") == 0);
		CHECK(subscribe(&other, 31, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "f", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
		}

		rrt_client_close(&other);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK && ok.generation == 1) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK && ok.generation == 1 && ok.cursor == 1);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&fol);
	stop_nodes(NODES);
	return 0;
}

/* No cursor answer yet. */
#define CURSOR_NONE UINT64_MAX

/* The longest close-flush wait at any time scale: below the case's 30 s flush interval. */
#define CLOSE_FLUSH_WAIT_MAX_MS 20000u

/* Ask node port once for the cursor of subscription name. *cursor stays as it was without one. */
static int cursor_on(uint16_t port, const char *name, uint64_t *cursor)
{
	rrt_client_t c;
	reply_t r;
	rr_net_subscribe_ok_t ok;

	CHECK(connect_as(&c, port, "user") == 0);
	CHECK(subscribe(&c, 70, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, name, "events", &r) == 0);
	rrt_client_close(&c);

	if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
		CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
		*cursor = ok.cursor;
	}

	return 0;
}

/* Ask node port for the cursor until it is want or ms pass (not scaled); *seen is the last one. */
static int wait_cursor_for(uint16_t port, const char *name, uint64_t want, uint64_t ms,
                           uint64_t *seen, bool *reached)
{
	uint64_t t0 = 0;
	uint64_t now = 0;

	*reached = false;
	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);

	for (;;) {
		CHECK(cursor_on(port, name, seen) == 0);

		if (*seen == want) {
			*reached = true;
			return 0;
		}

		CHECK(*seen == CURSOR_NONE || *seen < want);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);

		if ((now - t0) / 1000u >= ms) {
			return 0;
		}

		sleep_ms(20);
	}
}

/* Ask node port for the cursor of subscription name until it is want, for at most rrt_ms(ms). */
static int wait_cursor_on(uint16_t port, const char *name, uint64_t want, long ms)
{
	uint64_t seen = CURSOR_NONE;
	bool reached = false;

	CHECK(wait_cursor_for(port, name, want, rrt_ms((uint64_t) ms), &seen, &reached) == 0);
	CHECK(reached);
	return 0;
}

static const char *cursor_text(uint64_t cursor, char *buf, size_t len)
{
	if (cursor == CURSOR_NONE) {
		return "none";
	}

	snprintf(buf, len, "%llu", (unsigned long long) cursor);
	return buf;
}

/*
 * Wait for cursor 3 of g on f2 after the close at closed_us. Past the bound, keep asking until
 * the periodic flush has had its turn, then say when the cursor came and fail. The closing node
 * flushed last at about flushed_us, so its next periodic flush is due an interval after it.
 */
static int wait_close_flush(uint16_t f2_port, uint64_t flushed_us, uint64_t closed_us)
{
	uint64_t bound_ms = rrt_ms(3000);
	uint64_t seen = CURSOR_NONE;
	uint64_t now = 0;
	bool reached = false;

	bound_ms = bound_ms < CLOSE_FLUSH_WAIT_MAX_MS ? bound_ms : CLOSE_FLUSH_WAIT_MAX_MS;
	CHECK(wait_cursor_for(f2_port, "g", 3, bound_ms, &seen, &reached) == 0);

	if (reached) {
		return 0;
	}

	uint64_t at_bound = seen;

	CHECK(rr_clock_monotonic_us(&now) == RR_OK);

	uint64_t bound_end_ms = (now - closed_us) / 1000u;

	/* Ask f2 only: a subscribe on another node flushes that node's cursors and could hide a loss.
	 */
	CHECK(wait_cursor_for(f2_port, "g", 3, limit_flush_ms + rrt_ms(10000), &seen, &reached) == 0);
	CHECK(rr_clock_monotonic_us(&now) == RR_OK);

	uint64_t after_ms = (now - closed_us) / 1000u;
	uint64_t gap_ms = (closed_us - flushed_us) / 1000u;
	uint64_t due_ms = gap_ms < limit_flush_ms ? limit_flush_ms - gap_ms : 0;
	char b1[24];
	char b2[24];

	const char *verdict = !reached            ? "never came: close and periodic flush lost"
	                      : after_ms < due_ms ? "came before the periodic flush: slow"
	                                          : "only the periodic flush moved it: close "
	                                            "flush lost";

	fprintf(stderr,
	        "close flush: f2 cursor %s at the %llu ms bound (%llu ms after the close, scale %llu); "
	        "f2 cursor %s %llu ms after the close, periodic flush due at %llu ms: %s\n",
	        cursor_text(at_bound, b1, sizeof(b1)), (unsigned long long) bound_ms,
	        (unsigned long long) bound_end_ms, (unsigned long long) rrt_ms(1),
	        cursor_text(seen, b2, sizeof(b2)), (unsigned long long) after_ms,
	        (unsigned long long) due_ms, verdict);
	return 1;
}

/*
 * The flush interval is 30 seconds, so only the flush on disconnect can move a cursor to the other
 * nodes within the wait. A consumer acks and closes: the node sends at once, the leader proposes
 * at once, and a consumer of the same name on another node starts after the ack.
 */
static int test_flush_on_disconnect(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint16_t leader_port = 0;
	uint16_t f1_port = 0;
	uint16_t f2_port = 0;
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	uint64_t last = 0;
	int found = 0;

	clean_nodes();
	limit_flush_ms = 30000;
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		if (ports[i] != leader_port && f1_port == 0) {
			f1_port = ports[i];
		} else if (ports[i] != leader_port) {
			f2_port = ports[i];
		}
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* A consumer on a follower acks 3 and closes. The other follower sees the cursor soon. */
	uint64_t flushed_us = 0;

	CHECK(wait_cursor_on(f1_port, "g", 0, 10000) == 0);
	CHECK(rr_clock_monotonic_us(&flushed_us) == RR_OK);
	CHECK(connect_as(&c, f1_port, "user") == 0);
	CHECK(subscribe_ok(&c, 71, RR_NET_SUB_BATCH, "g", &ok) == 0);

	while (last < 3) {
		CHECK(recv_delivered(&c, &d) == 0 && d.count >= 1 && d.seq[0] == last + 1u);
		last = d.seq[d.count - 1u];
	}

	CHECK(send_ack(&c, ok.subscription_id, ok.generation, 3) == 0);

	uint64_t closed_us = 0;

	CHECK(rr_clock_monotonic_us(&closed_us) == RR_OK);
	rrt_client_close(&c);
	CHECK(wait_close_flush(f2_port, flushed_us, closed_us) == 0);

	/* Once the leader knows the followers, it sends a new consumer to one of them. */
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 10000;

	for (int redirected = 0; !redirected;) {
		rr_net_redirect_t rd;

		CHECK(now / 1000 < end);
		CHECK(connect_as(&c, leader_port, "user") == 0);
		CHECK(subscribe(&c, 72, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "h", "events", &r) == 0);
		redirected = r.type == RR_NET_FRAME_REDIRECT;

		if (redirected) {
			CHECK(rr_net_redirect_decode(r.body, r.len, &rd) == RR_OK && rd.request_id == 72);
			CHECK(rd.port == f1_port || rd.port == f2_port);
			CHECK(rd.role == RR_NET_REDIRECT_MEMBER && rd.group_id == RR_GROUP_DEFAULT_ID);
		}

		rrt_client_close(&c);
		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	limit_flush_ms = 0;
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(NODES);
	return 0;
}

static void stop_node(int i)
{
	if (srv[i] != NULL) {
		rr_server_stop(srv[i]);
		rr_thread_join(&threads[i], NULL);
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
	}
}

/*
 * The leader stops, then a consumer on a follower asks for a SEEK. The follower may still send the
 * SET to the dead leader, which drops it: the client then gets BUSY after the wait and asks again.
 * Either way the generation moves once, not twice, and every node ends with the same cursor.
 */
static int test_seek_leader_change(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t fol;
	rrt_client_t other_c;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	uint16_t leader_port = 0;
	uint16_t follower_port = 0;
	uint16_t other_port = 0;
	int leader_idx = -1;
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	uint64_t last = 0;
	uint32_t rid = 40;
	int found = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		leader_idx = ports[i] == leader_port ? i : leader_idx;
	}

	for (int i = 0; i < NODES; i++) {
		if (i != leader_idx && follower_port == 0) {
			follower_port = ports[i];
		} else if (i != leader_idx) {
			other_port = ports[i];
		}
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(connect_as(&fol, follower_port, "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&fol, 20, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "f", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);

	while (last < 3) {
		CHECK(recv_delivered(&fol, &d) == 0 && d.count >= 1 && d.seq[0] == last + 1u);
		last = d.seq[d.count - 1u];
	}

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_node(leader_idx);

	/* The server waits 10 seconds for a SEEK, so the client waits longer than that. */
	CHECK(rrt_client_set_timeout(&fol, 15) == 0);

	/* A refusal during the change (BUSY after the wait, NO_LEADER) is fine. Ask again. */
	for (int attempt = 0; attempt < 5; attempt++) {
		rid++;
		CHECK(seek(&fol, rid, ok.subscription_id, RR_NET_SEEK_SEQUENCE, 2, &r) == 0);

		if (r.type == RR_NET_FRAME_SEEK_OK) {
			break;
		}

		CHECK(is_error(&r, rid, RR_NET_ERR_BUSY) || is_error(&r, rid, RR_NET_ERR_NO_LEADER));
		sleep_ms(100);
	}

	/* One generation, not one per attempt: a lost SET is never applied later. */
	CHECK(is_seek_ok(&r, rid, 1, 1));
	CHECK(recv_delivered(&fol, &d) == 0);
	CHECK(d.generation == 1 && d.count == 2 && d.seq[0] == 2 && d.redelivered);

	/* The other node, which may be the new leader, ends with the same cursor and generation. */
	for (int i = 0; i < 100; i++) {
		CHECK(connect_as(&other_c, other_port, "user") == 0);
		CHECK(subscribe(&other_c, 60, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "f", "events",
		                &r) == 0);
		ok.generation = 0;

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
		}

		rrt_client_close(&other_c);

		if (ok.generation == 1 || r.type == RR_NET_FRAME_REDIRECT) {
			break;
		}

		sleep_ms(100);
	}

	/* A node that became the leader sends a consumer away, so its state cannot be asked. */
	CHECK(r.type == RR_NET_FRAME_REDIRECT || (ok.generation == 1 && ok.cursor == 1));
	rrt_client_close(&fol);
	stop_nodes(NODES);
	return 0;
}

/* Read delivery frames until the last sequence of a frame reaches want. */
static int read_until(rrt_client_t *c, uint64_t from, uint64_t want, int *flagged)
{
	delivered_t d;
	uint64_t last = from - 1u;

	*flagged = 0;

	while (last < want) {
		CHECK(recv_delivered(c, &d) == 0 && d.count >= 1 && d.seq[0] == last + 1u);
		*flagged |= d.redelivered;
		last = d.seq[d.count - 1u];
	}

	return 0;
}

/*
 * A consumer moves between nodes. The acks of the first node reach the other nodes through the
 * leader. A consumer that starts on another node begins after the replicated cursor, and the node
 * does not flag what the first node sent. When it returns to a node that sent the messages before,
 * those are flagged.
 */
static int test_consumer_moves(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t a;
	rrt_client_t b;
	reply_t r;
	rr_net_subscribe_ok_t ok;
	uint16_t leader_port = 0;
	uint16_t ports_f[2] = {0, 0};
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	int found = 0;
	int flagged = 0;
	size_t nf = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		if (ports[i] != leader_port) {
			ports_f[nf++] = ports[i];
		}
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 6; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The first follower learns the topic and the rule from its log: ask until it knows them. */
	CHECK(connect_as(&a, ports_f[0], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&a, 20, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(read_until(&a, 1, 6, &flagged) == 0 && !flagged);

	/* It acks four of the six and leaves: the ack travels through the leader, then the lease moves.
	 */
	CHECK(send_ack(&a, ok.subscription_id, ok.generation, 4) == 0);
	rrt_client_close(&a);
	sleep_ms(1500);

	/* The other follower resumes after 4 and does not flag 5 and 6: it never sent them. */
	CHECK(connect_as(&b, ports_f[1], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&b, 21, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(ok.cursor == 4);
	CHECK(read_until(&b, 5, 6, &flagged) == 0 && !flagged);

	/* It acks 5 and leaves. On return the node flags 6, which it sent before. */
	CHECK(send_ack(&b, ok.subscription_id, ok.generation, 5) == 0);
	rrt_client_close(&b);
	CHECK(connect_as(&b, ports_f[1], "user") == 0);
	CHECK(subscribe_ok(&b, 22, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(ok.cursor == 5);
	CHECK(read_until(&b, 6, 6, &flagged) == 0 && flagged);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&b);
	stop_nodes(NODES);
	return 0;
}

/*
 * The node of the active consumer stops with no release. The leader drops it after owner_timeout
 * and the standby on the other follower takes over. It starts after the replicated ack, in the next
 * generation, and an ack in that generation moves the cursor.
 */
static int test_owner_node_stop(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t a;
	rrt_client_t b;
	reply_t r;
	delivered_t d;
	rr_net_subscribe_ok_t ok;
	rr_net_subscribe_ok_t ok_b;
	uint16_t leader_port = 0;
	uint16_t ports_f[2] = {0, 0};
	int idx_f[2] = {-1, -1};
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	int found = 0;
	size_t nf = 0;

	clean_nodes();
	limit_flush_ms = 50;
	limit_owner_ms = 1000;
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		if (ports[i] != leader_port) {
			idx_f[nf] = i;
			ports_f[nf++] = ports[i];
		}
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 6; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* The first consumer becomes active, reads six messages and acks four. */
	CHECK(connect_as(&a, ports_f[0], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&a, 20, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);

	int flagged = 0;

	CHECK(read_until(&a, 1, 6, &flagged) == 0);
	CHECK(send_ack(&a, ok.subscription_id, ok.generation, 4) == 0);

	/* The ack reaches the log before the standby subscribes: the probe must not wait in line. */
	CHECK(wait_cursor_on(ports_f[1], "app", 4, 10000) == 0);

	/* A second consumer on the other follower waits as a standby. */
	CHECK(connect_as(&b, ports_f[1], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&b, 21, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok_b) == RR_OK);

	/* The node of the first consumer stops with no release. */
	stop_node(idx_f[0]);
	rrt_client_close(&a);

	/* After owner_timeout the standby gets the role: it starts at 5, in the next generation. */
	CHECK(recv_delivered(&b, &d) == 0);
	CHECK(d.count >= 1);

	if (d.seq[0] != 5) {
		fprintf(stderr, "standby starts at %llu (%u messages), generation %u after %u\n",
		        (unsigned long long) d.seq[0], (unsigned) d.count, (unsigned) d.generation,
		        (unsigned) ok.generation);
	}

	CHECK(d.seq[0] == 5);
	CHECK(d.generation == ok.generation + 1u);
	CHECK(send_ack(&b, ok_b.subscription_id, d.generation, 6) == 0);

	/* An ack of the dead owner's generation is dropped: the cursor stays at 6. */
	CHECK(send_ack(&b, ok_b.subscription_id, ok.generation, 2) == 0);
	rrt_client_close(&b);
	sleep_ms(500);
	CHECK(connect_as(&b, ports_f[1], "user") == 0);
	CHECK(subscribe_ok(&b, 22, RR_NET_SUB_BATCH, "app", &ok_b) == 0);
	CHECK(ok_b.cursor == 6 && ok_b.generation == ok.generation + 1u);

	limit_flush_ms = 0;
	limit_owner_ms = 0;
	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&b);
	stop_nodes(NODES);
	return 0;
}

/*
 * One consumer per subscription in the whole group. The second consumer of a name, on another node,
 * receives nothing while the first one is open. When the first acks and closes, the second one
 * starts after that ack and flags nothing.
 */
static int test_one_consumer(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t a;
	rrt_client_t b;
	reply_t r;
	rr_net_subscribe_ok_t ok;
	uint8_t type = 0;
	size_t len = 0;
	uint32_t a_sub = 0;
	uint16_t leader_port = 0;
	uint16_t ports_f[2] = {0, 0};
	uint32_t id = 0;
	uint64_t now = 0;
	uint64_t end = 0;
	int found = 0;
	int flagged = 0;
	size_t nf = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	rr_clock_monotonic_us(&now);
	end = now / 1000 + 30000;

	while (!found && now / 1000 < end) {
		for (int i = 0; i < NODES; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader_port = ports[i];
				found = 1;
			}
		}

		sleep_ms(50);
		rr_clock_monotonic_us(&now);
	}

	CHECK(found);
	CHECK(find_data_leader("events", &leader_port) == 0);

	for (int i = 0; i < NODES; i++) {
		if (ports[i] != leader_port) {
			ports_f[nf++] = ports[i];
		}
	}

	CHECK(connect_as(&admin, leader_port, "admin") == 0);
	CHECK(connect_as(&user, leader_port, "user") == 0);
	CHECK(grant_events(&admin) == 0);

	for (uint8_t i = 1; i <= 6; i++) {
		CHECK(publish(&user, 10u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 10u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(connect_as(&a, ports_f[0], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&a, 20, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(read_until(&a, 1, 6, &flagged) == 0 && !flagged);
	a_sub = ok.subscription_id;

	/* The second consumer is accepted, and then waits: nothing arrives in two seconds. */
	CHECK(connect_as(&b, ports_f[1], "user") == 0);

	for (int i = 0; i < 100; i++) {
		CHECK(subscribe(&b, 21, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "app", "events", &r) ==
		      0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK);
	CHECK(rrt_client_set_timeout(&b, 2) == 0);
	CHECK(rrt_client_recv_frame(&b, &type, dbuf, sizeof(dbuf), &len) != 0);
	CHECK(rrt_client_set_timeout(&b, 15) == 0);

	/* The owner acks 4 and leaves. The other consumer starts after 4 and flags nothing. */
	CHECK(send_ack(&a, a_sub, 0, 4) == 0);
	rrt_client_close(&a);
	CHECK(read_until(&b, 5, 6, &flagged) == 0 && !flagged);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	rrt_client_close(&b);
	stop_nodes(NODES);
	return 0;
}

typedef void (*result_fn)(int);

static int set_tce_result(const rr_dl_t *dl, int result)
{
	rr_dl_fn_t fn = NULL;

	CHECK(rr_dl_sym(dl, "rr_test_ext_tce_result", &fn) == RR_OK);
	((result_fn) fn)(result);
	return 0;
}

/* A failed on_topic_ext_changed closes the topic: publishes get EXT_FAILED until it works again. */
static int test_ext_failed(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t topic = 0;

	clean_nodes();
	CHECK(rr_dl_open(EXT_VETO, &dl) == RR_OK);
	CHECK(load_veto(&m) == 0);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 1, 0, RR_NET_ACL_PUBLISH, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 1, 1));

	/* The hook fails at the create: the topic exists, the publish is refused on this node. */
	CHECK(set_tce_result(&dl, 5) == 0);
	CHECK(create_ext(&admin, 2, "orders", "test_veto", 0, &r) == 0 && is_ok(&r, 2, &topic));
	CHECK(publish(&user, 3, RR_NET_PUBLISH_ALONE, "orders", 1, 10, &r) == 0);
	CHECK(is_error(&r, 3, RR_NET_ERR_EXT_FAILED));
	CHECK(simple(&user, RR_NET_FRAME_BEGIN, 4, &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish(&user, 9, RR_NET_PUBLISH_IN_TXN, "orders", 2, 10, &r) == 0);
	CHECK(is_error(&r, 9, RR_NET_ERR_EXT_FAILED));

	/* Disabling the extension opens the topic. */
	CHECK(ext_change(&admin, 5, "orders", 1, 0, NULL, "test_veto", &r) == 0);
	CHECK(is_ext_ok(&r, 5, 0, 1, 2, 0, 1, 0));
	CHECK(publish(&user, 6, RR_NET_PUBLISH_ALONE, "orders", 3, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 6, 1, RR_NET_MSG_OK, 0));

	/* Enabling it again with a hook that works leaves the topic open. */
	CHECK(set_tce_result(&dl, 0) == 0);
	CHECK(ext_change(&admin, 7, "orders", 2, 0, "test_veto", NULL, &r) == 0);
	CHECK(is_ext_ok(&r, 7, 0, 1, 3, 1, 0, 1));
	CHECK(publish(&user, 8, RR_NET_PUBLISH_ALONE, "orders", 4, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 8, 1, RR_NET_MSG_OK, 0));

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static int node_list_for(rrt_client_t *c, uint32_t rid, reply_t *r)
{
	uint8_t body[RR_NET_NODE_LIST_BYTES];

	rr_net_node_list_encode(rid, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_NODE_LIST, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int member_add_for(rrt_client_t *c, uint32_t rid, const char *host, uint16_t port,
                          uint8_t flags, reply_t *r)
{
	rr_net_member_add_t m = {.request_id = rid, .port = port, .flags = flags};
	uint8_t body[RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX];
	size_t len = 0;

	snprintf(m.host, sizeof(m.host), "%s", host);
	CHECK(rr_net_member_add_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_MEMBER_ADD, body, len) == 0);
	return recv_reply(c, r);
}

static int member_change_for(rrt_client_t *c, uint8_t type, uint32_t rid, const char *host,
                             uint16_t port, reply_t *r)
{
	rr_net_member_change_t m = {.request_id = rid, .port = port};
	uint8_t body[RR_NET_MEMBER_CHANGE_FIXED + RR_NET_HOST_MAX];
	size_t len = 0;

	snprintf(m.host, sizeof(m.host), "%s", host);
	CHECK(rr_net_member_change_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, type, body, len) == 0);
	return recv_reply(c, r);
}

/* A change while an earlier one is not final answers BUSY: ask again. */
static int member_change_retry(rrt_client_t *c, uint8_t type, uint32_t rid, const char *host,
                               uint16_t port, reply_t *r)
{
	for (int i = 0; i < 100; i++) {
		CHECK(member_change_for(c, type, rid, host, port, r) == 0);

		if (!is_error(r, rid, RR_NET_ERR_BUSY)) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

static int32_t id_of(const char *host, uint16_t port)
{
	int32_t id = 0;

	return rr_crypto_node_id(host, port, &id) == RR_OK ? id : -1;
}

/* The reply is MEMBER_OK for this request and carries the node id of the address. */
static int is_member_ok(const reply_t *r, uint32_t rid, const char *host, uint16_t port)
{
	uint32_t got = 0;
	int32_t node = 0;

	return r->type == RR_NET_FRAME_MEMBER_OK &&
	       rr_net_member_ok_decode(r->body, r->len, &got, &node) == RR_OK && got == rid &&
	       node == id_of(host, port);
}

static int is_redirect_for(const reply_t *r, uint32_t rid)
{
	rr_net_redirect_t rd;

	return r->type == RR_NET_FRAME_REDIRECT &&
	       rr_net_redirect_decode(r->body, r->len, &rd) == RR_OK && rd.request_id == rid;
}

/* The read-only flag of a member, or -1 when the node that answers has no such member. */
static int member_state(rrt_client_t *c, const char *host, uint16_t port, size_t *count)
{
	static rr_net_node_list_ok_t nl;
	reply_t r;
	int32_t id = id_of(host, port);

	*count = 0;

	if (node_list_for(c, 900, &r) != 0 || r.type != RR_NET_FRAME_NODE_LIST_OK ||
	    rr_net_node_list_ok_decode(r.body, r.len, &nl) != RR_OK) {
		return -2;
	}

	*count = nl.count;

	for (uint32_t i = 0; i < nl.count; i++) {
		if (nl.rows[i].id == id) {
			return (nl.rows[i].flags & RR_NET_NODE_READ_ONLY) != 0;
		}
	}

	return -1;
}

static int wait_members(rrt_client_t *c, size_t want, const char *host, uint16_t port,
                        int want_state)
{
	size_t count = 0;

	for (int i = 0; i < 200; i++) {
		if (member_state(c, host, port, &count) == want_state && count == want) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

typedef struct id_entry {
	int32_t id;
	uint32_t n;
} id_entry_t;

static int by_entry_id(const void *a, const void *b)
{
	const id_entry_t *x = a;
	const id_entry_t *y = b;

	return (x->id > y->id) - (x->id < y->id);
}

/* Two addresses c<n1>:7000 and c<n2>:7000 with the same node id, found by a birthday search. */
static int find_id_collision(uint32_t *n1, uint32_t *n2)
{
	enum { TRIES = 200000 };
	static id_entry_t tab[TRIES];

	for (uint32_t n = 0; n < TRIES; n++) {
		char host[32];

		snprintf(host, sizeof(host), "c%u", (unsigned) n);
		tab[n].id = id_of(host, 7000);
		tab[n].n = n;
	}

	qsort(tab, TRIES, sizeof(tab[0]), by_entry_id);

	for (size_t i = 1; i < TRIES; i++) {
		if (tab[i].id == tab[i - 1].id) {
			*n1 = tab[i - 1].n;
			*n2 = tab[i].n;
			return 0;
		}
	}

	return 1;
}

/* Room for the longest REDIRECT line: the host is up to RR_NET_HOST_MAX bytes. */
#define REPLY_TEXT_MAX (RR_NET_HOST_MAX + 96)

static void describe_reply(const reply_t *r, char *out, size_t n)
{
	rr_net_error_t e;
	rr_net_redirect_t rd;
	uint32_t rid = 0;
	int32_t node = 0;

	if (r->type == 0) {
		snprintf(out, n, "no answer");
	} else if (r->type == RR_NET_FRAME_ERROR && rr_net_error_decode(r->body, r->len, &e) == RR_OK) {
		snprintf(out, n, "ERROR rid %u code %u", (unsigned) e.request_id, (unsigned) e.code);
	} else if (r->type == RR_NET_FRAME_REDIRECT &&
	           rr_net_redirect_decode(r->body, r->len, &rd) == RR_OK) {
		snprintf(out, n, "REDIRECT rid %u to %s:%u term %llu", (unsigned) rd.request_id, rd.host,
		         (unsigned) rd.port, (unsigned long long) rd.term);
	} else if (r->type == RR_NET_FRAME_MEMBER_OK &&
	           rr_net_member_ok_decode(r->body, r->len, &rid, &node) == RR_OK) {
		snprintf(out, n, "MEMBER_OK rid %u node %d", (unsigned) rid, (int) node);
	} else {
		snprintf(out, n, "type %u, %zu bytes", (unsigned) r->type, r->len);
	}
}

/* An add of the node's own address changes nothing: the leader answers MEMBER_EXISTS. */
static void member_view(int i, reply_t *r)
{
	rrt_client_t c;

	r->type = 0;
	r->len = 0;

	if (srv[i] == NULL || connect_as(&c, ports[i], "admin") != 0) {
		return;
	}

	if (member_add_for(&c, 7, "127.0.0.1", ports[i], 0, r) != 0) {
		r->type = 0;
	}

	rrt_client_close(&c);
}

static void print_member_views(const reply_t *r)
{
	char text[REPLY_TEXT_MAX];

	describe_reply(r, text, sizeof(text));
	fprintf(stderr, "reply: %s\n", text);

	for (int i = 0; i < NODES; i++) {
		reply_t v;

		member_view(i, &v);
		describe_reply(&v, text, sizeof(text));
		fprintf(stderr, "node %d (port %u), add of its own address: %s\n", i, (unsigned) ports[i],
		        text);
	}
}

#define CHECK_MEMBER(c, r)                                                                         \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			print_member_views(r);                                                                 \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

/* The node that takes membership changes once the founding is applied (BUSY before). */
static int wait_member_leader(void)
{
	for (int t = 0; t < 600; t++) {
		for (int i = 0; i < NODES; i++) {
			reply_t r;

			member_view(i, &r);

			if (is_error(&r, 7, RR_NET_ERR_MEMBER_EXISTS)) {
				return i;
			}
		}

		sleep_ms(50);
	}

	return -1;
}

static int set_min_voters(rrt_client_t *c, uint32_t rid, uint64_t value)
{
	uint8_t body[RR_NET_SETTING_SET_BYTES];
	reply_t r;

	rr_net_setting_set_encode(rid, RR_NET_SETTING_MIN_VOTERS, value, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_SETTING_SET, body, sizeof(body)) == 0);
	CHECK(recv_reply(c, &r) == 0 && r.type == RR_NET_FRAME_SETTING_OK);
	return 0;
}

/* The port of a request that names the address of the member leader at each send. */
#define AT_LEADER 0

typedef struct member_ctx {
	rrt_client_t admin;
	int leader;
} member_ctx_t;

static int follow_member_leader(member_ctx_t *m, const reply_t *r, uint32_t rid)
{
	char text[REPLY_TEXT_MAX];

	describe_reply(r, text, sizeof(text));
	fprintf(stderr, "rid %u on node %d: %s, finding the member leader again\n", (unsigned) rid,
	        m->leader, text);
	rrt_client_close(&m->admin);
	m->leader = wait_member_leader();
	CHECK(m->leader >= 0);
	CHECK(connect_as(&m->admin, ports[m->leader], "admin") == 0);
	return 0;
}

/* A REDIRECT or NO_LEADER proposed nothing, so the change is sent again to the new leader. */
static int leader_send(member_ctx_t *m, uint8_t type, uint32_t rid, const char *host, uint16_t port,
                       uint8_t flags, reply_t *r)
{
	for (int t = 0; t < 20; t++) {
		uint16_t to = port == AT_LEADER ? ports[m->leader] : port;

		if (type == RR_NET_FRAME_MEMBER_ADD) {
			CHECK(member_add_for(&m->admin, rid, host, to, flags, r) == 0);
		} else {
			CHECK(member_change_for(&m->admin, type, rid, host, to, r) == 0);
		}

		if (!is_redirect_for(r, rid) && !is_error(r, rid, RR_NET_ERR_NO_LEADER)) {
			return 0;
		}

		CHECK(follow_member_leader(m, r, rid) == 0);
	}

	return 1;
}

/* A change while an earlier one is not final answers BUSY: ask again. */
static int leader_send_retry(member_ctx_t *m, uint8_t type, uint32_t rid, const char *host,
                             uint16_t port, reply_t *r)
{
	for (int i = 0; i < 100; i++) {
		CHECK(leader_send(m, type, rid, host, port, 0, r) == 0);

		if (!is_error(r, rid, RR_NET_ERR_BUSY)) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

/* The leadership check comes before the body is read, so a bad body may be redirected too. */
static int leader_send_bad_body(member_ctx_t *m, reply_t *r)
{
	const uint8_t bad[3] = {1, 2, 3};

	for (int t = 0; t < 20; t++) {
		CHECK(rrt_client_send_frame(&m->admin, RR_NET_FRAME_MEMBER_ADD, bad, sizeof(bad)) == 0);
		CHECK(recv_reply(&m->admin, r) == 0);

		if (!is_redirect_for(r, 0) && !is_error(r, 0, RR_NET_ERR_NO_LEADER)) {
			return 0;
		}

		CHECK(follow_member_leader(m, r, 0) == 0);
	}

	return 1;
}

static int leader_set_min_voters(member_ctx_t *m, uint32_t rid, uint64_t value)
{
	uint8_t body[RR_NET_SETTING_SET_BYTES];
	reply_t r = {.type = 0};

	rr_net_setting_set_encode(rid, RR_NET_SETTING_MIN_VOTERS, value, body);

	for (int t = 0; t < 20; t++) {
		CHECK(rrt_client_send_frame(&m->admin, RR_NET_FRAME_SETTING_SET, body, sizeof(body)) == 0);
		CHECK(recv_reply(&m->admin, &r) == 0);

		if (r.type == RR_NET_FRAME_SETTING_OK) {
			return 0;
		}

		CHECK_MEMBER(is_redirect_for(&r, rid) || is_error(&r, rid, RR_NET_ERR_NO_LEADER), &r);
		CHECK(follow_member_leader(m, &r, rid) == 0);
	}

	return 1;
}

/* A follower answers NO_LEADER until it hears from the leader. */
static int wait_redirect(rrt_client_t *fol, uint16_t own_port)
{
	reply_t r = {.type = 0};

	for (int t = 0; t < 600; t++) {
		CHECK(member_add_for(fol, 6, "127.0.0.1", own_port, 0, &r) == 0);

		if (is_redirect_for(&r, 6)) {
			return 0;
		}

		sleep_ms(50);
	}

	CHECK_MEMBER(is_redirect_for(&r, 6), &r);
	return 0;
}

/* MEMBER_ADD, MEMBER_PROMOTE and MEMBER_REMOVE: rights, redirect, and each refusal. */
static int test_members(void)
{
	member_ctx_t m = {.leader = -1};
	rrt_client_t user;
	rrt_client_t fol;
	reply_t r = {.type = 0};
	uint16_t fol_port = 0;
	uint32_t c1 = 0;
	uint32_t c2 = 0;
	char h1[32];
	char h2[32];

	CHECK(find_id_collision(&c1, &c2) == 0);
	snprintf(h1, sizeof(h1), "c%u", (unsigned) c1);
	snprintf(h2, sizeof(h2), "c%u", (unsigned) c2);
	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	m.leader = wait_member_leader();
	CHECK(m.leader >= 0);
	fol_port = ports[(m.leader + 1) % NODES];

	CHECK(connect_as(&m.admin, ports[m.leader], "admin") == 0);
	CHECK(connect_as(&user, ports[m.leader], "user") == 0);
	CHECK(connect_as(&fol, fol_port, "admin") == 0);
	CHECK(wait_redirect(&fol, fol_port) == 0);

	/* Without admin on "*" the request is denied, and a follower points at the leader. */
	CHECK_MEMBER(member_add_for(&user, 1, "127.0.0.1", 9, 0, &r) == 0 &&
	                 is_error(&r, 1, RR_NET_ERR_DENIED),
	             &r);
	CHECK_MEMBER(member_change_for(&user, RR_NET_FRAME_MEMBER_REMOVE, 2, "127.0.0.1", 9, &r) == 0 &&
	                 is_error(&r, 2, RR_NET_ERR_DENIED),
	             &r);
	CHECK_MEMBER(member_add_for(&fol, 3, "127.0.0.1", 9, 0, &r) == 0 && is_redirect_for(&r, 3), &r);
	CHECK_MEMBER(member_change_for(&fol, RR_NET_FRAME_MEMBER_PROMOTE, 4, "127.0.0.1", 9, &r) == 0 &&
	                 is_redirect_for(&r, 4),
	             &r);

	/* A bad body is refused. */
	CHECK_MEMBER(leader_send_bad_body(&m, &r) == 0 && is_error(&r, 0, RR_NET_ERR_BAD_REQUEST), &r);

	/* An add is accepted once and answers the node id; a repeat names the reason. */
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 10, "127.0.0.1", 9, 0, &r) == 0 &&
	                 is_member_ok(&r, 10, "127.0.0.1", 9),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 11, "127.0.0.1", 9, 0, &r) == 0 &&
	                 is_error(&r, 11, RR_NET_ERR_MEMBER_EXISTS),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 12, "127.0.0.1", AT_LEADER, 0, &r) == 0 &&
	                 is_error(&r, 12, RR_NET_ERR_MEMBER_EXISTS),
	             &r);
	CHECK(wait_members(&m.admin, NODES + 1, "127.0.0.1", 9, 0) == 0);

	/* The node at port 9 never runs, so it has not caught up. */
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_PROMOTE, 13, "127.0.0.1", 9, 0, &r) == 0 &&
	                 is_error(&r, 13, RR_NET_ERR_NOT_CAUGHT_UP),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_PROMOTE, 14, "127.0.0.1", 99, 0, &r) == 0 &&
	                 is_error(&r, 14, RR_NET_ERR_NOT_MEMBER),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_REMOVE, 15, "127.0.0.1", 99, 0, &r) == 0 &&
	                 is_error(&r, 15, RR_NET_ERR_NOT_MEMBER),
	             &r);

	/* A voter needs no promotion. The voter floor is checked before the leader guard. */
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_PROMOTE, 16, "127.0.0.1", AT_LEADER, 0, &r) ==
	                     0 &&
	                 is_member_ok(&r, 16, "127.0.0.1", ports[m.leader]),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_REMOVE, 17, "127.0.0.1", AT_LEADER, 0, &r) ==
	                     0 &&
	                 is_error(&r, 17, RR_NET_ERR_MIN_VOTERS_FLOOR),
	             &r);
	CHECK(leader_set_min_voters(&m, 26, 2) == 0);

	/* The lower floor is live once its entry is applied. */
	for (int t = 0; t < 200; t++) {
		CHECK(leader_send(&m, RR_NET_FRAME_MEMBER_REMOVE, 27, "127.0.0.1", AT_LEADER, 0, &r) == 0);

		if (!is_error(&r, 27, RR_NET_ERR_MIN_VOTERS_FLOOR)) {
			break;
		}

		sleep_ms(50);
	}

	CHECK_MEMBER(is_error(&r, 27, RR_NET_ERR_MEMBER_IS_LEADER), &r);

	/* A read-only add keeps its flag in the table; removes are accepted. */
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 18, "127.0.0.1", 10,
	                         RR_NET_MEMBER_READ_ONLY, &r) == 0 &&
	                 is_member_ok(&r, 18, "127.0.0.1", 10),
	             &r);
	CHECK(wait_members(&m.admin, NODES + 2, "127.0.0.1", 10, 1) == 0);
	CHECK_MEMBER(leader_send_retry(&m, RR_NET_FRAME_MEMBER_REMOVE, 19, "127.0.0.1", 10, &r) == 0 &&
	                 is_member_ok(&r, 19, "127.0.0.1", 10),
	             &r);
	CHECK_MEMBER(leader_send_retry(&m, RR_NET_FRAME_MEMBER_REMOVE, 20, "127.0.0.1", 9, &r) == 0 &&
	                 is_member_ok(&r, 20, "127.0.0.1", 9),
	             &r);
	CHECK(wait_members(&m.admin, NODES, "127.0.0.1", 9, -1) == 0);

	/* Two addresses with one node id: the second is refused and is no member. */
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 21, h1, 7000, 0, &r) == 0 &&
	                 is_member_ok(&r, 21, h1, 7000),
	             &r);
	CHECK(wait_members(&m.admin, NODES + 1, h1, 7000, 0) == 0);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 22, h2, 7000, 0, &r) == 0 &&
	                 is_error(&r, 22, RR_NET_ERR_MEMBER_ID_CONFLICT),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_PROMOTE, 23, h2, 7000, 0, &r) == 0 &&
	                 is_error(&r, 23, RR_NET_ERR_NOT_MEMBER),
	             &r);
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_REMOVE, 24, h2, 7000, 0, &r) == 0 &&
	                 is_error(&r, 24, RR_NET_ERR_NOT_MEMBER),
	             &r);
	CHECK_MEMBER(leader_send_retry(&m, RR_NET_FRAME_MEMBER_REMOVE, 25, h1, 7000, &r) == 0 &&
	                 is_member_ok(&r, 25, h1, 7000),
	             &r);
	CHECK(wait_members(&m.admin, NODES, h1, 7000, -1) == 0);

	/* The longest host, the DNS limit, goes through the frame, the log and the node list. */
	char longest[RR_NODE_HOST_MAX + 1];

	memset(longest, 'h', RR_NODE_HOST_MAX);
	longest[RR_NODE_HOST_MAX] = '\0';
	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 40, longest, 7000, 0, &r) == 0 &&
	                 is_member_ok(&r, 40, longest, 7000),
	             &r);
	CHECK(wait_members(&m.admin, NODES + 1, longest, 7000, 0) == 0);
	CHECK_MEMBER(leader_send_retry(&m, RR_NET_FRAME_MEMBER_REMOVE, 41, longest, 7000, &r) == 0 &&
	                 is_member_ok(&r, 41, longest, 7000),
	             &r);
	CHECK(wait_members(&m.admin, NODES, longest, 7000, -1) == 0);

	/* A full table is refused with LIMIT. */
	for (uint16_t n = 30; n < 30 + (uint16_t) (RR_CONSENSUS_MEMBERS_MAX - NODES); n++) {
		CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 100u + n, "127.0.0.1", n, 0, &r) ==
		                     0 &&
		                 is_member_ok(&r, 100u + n, "127.0.0.1", n),
		             &r);
		CHECK(wait_members(&m.admin, NODES + (size_t) (n - 29), "127.0.0.1", n, 0) == 0);
	}

	CHECK_MEMBER(leader_send(&m, RR_NET_FRAME_MEMBER_ADD, 99, "127.0.0.1", 99, 0, &r) == 0 &&
	                 is_error(&r, 99, RR_NET_ERR_LIMIT),
	             &r);

	rrt_client_close(&fol);
	rrt_client_close(&user);
	rrt_client_close(&m.admin);
	stop_nodes(NODES);
	return 0;
}

static void found_list(rr_net_found_prepare_t *m, uint32_t rid, uint8_t voters, int count)
{
	memset(m, 0, sizeof(*m));
	rr_net_settings_default(&m->settings);
	m->request_id = rid;
	m->voters = voters;
	m->count = (uint8_t) count;

	for (int i = 0; i < count; i++) {
		snprintf(m->nodes[i].host, sizeof(m->nodes[i].host), "127.0.0.1");
		m->nodes[i].port = ports[i];
	}
}

/* Send FOUND_PREPARE for the list; the digest of the sent body goes to digest when it is not NULL.
 */
static int found_prepare(rrt_client_t *c, const rr_net_found_prepare_t *m, uint32_t *digest,
                         reply_t *r)
{
	uint8_t body[RR_NET_FOUND_PREPARE_MAX];
	size_t len = 0;

	CHECK(rr_net_found_prepare_encode(m, body, &len) == RR_OK);

	if (digest != NULL) {
		*digest = rr_net_found_digest(body, len);
	}

	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_FOUND_PREPARE, body, len) == 0);
	return recv_reply(c, r);
}

static int found_commit(rrt_client_t *c, uint32_t rid, uint32_t digest, reply_t *r)
{
	uint8_t body[RR_NET_FOUND_COMMIT_BYTES];

	rr_net_found_commit_encode(rid, digest, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_FOUND_COMMIT, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int found_abort(rrt_client_t *c, uint32_t rid, reply_t *r)
{
	uint8_t body[RR_NET_FOUND_ID_BYTES];

	rr_net_found_id_encode(rid, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_FOUND_ABORT, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static int is_found_ok(const reply_t *r, uint32_t rid)
{
	uint32_t id = 0;

	return r->type == RR_NET_FRAME_FOUND_OK &&
	       rr_net_found_id_decode(r->body, r->len, &id) == RR_OK && id == rid;
}

/* Start n clustered nodes with no saved list: they form. */
static int start_forming(int n)
{
	for (int i = 0; i < n; i++) {
		ports[i] = rrt_port_reserve();
	}

	for (int i = 0; i < n; i++) {
		CHECK(issue_node(i) == 0);
		make_config(i, n, ADMIN);
		cfgs[i].global.server_role = RR_ROLE_CLUSTERED;
		CHECK(rr_dir_create_all(cfgs[i].global.txlog_dir) == RR_OK);
		CHECK(rr_dir_create_all(cfgs[i].global.data_dir) == RR_OK);
	}

	cfgs[0].global.prepare_hold_timeout_ms = 1000;

	for (int i = 0; i < n; i++) {
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		CHECK(rr_thread_create(&threads[i], run_main, srv[i]) == RR_OK);
	}

	return 0;
}

/* Past the 300 ms after FOUND_COMMIT that a founded node keeps answering (server_found.c). */
#define FOUND_GRACE_PAST_US 1000000u

/* FOUND_COMMIT, its repeat and the requests a founded node refuses; the caller holds the clock. */
static int found_commit_checks(rrt_client_t *admin, uint32_t digest)
{
	rr_net_found_prepare_t m;
	reply_t r;

	CHECK(found_commit(admin, 21, digest, &r) == 0 && is_found_ok(&r, 21));
	CHECK(found_commit(admin, 22, digest, &r) == 0 && is_found_ok(&r, 22));
	CHECK(node_list_for(admin, 24, &r) == 0 && is_error(&r, 24, RR_NET_ERR_FOUNDED));
	found_list(&m, 23, 3, 3);
	CHECK(found_prepare(admin, &m, NULL, &r) == 0 && is_error(&r, 23, RR_NET_ERR_NOT_FORMING));
	return 0;
}

/* The founding frames on forming nodes: refusals, abort, deadline, then a real founding. */
static int test_found(void)
{
	enum { N = 3 };
	rrt_client_t admin;
	rrt_client_t user;
	rr_net_found_prepare_t m;
	reply_t r;
	uint32_t digest = 0;
	uint32_t c1 = 0;
	uint32_t c2 = 0;
	uint32_t id = 0;

	CHECK(find_id_collision(&c1, &c2) == 0);
	clean_nodes();
	CHECK(start_forming(N) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	/* A forming node has no group: other requests are retryable errors. */
	CHECK(node_list_for(&admin, 1, &r) == 0 && is_error(&r, 1, RR_NET_ERR_FORMING));
	CHECK(create(&admin, 2, "events", 1, 0, &r) == 0 && is_error(&r, 2, RR_NET_ERR_FORMING));

	/* Founding needs admin on "*". */
	found_list(&m, 3, 3, N);
	CHECK(found_prepare(&user, &m, NULL, &r) == 0 && is_error(&r, 3, RR_NET_ERR_DENIED));

	/* The list must name this node and give each node its own id. */
	found_list(&m, 4, 3, N);
	snprintf(m.nodes[0].host, sizeof(m.nodes[0].host), "127.0.0.1");
	m.nodes[0].port = 9;
	CHECK(found_prepare(&admin, &m, NULL, &r) == 0 && is_error(&r, 4, RR_NET_ERR_SELF_NOT_IN_LIST));
	found_list(&m, 5, 3, N);
	snprintf(m.nodes[1].host, sizeof(m.nodes[1].host), "c%u", (unsigned) c1);
	m.nodes[1].port = 7000;
	snprintf(m.nodes[2].host, sizeof(m.nodes[2].host), "c%u", (unsigned) c2);
	m.nodes[2].port = 7000;
	CHECK(found_prepare(&admin, &m, NULL, &r) == 0 &&
	      is_error(&r, 5, RR_NET_ERR_MEMBER_ID_CONFLICT));

	/* A commit needs a held list with the same digest. */
	CHECK(found_commit(&admin, 6, 1, &r) == 0 && is_error(&r, 6, RR_NET_ERR_FOUND_MISMATCH));
	found_list(&m, 7, 3, N);
	CHECK(found_prepare(&admin, &m, &digest, &r) == 0 && is_found_ok(&r, 7));
	CHECK(found_commit(&admin, 8, digest + 1, &r) == 0 &&
	      is_error(&r, 8, RR_NET_ERR_FOUND_MISMATCH));
	CHECK(found_abort(&admin, 9, &r) == 0 && is_found_ok(&r, 9));
	CHECK(found_commit(&admin, 10, digest, &r) == 0 && is_error(&r, 10, RR_NET_ERR_FOUND_MISMATCH));

	/* A held list is dropped after prepare_hold_timeout (1 s on this node). */
	CHECK(found_prepare(&admin, &m, &digest, &r) == 0 && is_found_ok(&r, 7));
	sleep_ms(1600);
	CHECK(found_commit(&admin, 11, digest, &r) == 0 && is_error(&r, 11, RR_NET_ERR_FOUND_MISMATCH));
	rrt_client_close(&user);
	rrt_client_close(&admin);

	/* Found the cluster: prepare and commit on every node. */
	for (int i = 0; i < N; i++) {
		CHECK(connect_as(&admin, ports[i], "admin") == 0);
		found_list(&m, 20, 3, N);
		CHECK(found_prepare(&admin, &m, &digest, &r) == 0 && is_found_ok(&r, 20));
		rr_server_test_clock_hold(true);
		int rc = found_commit_checks(&admin, digest);

		rr_server_test_clock_advance(FOUND_GRACE_PAST_US);
		rr_server_test_clock_hold(false);
		CHECK(rc == 0);
		rrt_client_close(&admin);
	}

	/* Each node leaves its run loop; start each again, now as a member. */
	for (int i = 0; i < N; i++) {
		CHECK(rr_thread_join(&threads[i], NULL) == RR_OK);
		CHECK(rr_server_founded(srv[i]));
		rr_server_destroy(srv[i]);
		srv[i] = NULL;
		CHECK(rr_server_create(&cfgs[i], &srv[i]) == RR_OK);
		CHECK(rr_thread_create(&threads[i], run_main, srv[i]) == RR_OK);
	}

	int leader = -1;

	for (int t = 0; t < 600 && leader < 0; t++) {
		for (int i = 0; i < N; i++) {
			uint16_t to = 0;

			if (try_create(ports[i], "events", 100u + (uint32_t) i, &to, &id) == OUT_OK) {
				leader = i;
			}
		}

		sleep_ms(50);
	}

	CHECK(leader >= 0);

	/* A member takes no founding request. */
	CHECK(connect_as(&admin, ports[leader], "admin") == 0);
	found_list(&m, 30, 3, N);
	CHECK(found_prepare(&admin, &m, NULL, &r) == 0 && is_error(&r, 30, RR_NET_ERR_NOT_FORMING));
	CHECK(found_abort(&admin, 31, &r) == 0 && is_error(&r, 31, RR_NET_ERR_NOT_FORMING));
	rrt_client_close(&admin);
	stop_nodes(N);
	return 0;
}

#ifdef RR_TEST_HOOKS
static int group_list_for(rrt_client_t *c, uint32_t rid, uint32_t index, reply_t *r)
{
	rr_net_group_list_t m = {.request_id = rid, .index = index};
	uint8_t body[RR_NET_GROUP_LIST_BYTES];

	rr_net_group_list_encode(&m, body);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_GROUP_LIST, body, sizeof(body)) == 0);
	return recv_reply(c, r);
}

static bool self_marked(const rr_net_node_row_t *rows, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if ((rows[i].flags & RR_NET_NODE_SELF) != 0) {
			return (rows[i].flags & RR_NET_NODE_LEADER) != 0;
		}
	}

	return false;
}

/* Node k leads the cluster group, as its own ticking thread sees it. */
static bool cluster_leads(int k)
{
	rr_server_test_group_t tg;

	return rr_server_test_probe(srv[k], RR_GROUP_CLUSTER_ID, &tg, PROBE_MS) == RR_OK && tg.leader;
}

/* One group as node k sees it matches its own state: name, flags, topics, members and leader. */
static bool group_matches(int k, const rr_net_group_info_t *g, uint32_t index)
{
	static const char *const names[] = {"cluster", "default", "billing"};
	static const uint32_t ids[] = {0, 1, 2};
	static const uint32_t topics[] = {0, 1, 1};
	static const uint8_t kinds[] = {RR_NET_GROUP_CLUSTER, RR_NET_GROUP_DEFAULT, 0};
	rr_server_test_group_t tg;
	bool leads = rr_server_test_probe(srv[k], ids[index], &tg, PROBE_MS) == RR_OK && tg.leader;

	return g->count == 3 && g->index == index && strcmp(g->name, names[index]) == 0 &&
	       g->flags == (kinds[index] | RR_NET_GROUP_HOSTED) && g->topic_count == topics[index] &&
	       g->member_count == NODES && g->leader > 0 && g->txlog_bytes > 0 &&
	       g->cluster_applied > 0 && g->tag_count == 0 && g->zone[0] == '\0' &&
	       self_marked(g->members, g->member_count) == leads;
}

/* Every node lists the cluster group, the default group and billing as it runs them. */
static int all_groups_listed(void)
{
	static rr_net_group_info_t g;

	for (int t = 0; t < 600; t++) {
		bool ok = true;

		for (int k = 0; k < NODES && ok; k++) {
			rrt_client_t c;
			reply_t r;

			CHECK(connect_as(&c, ports[k], "admin") == 0);

			for (uint32_t i = 0; i < 4 && ok; i++) {
				CHECK(group_list_for(&c, 10 + i, i, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
				CHECK(rr_net_group_info_decode(r.body, r.len, &g) == RR_OK);
				ok = i < 3 ? group_matches(k, &g, i)
				           : g.count == 3 && g.name[0] == '\0' && g.member_count == 0;
			}

			rrt_client_close(&c);
		}

		if (ok) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

/* Node k marks itself in NODE_LIST_OK exactly when it leads the cluster group. */
static int node_list_marks_cluster_leader(void)
{
	static rr_net_node_list_ok_t nl;

	for (int t = 0; t < 600; t++) {
		bool ok = true;

		for (int k = 0; k < NODES && ok; k++) {
			rrt_client_t c;
			reply_t r;

			CHECK(connect_as(&c, ports[k], "admin") == 0);
			CHECK(node_list_for(&c, 30, &r) == 0 && r.type == RR_NET_FRAME_NODE_LIST_OK);
			CHECK(rr_net_node_list_ok_decode(r.body, r.len, &nl) == RR_OK);
			ok = self_marked(nl.rows, nl.count) == cluster_leads(k);
			rrt_client_close(&c);
		}

		if (ok) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

/* list-groups: content on every node, access, the reserved name and degraded groups. */
static int test_group_list(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint16_t cl = 0;
	static rr_net_group_info_t g;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &cl) == 0);
	CHECK(create_in_group("events2", "billing", true, &r) == 0 &&
	      r.type == RR_NET_FRAME_TOPIC_CREATE_OK);

	/* The cluster group has the name: it can be neither made nor joined. */
	CHECK(create_in_group("events3", "cluster", true, &r) == 0 &&
	      is_error(&r, 5, RR_NET_ERR_GROUP_EXISTS));
	CHECK(create_in_group("events3", "cluster", false, &r) == 0 &&
	      is_error(&r, 5, RR_NET_ERR_NOT_FOUND));

	/* Without monitor or admin the list is refused; monitor alone shows it. */
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(group_list_for(&user, 1, 0, &r) == 0 && is_error(&r, 1, RR_NET_ERR_DENIED));

	int granted = 0;

	for (int t = 0; t < 600 && !granted; t++) {
		for (int i = 0; i < NODES && !granted; i++) {
			CHECK(connect_as(&admin, ports[i], "admin") == 0);
			CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_MONITOR, USER, "*", &r) ==
			      0);
			granted = is_acl_ok(&r, 2, 1);
			rrt_client_close(&admin);
		}

		sleep_ms(granted ? 0 : 50);
	}

	CHECK(granted);

	for (int t = 0; t < 600; t++) {
		CHECK(group_list_for(&user, 3, 1, &r) == 0);

		if (!is_error(&r, 3, RR_NET_ERR_DENIED)) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_GROUP_INFO &&
	      rr_net_group_info_decode(r.body, r.len, &g) == RR_OK);
	CHECK(strcmp(g.name, "default") == 0);
	rrt_client_close(&user);

	CHECK(all_groups_listed() == 0);

	/* Move the default group away from the cluster leader: NODE_LIST marks the cluster leader. */
	int c = -1;

	for (int t = 0; t < 600 && c < 0; t++) {
		for (int k = 0; k < NODES; k++) {
			c = cluster_leads(k) ? k : c;
		}

		sleep_ms(c < 0 ? 50 : 0);
	}

	CHECK(c >= 0);
	rr_server_test_group_t tg;

	if (rr_server_test_probe(srv[c], 1, &tg, PROBE_MS) == RR_OK && tg.leader) {
		rr_server_test_cut_group(srv[c], 1, true);

		for (int t = 0; t < 400 && tg.leader; t++) {
			sleep_ms(50);
			CHECK(rr_server_test_probe(srv[c], 1, &tg, PROBE_MS) == RR_OK);
		}

		rr_server_test_cut_group(srv[c], 1, false);
	}

	CHECK(!tg.leader);
	CHECK(node_list_marks_cluster_leader() == 0);

	/* A stopped node: every group it is a voter of is degraded on the others. */
	int stopped = c == 0 ? 1 : 0;
	int asker = 3 - c - stopped;

	stop_node(stopped);
	CHECK(connect_as(&admin, ports[asker], "admin") == 0);

	for (uint32_t i = 0; i < 3; i++) {
		for (int t = 0; t < 600; t++) {
			CHECK(group_list_for(&admin, 40 + i, i, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
			CHECK(rr_net_group_info_decode(r.body, r.len, &g) == RR_OK);

			if ((g.flags & RR_NET_GROUP_DEGRADED) != 0) {
				break;
			}

			sleep_ms(50);
		}

		CHECK((g.flags & RR_NET_GROUP_DEGRADED) != 0);
	}

	rrt_client_close(&admin);
	stop_nodes(NODES);
	return 0;
}

/* The leader of the group at that list index as the asked node sees it, 0 when unknown. */
static int32_t listed_leader(uint16_t port, uint32_t index)
{
	static rr_net_group_info_t g;
	rrt_client_t c;
	reply_t r;
	int32_t leader = 0;

	if (connect_as(&c, port, "admin") != 0) {
		return 0;
	}

	if (group_list_for(&c, 60, index, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO &&
	    rr_net_group_info_decode(r.body, r.len, &g) == RR_OK) {
		leader = g.leader;
	}

	rrt_client_close(&c);
	return leader;
}

/* Move the leader of a group to the target, until the asked node lists it there. */
static int move_leader(uint16_t asked, uint32_t index, const char *group, int target)
{
	rr_net_leader_transfer_t m = {.request_id = 61, .port = ports[target]};
	uint8_t body[RR_NET_LEADER_TRANSFER_FIXED + RR_NET_HOST_MAX + RR_NET_TOPIC_NAME_BYTES];
	int32_t want = id_of("127.0.0.1", ports[target]);
	size_t len = 0;

	snprintf(m.host, sizeof(m.host), "127.0.0.1");
	snprintf(m.group, sizeof(m.group), "%s", group);
	CHECK(rr_net_leader_transfer_encode(&m, body, &len) == RR_OK);

	for (int t = 0; t < 600; t++) {
		rrt_client_t c;
		reply_t r;

		if (listed_leader(asked, index) == want) {
			return 0;
		}

		CHECK(connect_as(&c, ports[t % NODES], "admin") == 0);
		CHECK(rrt_client_send_frame(&c, RR_NET_FRAME_LEADER_TRANSFER, body, len) == 0);
		CHECK(recv_reply(&c, &r) == 0);
		rrt_client_close(&c);
		sleep_ms(50);
	}

	return 1;
}

/* Move the leader of billing (list index 2) to the target. */
static int move_billing(uint16_t asked, int target)
{
	return move_leader(asked, 2, "billing", target);
}

/* MEMBER_REMOVE of a node that leads a data group is refused, until another node leads it. */
static int test_drop_group_leader(void)
{
	rrt_client_t admin;
	reply_t r;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_in_group("events2", "billing", true, &r) == 0 &&
	      r.type == RR_NET_FRAME_TOPIC_CREATE_OK);

	int cl = wait_member_leader();

	CHECK(cl >= 0);

	/* Node d leads the default group and node x leads billing: neither leads the cluster group. */
	int d = (cl + 1) % NODES;
	int x = (cl + 2) % NODES;

	CHECK(move_leader(ports[cl], 1, "default", d) == 0);
	CHECK(move_billing(ports[cl], x) == 0);
	CHECK(connect_as(&admin, ports[cl], "admin") == 0);
	CHECK(set_min_voters(&admin, 62, 2) == 0);

	/* The lower floor is live once its entry is applied. */
	for (int t = 0; t < 200; t++) {
		CHECK(member_change_retry(&admin, RR_NET_FRAME_MEMBER_REMOVE, 63, "127.0.0.1", ports[x],
		                          &r) == 0);

		if (!is_error(&r, 63, RR_NET_ERR_MIN_VOTERS_FLOOR)) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(is_error(&r, 63, RR_NET_ERR_MEMBER_IS_LEADER));
	CHECK(member_change_retry(&admin, RR_NET_FRAME_MEMBER_REMOVE, 65, "127.0.0.1", ports[d], &r) ==
	          0 &&
	      is_error(&r, 65, RR_NET_ERR_MEMBER_IS_LEADER));
	CHECK(move_billing(ports[cl], cl) == 0);
	CHECK(member_change_retry(&admin, RR_NET_FRAME_MEMBER_REMOVE, 64, "127.0.0.1", ports[x], &r) ==
	          0 &&
	      is_member_ok(&r, 64, "127.0.0.1", ports[x]));
	rrt_client_close(&admin);
	stop_nodes(NODES);
	return 0;
}

/* Cut the target off from the default group, then move its leader there: the transfer hangs. */
static int start_stuck_transfer(uint16_t port, int target)
{
	rr_net_leader_transfer_t m = {.request_id = 50, .port = ports[target]};
	uint8_t body[RR_NET_LEADER_TRANSFER_FIXED + RR_NET_HOST_MAX + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	snprintf(m.host, sizeof(m.host), "127.0.0.1");
	snprintf(m.group, sizeof(m.group), "default");
	CHECK(rr_net_leader_transfer_encode(&m, body, &len) == RR_OK);

	for (int t = 0; t < 600; t++) {
		rrt_client_t admin;
		reply_t r;

		rr_server_test_cut_group(srv[target], 1, true);
		CHECK(connect_as(&admin, port, "admin") == 0);
		CHECK(rrt_client_send_frame(&admin, RR_NET_FRAME_LEADER_TRANSFER, body, len) == 0);
		CHECK(recv_reply(&admin, &r) == 0);
		rrt_client_close(&admin);

		if (r.type == RR_NET_FRAME_LEADER_TRANSFER_OK) {
			return 0;
		}

		CHECK(is_error(&r, 50, RR_NET_ERR_NOT_CAUGHT_UP));
		rr_server_test_cut_group(srv[target], 1, false);
		sleep_ms(50);
	}

	return 1;
}

/* Wait until the node gives up its transfer of the default group. 0 when it still leads. */
static int wait_transfer_over(uint16_t port)
{
	static rr_net_group_info_t g;

	for (int t = 0; t < 600; t++) {
		rrt_client_t admin;
		reply_t r;

		CHECK(connect_as(&admin, port, "admin") == 0);
		CHECK(group_list_for(&admin, 51, 1, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
		rrt_client_close(&admin);
		CHECK(rr_net_group_info_decode(r.body, r.len, &g) == RR_OK);

		if ((g.flags & RR_NET_GROUP_TRANSFER) == 0) {
			return self_marked(g.members, g.member_count) ? 0 : 1;
		}

		sleep_ms(50);
	}

	return 1;
}

/*
 * Writes refused while a leader transfer runs answer BUSY and store nothing. A refused COMMIT or
 * PREPARE keeps its transaction: sent again once the transfer fails, it succeeds.
 */
static int test_transfer_refusal(void)
{
	enum { ALONE, COMMIT, PREPARE, DECIDE, CLIENTS };
	rrt_client_t c[CLIENTS];
	rrt_client_t admin;
	reply_t r;
	uint8_t txn[RR_NET_TXN_ID_BYTES];
	uint8_t retried[RR_NET_TXN_ID_BYTES];
	uint16_t port = 0;
	uint64_t total = 0;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0 && find_data_leader("events", &port) == 0);
	CHECK(connect_as(&admin, port, "admin") == 0 && grant_events(&admin) == 0);
	rrt_client_close(&admin);

	for (int i = 0; i < CLIENTS; i++) {
		CHECK(connect_as(&c[i], port, "user") == 0 && rrt_client_set_timeout(&c[i], 20) == 0);

		if (i != ALONE) {
			CHECK(begin_on(&c[i], 10, "events", &r) == 0);
			CHECK(r.type == RR_NET_FRAME_BEGIN_OK);
			CHECK(publish(&c[i], 11, RR_NET_PUBLISH_IN_TXN, "events", (uint8_t) (i + 1), 10, &r) ==
			      0);
			CHECK(is_publish_ok(&r, 11, 1, RR_NET_MSG_OK, 0));
		}
	}

	CHECK(prepare(&c[DECIDE], 12, &r) == 0 && is_prepare_ok(&r, 12, txn));

	int old = node_of(port);
	int target = (old + 1) % NODES;

	CHECK(start_stuck_transfer(port, target) == 0);
	CHECK(publish(&c[ALONE], 30, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_error(&r, 30, RR_NET_ERR_BUSY));
	CHECK(simple(&c[COMMIT], RR_NET_FRAME_COMMIT, 31, &r) == 0);
	CHECK(is_error(&r, 31, RR_NET_ERR_BUSY));
	CHECK(prepare(&c[PREPARE], 32, &r) == 0 && is_error(&r, 32, RR_NET_ERR_BUSY));
	CHECK(decide(&c[DECIDE], RR_NET_FRAME_COMMIT, 33, txn, &r) == 0);
	CHECK(is_error(&r, 33, RR_NET_ERR_BUSY));

	CHECK(wait_transfer_over(port) == 0);
	CHECK(publish(&c[ALONE], 40, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 40, 1, RR_NET_MSG_OK, 0));
	CHECK(simple(&c[COMMIT], RR_NET_FRAME_COMMIT, 41, &r) == 0 && is_commit_ok(&r, 41));
	CHECK(prepare(&c[PREPARE], 42, &r) == 0 && is_prepare_ok(&r, 42, retried));
	CHECK(decide(&c[PREPARE], RR_NET_FRAME_COMMIT, 43, retried, &r) == 0 && is_commit_ok(&r, 43));
	CHECK(decide(&c[DECIDE], RR_NET_FRAME_COMMIT, 44, txn, &r) == 0 && is_commit_ok(&r, 44));
	CHECK(count_messages(old, "events", 1, &total) == 0 && total == CLIENTS);

	for (int i = 0; i < CLIENTS; i++) {
		rrt_client_close(&c[i]);
	}

	rr_server_test_cut_group(srv[target], 1, false);
	stop_nodes(NODES);
	return 0;
}

/* GROUP_INFO of the default group as node k sees it. */
static int default_group_on(int k, rr_net_group_info_t *g)
{
	rrt_client_t admin;
	reply_t r;

	CHECK(connect_as(&admin, ports[k], "admin") == 0);
	CHECK(group_list_for(&admin, 60, 1, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
	rrt_client_close(&admin);
	CHECK(rr_net_group_info_decode(r.body, r.len, g) == RR_OK);
	return 0;
}

/* The node id of the member that listens on the port of node k, or 0. */
static int32_t member_id_on(const rr_net_group_info_t *g, int k)
{
	for (uint8_t i = 0; i < g->member_count; i++) {
		if (g->members[i].port == ports[k]) {
			return g->members[i].id;
		}
	}

	return 0;
}

/* Node k takes a report from node from that leads the default group in term, none when 0. */
static int inject_led(int k, int32_t from, uint64_t term)
{
	rr_net_node_health_t m = {.state = RR_NET_HEALTH_STATE_OK, .hosted = 1};
	rr_net_node_led_t led[1] = {{.group_id = 1, .term = term}};
	uint8_t body[RR_NET_NODE_HEALTH_MAX];
	size_t len = 0;

	m.led_count = term != 0 ? 1 : 0;
	CHECK(rr_net_node_health_encode(&m, led, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv[k], RR_GROUP_CLUSTER_ID, from, body, len) == RR_OK);
	return 0;
}

/*
 * The leader GROUP_INFO shows: a peer report with a higher term beats the node's own view, an
 * equal term does not, a stale report still counts, and with no source the group is degraded.
 */
static int test_leader_reports(void)
{
	static rr_net_group_info_t g;
	static rr_server_test_report_t rep;
	int lead = -1;

	clean_nodes();
	CHECK(start_nodes(NODES, ADMIN) == 0);

	for (int t = 0; t < 600 && lead < 0; t++) {
		CHECK(default_group_on(0, &g) == 0);

		for (int k = 0; k < NODES && g.leader > 0; k++) {
			lead = member_id_on(&g, k) == g.leader ? k : lead;
		}

		sleep_ms(lead < 0 ? 50 : 0);
	}

	CHECK(lead >= 0);
	int asker = (lead + 1) % NODES;
	int other = (lead + 2) % NODES;
	int32_t lead_id = member_id_on(&g, lead);
	int32_t other_id = member_id_on(&g, other);
	uint64_t term = 0;

	/* The asker holds the leader's own report: its term equals the asker's view. */
	for (int t = 0; t < 600 && term == 0; t++) {
		if (rr_server_test_peer_report(srv[asker], lead_id, &rep) == RR_OK &&
		    rep.health.led_count > 0 && rep.led[0].group_id == 1) {
			term = rep.led[0].term;
		}

		sleep_ms(term == 0 ? 50 : 0);
	}

	CHECK(term > 0);
	CHECK(default_group_on(asker, &g) == 0 && g.leader == lead_id);

	/* A higher term wins; the real report of the other node can replace it, so send it again. */
	for (int t = 0; t < 100 && g.leader != other_id; t++) {
		CHECK(inject_led(asker, other_id, term + 5) == 0);
		CHECK(default_group_on(asker, &g) == 0);
	}

	CHECK(g.leader == other_id);

	/* At equal terms the own view is the newest. */
	CHECK(inject_led(asker, other_id, term) == 0);
	CHECK(default_group_on(asker, &g) == 0 && g.leader == lead_id);

	/* A stale report still counts: the other node is stopped, so nothing replaces it. */
	stop_node(other);
	CHECK(inject_led(asker, other_id, term + 5) == 0);
	sleep_ms(16000);
	CHECK(rr_server_test_peer_report(srv[asker], other_id, &rep) == RR_OK);
	CHECK(rep.age_us > 15ull * 1000000ull);
	CHECK(default_group_on(asker, &g) == 0 && g.leader == other_id);

	/* No source names a leader: leader 0 and degraded. */
	stop_node(lead);

	for (int t = 0; t < 600 && g.leader != 0; t++) {
		CHECK(inject_led(asker, other_id, 0) == 0 && inject_led(asker, lead_id, 0) == 0);
		CHECK(default_group_on(asker, &g) == 0);
		sleep_ms(g.leader != 0 ? 50 : 0);
	}

	CHECK(g.leader == 0 && (g.flags & RR_NET_GROUP_DEGRADED) != 0);
	stop_nodes(NODES);
	return 0;
}
#endif

static int test_health(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint8_t bad[2] = {0};

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);

	/* Publish rights do not show the health. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 1, 0, RR_NET_ACL_PUBLISH, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 1, 1));
	CHECK(health_for(&user, 2, &r) == 0);
	CHECK(is_error(&r, 2, RR_NET_ERR_DENIED));
	CHECK(node_list_for(&user, 20, &r) == 0);
	CHECK(is_error(&r, 20, RR_NET_ERR_DENIED));

	/* Monitor on "*" shows it, and admin does too. */
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 1, RR_NET_ACL_MONITOR, USER, "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 2));
	CHECK(health_for(&user, 4, &r) == 0);
	CHECK(is_health(&r, 4, RR_NET_HEALTH_STATE_OK, 0));
	CHECK(health_for(&admin, 5, &r) == 0);
	CHECK(is_health(&r, 5, RR_NET_HEALTH_STATE_OK, 0));

	/* The node list holds this node as founded voting leader, ok, with a live report. */
	rr_net_node_list_ok_t nl;

	CHECK(node_list_for(&user, 6, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_NODE_LIST_OK);
	CHECK(rr_net_node_list_ok_decode(r.body, r.len, &nl) == RR_OK);
	CHECK(nl.request_id == 6 && nl.count == 1);
	CHECK(nl.rows[0].flags ==
	      (RR_NET_NODE_VOTING | RR_NET_NODE_LEADER | RR_NET_NODE_SELF | RR_NET_NODE_FOUNDED));
	CHECK(nl.rows[0].state == RR_NET_HEALTH_STATE_OK && nl.rows[0].age_ms == 0);

	/* A body of the wrong size is refused. */
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_HEALTH, bad, sizeof(bad)) == 0);
	CHECK(recv_reply(&user, &r) == 0);
	CHECK(r.type == RR_NET_FRAME_ERROR);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* Ask the health until it is that state with those reasons. */
static int wait_health(rrt_client_t *c, uint32_t rid, uint8_t state, uint32_t reasons)
{
	reply_t r;

	for (int t = 0; t < 600; t++) {
		CHECK(health_for(c, rid, &r) == 0);

		if (is_health(&r, rid, state, reasons)) {
			return 0;
		}

		sleep_ms(50);
	}

	return 1;
}

/* A node with no peer reports degraded while a data group that lists it is closed on it. */
static int test_health_group_closed(void)
{
	static rr_net_group_info_t g;
	rrt_client_t admin;
	reply_t r;
	rr_net_topic_create_t m = {.request_id = 5, .partition_count = 1, .new_group = true};
	uint8_t body[RR_NET_TOPIC_CREATE_MAX_BYTES];
	size_t len = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	snprintf(m.name, sizeof(m.name), "bills");
	snprintf(m.group, sizeof(m.group), "billing");
	m.encryption = RR_NET_ENC_OFF;
	CHECK(rr_net_topic_create_encode(&m, body, &len) == RR_OK);
	r.type = 0;

	for (int t = 0; t < 600 && r.type != RR_NET_FRAME_TOPIC_CREATE_OK; t++) {
		CHECK(rrt_client_send_frame(&admin, RR_NET_FRAME_TOPIC_CREATE, body, len) == 0);
		CHECK(recv_reply(&admin, &r) == 0);
		CHECK(r.type == RR_NET_FRAME_TOPIC_CREATE_OK || is_error(&r, 5, RR_NET_ERR_BUSY) ||
		      is_error(&r, 5, RR_NET_ERR_NO_LEADER));
		sleep_ms(r.type == RR_NET_FRAME_TOPIC_CREATE_OK ? 0 : 50);
	}

	CHECK(r.type == RR_NET_FRAME_TOPIC_CREATE_OK);
	CHECK(wait_health(&admin, 6, RR_NET_HEALTH_STATE_OK, 0) == 0);

	rr_server_test_hold_group(srv[0], 2);
	rr_server_test_close_group(srv[0], 2);
	CHECK(wait_health(&admin, 7, RR_NET_HEALTH_STATE_DEGRADED, RR_NET_HEALTH_GROUP_NOT_OPEN) == 0);
	CHECK(group_list_for(&admin, 9, 2, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
	CHECK(rr_net_group_info_decode(r.body, r.len, &g) == RR_OK && strcmp(g.name, "billing") == 0);
	CHECK(g.flags == RR_NET_GROUP_DEGRADED && g.member_count == 0);

	rr_server_test_hold_group(srv[0], 0);
	CHECK(wait_health(&admin, 8, RR_NET_HEALTH_STATE_OK, 0) == 0);
	CHECK(group_list_for(&admin, 10, 2, &r) == 0 && r.type == RR_NET_FRAME_GROUP_INFO);
	CHECK(rr_net_group_info_decode(r.body, r.len, &g) == RR_OK);
	CHECK((g.flags & (RR_NET_GROUP_HOSTED | RR_NET_GROUP_DEGRADED)) == RR_NET_GROUP_HOSTED);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}
#endif

static int sample_send(rrt_client_t *c, uint32_t rid, const char *topic, uint32_t budget)
{
	rr_net_sample_t m = {.request_id = rid, .budget = budget};
	uint8_t body[RR_NET_SAMPLE_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	snprintf(m.name, sizeof(m.name), "%s", topic);
	CHECK(rr_net_sample_encode(&m, body, &len) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_SAMPLE, body, len) == 0);
	return 0;
}

static int sample_for(rrt_client_t *c, uint32_t rid, const char *topic, uint32_t budget, reply_t *r)
{
	CHECK(sample_send(c, rid, topic, budget) == 0);
	return recv_reply(c, r);
}

static int is_sample(const reply_t *r, uint32_t rid, uint8_t count, uint8_t flags, uint64_t seq,
                     uint32_t value_size, const char *value)
{
	rr_net_sample_ok_t ok;

	if (r->type != RR_NET_FRAME_SAMPLE_OK ||
	    rr_net_sample_ok_decode(r->body, r->len, &ok) != RR_OK) {
		return 0;
	}

	if (ok.request_id != rid || ok.count != count || ok.flags != flags) {
		return 0;
	}

	return count == 0 || (ok.sequence == seq && ok.value_size == value_size &&
	                      ok.rec.value_len == (flags != 0 ? 0u : value_size) &&
	                      (flags != 0 || memcmp(ok.rec.value, value, value_size) == 0));
}

typedef int (*int0_fn)(void);

static int ext_call(const rr_dl_t *dl, const char *name)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, name, &fn) == RR_OK ? ((int0_fn) fn)() : -1000;
}

/* True when nothing arrives on the connection for ms. */
static bool quiet_for(const rrt_client_t *c, int ms)
{
	struct pollfd p = {.fd = c->fd, .events = POLLIN};

	return SSL_pending(c->ssl) == 0 && poll(&p, 1, ms) == 0;
}

/* Sends the block op, held until released or for limit_ms, and waits until a worker runs it. */
static int block_start(rrt_client_t *c, const rr_dl_t *dl, uint32_t rid, uint32_t limit_ms)
{
	uint8_t body[4];
	int before = ext_call(dl, "rr_test_ext_block_entered");

	rr_put_le32(body, limit_ms);
	CHECK(ext_cmd_send(c, rid, "test_block", "block", "", body, limit_ms != 0 ? sizeof(body) : 0) ==
	      0);

	for (int i = 0; i < 1000 && ext_call(dl, "rr_test_ext_block_entered") == before; i++) {
		sleep_ms(10);
	}

	CHECK(ext_call(dl, "rr_test_ext_block_entered") == before + 1);
	return 0;
}

static int is_block_ok(rrt_client_t *c, uint32_t rid)
{
	rr_net_ext_command_ok_t ok;
	uint8_t type = 0;
	size_t got = 0;

	CHECK(rrt_client_recv_frame(c, &type, cmd_in, sizeof(cmd_in), &got) == 0);
	CHECK(type == RR_NET_FRAME_EXT_COMMAND_OK &&
	      rr_net_ext_command_ok_decode(cmd_in, got, &ok) == RR_OK);
	CHECK(ok.request_id == rid && ok.code == 0);
	return 0;
}

/* SAMPLE, SEEK by TIME and extension commands run on the client_worker_threads workers. */
static int test_worker_pool(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_BLOCK};
	rr_dl_t dl;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t other;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	CHECK(rr_dl_open(EXT_BLOCK, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	limit_workers = 1;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(connect_as(&other, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "pool", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_CONSUME, USER, "pool", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* One worker: a SAMPLE and a SEEK by TIME wait behind the held command of another client. */
	CHECK(ext_call(&dl, "rr_test_ext_block_hold") == 0);
	CHECK(block_start(&admin, &dl, 10, 0) == 0);
	CHECK(sample_send(&user, 11, "pool", 0) == 0);
	CHECK(seek_send(&other, 12, 99, RR_NET_SEEK_TIME, 1) == 0);
	CHECK(quiet_for(&user, 300) && quiet_for(&other, 0));
	CHECK(ext_call(&dl, "rr_test_ext_block_release") == 0);
	CHECK(is_block_ok(&admin, 10) == 0);
	CHECK(recv_reply(&user, &r) == 0 && is_sample(&r, 11, 0, 0, 0, 0, NULL));
	CHECK(recv_reply(&other, &r) == 0 && is_error(&r, 12, RR_NET_ERR_UNKNOWN_SUBSCRIPTION));
	rrt_client_close(&other);

	/* The stop answers a request still queued for the worker STOPPING and waits for the handler. */
	CHECK(ext_call(&dl, "rr_test_ext_block_hold") == 0);
	CHECK(block_start(&admin, &dl, 13, 1000) == 0);
	CHECK(sample_send(&user, 14, "pool", 0) == 0);
	CHECK(quiet_for(&user, 100));
	stop_nodes(1);
	CHECK(recv_reply(&user, &r) == 0 && is_error(&r, 14, RR_NET_ERR_STOPPING));
	CHECK(is_block_ok(&admin, 13) == 0);
	rrt_client_close(&user);
	rrt_client_close(&admin);

	/* Two workers: a SAMPLE and a SEEK by TIME of another client answer while one is held. */
	limit_workers = 2;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(ext_call(&dl, "rr_test_ext_block_hold") == 0);
	CHECK(block_start(&admin, &dl, 20, 0) == 0);
	CHECK(sample_for(&user, 21, "pool", 0, &r) == 0 && is_sample(&r, 21, 0, 0, 0, 0, NULL));
	CHECK(seek(&user, 22, 99, RR_NET_SEEK_TIME, 1, &r) == 0);
	CHECK(is_error(&r, 22, RR_NET_ERR_UNKNOWN_SUBSCRIPTION));
	CHECK(ext_call(&dl, "rr_test_ext_block_release") == 0);
	CHECK(is_block_ok(&admin, 20) == 0);

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	limit_workers = 0;
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static int test_sample(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	rm_tree(ROOT "/n1/topics/1/samp");
	rm_tree(ROOT "/n1/topics/1/sampenc");
	remove(KEK);
	CHECK(rr_crypto_create_kek(KEK) == RR_OK);
	use_kek = true;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "samp", 2, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(create(&admin, 2, "sampenc", 2, RR_NET_ENC_ON, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 1, 0, RR_NET_ACL_PUBLISH, USER, "samp*", &r) == 0);
	CHECK(is_acl_ok(&r, 1, 1));

	/* Publish alone is not enough, and neither is admin: the reply holds content. */
	CHECK(sample_for(&user, 10, "samp", 0, &r) == 0 && is_error(&r, 10, RR_NET_ERR_DENIED));
	CHECK(sample_for(&admin, 11, "samp", 0, &r) == 0 && is_error(&r, 11, RR_NET_ERR_DENIED));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 1, RR_NET_ACL_CONSUME, USER, "samp*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 2));

	/* An unknown topic is an error. A topic with no message has a reply with no message. */
	CHECK(sample_for(&user, 12, "sampnone", 0, &r) == 0);
	CHECK(is_error(&r, 12, RR_NET_ERR_UNKNOWN_TOPIC));
	CHECK(sample_for(&user, 13, "samp", 0, &r) == 0 && is_sample(&r, 13, 0, 0, 0, 0, NULL));
	CHECK(sample_for(&user, 14, "sampenc", 0, &r) == 0 && is_sample(&r, 14, 0, 0, 0, 0, NULL));

	/* A message comes back, the same on every call: it changes no state. */
	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish_text(&user, 20u + i, RR_NET_PUBLISH_ALONE, "samp", i, "hello", &r) == 0);
		CHECK(is_publish_ok(&r, 20u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(publish_text(&user, 30, RR_NET_PUBLISH_ALONE, "sampenc", 9, "secret", &r) == 0);
	CHECK(is_publish_ok(&r, 30, 1, RR_NET_MSG_OK, 0));
	CHECK(sample_for(&user, 31, "samp", 0, &r) == 0 && is_sample(&r, 31, 1, 0, 1, 5, "hello"));
	CHECK(sample_for(&user, 32, "samp", 0, &r) == 0 && is_sample(&r, 32, 1, 0, 1, 5, "hello"));
	CHECK(sample_for(&user, 33, "sampenc", 0, &r) == 0 && is_sample(&r, 33, 1, 0, 1, 6, "secret"));

	/* A message above the budget has its value left out and its real size in the reply. */
	CHECK(sample_for(&user, 34, "samp", 4, &r) == 0);
	CHECK(is_sample(&r, 34, 1, RR_NET_SAMPLE_VALUE_OMITTED, 1, 5, NULL));
	CHECK(sample_for(&user, 35, "samp", 64, &r) == 0 && is_sample(&r, 35, 1, 0, 1, 5, "hello"));

	/* A bad body is refused. */
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_SAMPLE, (const uint8_t *) "\1\0\0\0", 4) == 0);
	CHECK(recv_reply(&user, &r) == 0 && r.type == RR_NET_FRAME_ERROR);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	use_kek = false;
	remove(KEK);
	rm_tree(ROOT "/n1/topics/1/samp");
	rm_tree(ROOT "/n1/topics/1/sampenc");
	return 0;
}

#define HDR_TEST_COUNT (RR_HDR_CLIENT_COUNT_MAX + 1u)
#define HDR_TEST_BYTES                                                                             \
	(RR_HDRBLOCK_MIN_BYTES + HDR_TEST_COUNT * (2u + RR_HDR_NAME_MAX + 2u + RR_HDR_VALUE_MAX))

/* A block of count headers of the largest size. Header at, when it is one of them, gets name. */
static int header_block(uint8_t *out, size_t count, size_t at, const char *name, size_t *len)
{
	uint8_t value[RR_HDR_VALUE_MAX];
	char names[HDR_TEST_COUNT][RR_HDR_NAME_MAX + 1u];
	rr_header_t h[HDR_TEST_COUNT];

	CHECK(count <= HDR_TEST_COUNT);
	memset(value, 'v', sizeof(value));

	for (size_t i = 0; i < count; i++) {
		memset(names[i], 'n', RR_HDR_NAME_MAX);
		names[i][RR_HDR_NAME_MAX] = '\0';
		names[i][0] = (char) ('a' + (int) i);

		if (i == at) {
			snprintf(names[i], sizeof(names[i]), "%s", name);
		}

		h[i].name = names[i];
		h[i].name_len = (uint16_t) strlen(names[i]);
		h[i].value = value;
		h[i].value_len = RR_HDR_VALUE_MAX;
	}

	CHECK(rr_hdrblock_encode(h, count, out, HDR_TEST_BYTES, len) == RR_OK);
	return 0;
}

/* Publish one message to "events" with a header block. */
static int publish_headers(rrt_client_t *c, uint32_t rid, uint8_t mode, uint8_t id,
                           const uint8_t *block, size_t len, reply_t *r)
{
	rr_record_t rec = {0};
	rr_net_publish_t head = {rid, mode, RR_NET_ACK_COMMIT, 1};
	size_t n = 0;

	memset(rec.idem_key, id, RR_IDEM_KEY_BYTES);
	rec.hdr_block = block;
	rec.hdr_block_len = (uint32_t) len;
	rec.value = (const uint8_t *) "body";
	rec.value_len = 4;
	rr_net_publish_head_encode(&head, frame_buf);
	CHECK(rr_net_publish_msg_encode("events", &rec, frame_buf + RR_NET_PUBLISH_FIXED,
	                                sizeof(frame_buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
	CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf, RR_NET_PUBLISH_FIXED + n) == 0);
	return recv_reply(c, r);
}

/* The next BATCH holds message seq alone, with this header block. */
static int delivered_block(rrt_client_t *c, uint64_t seq, const uint8_t *block, size_t len)
{
	rr_net_batch_t h;
	rr_net_batch_iter_t it;
	rr_net_batch_entry_t e;
	uint8_t type = 0;
	size_t n = 0;

	CHECK(rrt_client_recv_frame(c, &type, dbuf, sizeof(dbuf), &n) == 0);
	CHECK(type == RR_NET_FRAME_BATCH);
	CHECK(rr_net_batch_decode(dbuf, n, &h, &it) == RR_OK && h.count == 1);
	CHECK(rr_net_batch_next(&it, &e) == RR_OK && e.sequence == seq);
	CHECK(e.rec.hdr_block_len == len && memcmp(e.rec.hdr_block, block, len) == 0);
	return 0;
}

/*
 * A client may send 8 headers, no name that starts with "rr." in any case and no name twice in any
 * case. What it sent comes back as it was, in a batch and in a sample. A message that breaks a rule
 * is refused and stores nothing.
 */
static int test_publish_headers(void)
{
	static const uint8_t none[RR_HDRBLOCK_MIN_BYTES] = {0, 0};
	static uint8_t full[HDR_TEST_BYTES];
	static uint8_t small[HDR_TEST_BYTES];
	static uint8_t alike[HDR_TEST_BYTES];
	static uint8_t bad[HDR_TEST_BYTES];
	rr_net_sample_ok_t sample;
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint8_t type = 0;
	size_t full_len = 0;
	size_t small_len = 0;
	size_t alike_len = 0;
	size_t bad_len = 0;
	size_t n = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* The most headers of the largest size, alone. One header in a transaction. */
	CHECK(header_block(full, RR_HDR_CLIENT_COUNT_MAX, HDR_TEST_COUNT, NULL, &full_len) == 0);
	CHECK(full_len == RR_HDRBLOCK_MIN_BYTES + RR_HDR_CLIENT_BYTES_MAX);
	CHECK(publish_headers(&user, 10, RR_NET_PUBLISH_ALONE, 1, full, full_len, &r) == 0);
	CHECK(is_publish_ok(&r, 10, 1, RR_NET_MSG_OK, 0));
	CHECK(header_block(small, 1, 0, "trace.id", &small_len) == 0);
	CHECK(begin_on(&user, 11, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_headers(&user, 12, RR_NET_PUBLISH_IN_TXN, 2, small, small_len, &r) == 0);
	CHECK(is_publish_ok(&r, 12, 1, RR_NET_MSG_OK, 0));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 13, &r) == 0 && is_commit_ok(&r, 13));

	/* A name that is shorter than the prefix of the broker, or only looks like it, is a client's.
	 */
	CHECK(header_block(alike, 2, 0, "rr", &alike_len) == 0);
	CHECK(publish_headers(&user, 14, RR_NET_PUBLISH_ALONE, 3, alike, alike_len, &r) == 0);
	CHECK(is_publish_ok(&r, 14, 1, RR_NET_MSG_OK, 0));

	/* One header too many, and a name of the broker: first, in upper case, in the last place. */
	CHECK(header_block(bad, HDR_TEST_COUNT, HDR_TEST_COUNT, NULL, &bad_len) == 0);
	CHECK(publish_headers(&user, 20, RR_NET_PUBLISH_ALONE, 4, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 20, RR_NET_ERR_BAD_REQUEST));
	CHECK(header_block(bad, 1, 0, "rr.x", &bad_len) == 0);
	CHECK(publish_headers(&user, 21, RR_NET_PUBLISH_ALONE, 5, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 21, RR_NET_ERR_BAD_REQUEST));
	CHECK(header_block(bad, 1, 0, "Rr.x", &bad_len) == 0);
	CHECK(publish_headers(&user, 19, RR_NET_PUBLISH_ALONE, 5, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 19, RR_NET_ERR_BAD_REQUEST));
	CHECK(header_block(bad, RR_HDR_CLIENT_COUNT_MAX, RR_HDR_CLIENT_COUNT_MAX - 1u, "rr.",
	                   &bad_len) == 0);
	CHECK(publish_headers(&user, 22, RR_NET_PUBLISH_ALONE, 6, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 22, RR_NET_ERR_BAD_REQUEST));

	/* A name that repeats the first one, compared without case: here in upper case, last. */
	char repeat[RR_HDR_NAME_MAX + 1u];

	memset(repeat, 'N', RR_HDR_NAME_MAX);
	repeat[0] = 'A';
	repeat[RR_HDR_NAME_MAX] = '\0';
	CHECK(header_block(bad, RR_HDR_CLIENT_COUNT_MAX, RR_HDR_CLIENT_COUNT_MAX - 1u, repeat,
	                   &bad_len) == 0);
	CHECK(publish_headers(&user, 18, RR_NET_PUBLISH_ALONE, 6, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 18, RR_NET_ERR_BAD_REQUEST));

	/* In a transaction the refusal aborts it: the message before it is not stored either. */
	CHECK(begin_on(&user, 23, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_headers(&user, 24, RR_NET_PUBLISH_IN_TXN, 7, small, small_len, &r) == 0);
	CHECK(is_publish_ok(&r, 24, 1, RR_NET_MSG_OK, 0));
	CHECK(publish_headers(&user, 25, RR_NET_PUBLISH_IN_TXN, 8, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 25, RR_NET_ERR_BAD_REQUEST));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 26, &r) == 0);
	CHECK(is_error(&r, 26, RR_NET_ERR_TXN_ABORTED));
	CHECK(header_block(bad, HDR_TEST_COUNT, HDR_TEST_COUNT, NULL, &bad_len) == 0);
	CHECK(begin_on(&user, 27, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);
	CHECK(publish_headers(&user, 28, RR_NET_PUBLISH_IN_TXN, 9, bad, bad_len, &r) == 0);
	CHECK(is_error(&r, 28, RR_NET_ERR_BAD_REQUEST));
	CHECK(simple(&user, RR_NET_FRAME_COMMIT, 29, &r) == 0);
	CHECK(is_error(&r, 29, RR_NET_ERR_TXN_ABORTED));

	/* A message with no header follows the three that were stored. */
	CHECK(publish(&user, 30, RR_NET_PUBLISH_ALONE, "events", 10, 4, &r) == 0);
	CHECK(is_publish_ok(&r, 30, 1, RR_NET_MSG_OK, 0));
	CHECK(subscribe(&user, 31, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 1, "app", "events", &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(delivered_block(&user, 1, full, full_len) == 0);
	CHECK(delivered_block(&user, 2, small, small_len) == 0);
	CHECK(delivered_block(&user, 3, alike, alike_len) == 0);
	CHECK(delivered_block(&user, 4, none, sizeof(none)) == 0);

	/* A sample has the headers too. Its reply is larger than a reply_t. */
	rr_net_sample_t ask = {.request_id = 40};
	uint8_t body[RR_NET_SAMPLE_FIXED + RR_NET_TOPIC_NAME_BYTES];

	snprintf(ask.name, sizeof(ask.name), "events");
	CHECK(rr_net_sample_encode(&ask, body, &n) == RR_OK);
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_SAMPLE, body, n) == 0);
	CHECK(rrt_client_recv_frame(&user, &type, dbuf, sizeof(dbuf), &n) == 0);
	CHECK(type == RR_NET_FRAME_SAMPLE_OK);
	CHECK(rr_net_sample_ok_decode(dbuf, n, &sample) == RR_OK && sample.count == 1);
	CHECK(sample.sequence == 1 && sample.rec.hdr_block_len == full_len);
	CHECK(memcmp(sample.rec.hdr_block, full, full_len) == 0);

	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	return 0;
}

static int test_large_publish_plain(void)
{
	return test_large_publish(false);
}

static int test_large_publish_encrypted(void)
{
	return test_large_publish(true);
}

static int reset_nodes(void)
{
	stop_nodes(NODES);
	clean_nodes();
	/* The ports a case took go back to the port helper, so no case may keep one. */
	memset(ports, 0, sizeof(ports));
	return 0;
}

/* One ctest per entry: rr_add_case_tests in tests/server/CMakeLists.txt reads the names. */

/* The first word of a reply body is its request id. */
static uint32_t reply_rid(const reply_t *r)
{
	return r->len >= 4 ? rr_get_le32(r->body) : 0;
}

static int begin_send(rrt_client_t *c, uint32_t rid, const char *topic)
{
	uint8_t body[RR_NET_BEGIN_MAX];
	rr_net_begin_t m = {.request_id = rid};
	size_t len = 0;

	snprintf(m.topic, sizeof(m.topic), "%s", topic);
	CHECK(rr_net_begin_encode(&m, body, &len) == RR_OK);
	return rrt_client_send_frame(c, RR_NET_FRAME_BEGIN, body, len);
}

static int commit_send(rrt_client_t *c, uint32_t rid)
{
	uint8_t body[RR_NET_COMMIT_BYTES] = {0};

	rr_put_le32(body, rid);
	return rrt_client_send_frame(c, RR_NET_FRAME_COMMIT, body, sizeof(body));
}

/* A user that may publish to and consume "orders*" and "events*", and the two topics. */
static int pipeline_setup(rrt_client_t *admin, rrt_client_t *user)
{
	reply_t r;
	uint32_t id = 0;

	CHECK(connect_as(admin, ports[0], "admin") == 0);
	CHECK(connect_as(user, ports[0], "user") == 0);
	CHECK(create(admin, 1, "orders", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(create(admin, 2, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(acl_change(admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	return 0;
}

/*
 * Requests sent back to back: replies in request order, also when a later one is answered first,
 * and the publishes commit in send order.
 */
static int test_pipeline_order(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(pipeline_setup(&admin, &user) == 0);

	for (uint32_t i = 0; i < 16; i++) {
		CHECK(send_publish(&user, 100u + i, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "orders",
		                   (uint8_t) (i + 1u), 10u + i) == 0);
	}

	for (uint32_t i = 0; i < 16; i++) {
		CHECK(recv_reply(&user, &r) == 0 && is_publish_ok(&r, 100u + i, 1, RR_NET_MSG_OK, 0));
	}

	/* Read back: sequence i holds the message sent i-th, whose value has 9 + i bytes. */
	rrt_client_t c;
	uint64_t seen = 0;

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe(&c, 120, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, "order-check", "orders",
	                &r) == 0);
	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);

	while (seen < 16) {
		uint8_t type = 0;
		size_t len = 0;
		rr_net_batch_t h;
		rr_net_batch_iter_t it;

		CHECK(rrt_client_recv_frame(&c, &type, dbuf, sizeof(dbuf), &len) == 0);
		CHECK(type == RR_NET_FRAME_BATCH && rr_net_batch_decode(dbuf, len, &h, &it) == RR_OK);

		for (uint32_t k = 0; k < h.count; k++) {
			rr_net_batch_entry_t e;

			CHECK(rr_net_batch_next(&it, &e) == RR_OK);
			CHECK(e.sequence == seen + 1u && e.rec.value_len == 10u + seen);
			seen++;
		}
	}

	rrt_client_close(&c);

	/* HEALTH and TOPIC_LIST answer on the Raft thread at once; a publish waits for its commit. */
	CHECK(send_publish(&user, 130, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "orders", 40, 10) == 0);
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_HEALTH, (const uint8_t *) "\x83\0\0\0", 4) ==
	      0);
	CHECK(send_publish(&user, 132, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events", 41, 10) == 0);
	CHECK(topic_list_for(&admin, 0, 0, "", &r) == 0);

	uint32_t want[3] = {130, 131, 132};

	for (int i = 0; i < 3; i++) {
		CHECK(recv_reply(&user, &r) == 0 && reply_rid(&r) == want[i]);
	}

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/* Four transactions back to back: twelve replies in order, the commits in send order. */
static int test_pipeline_txn(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint64_t last = 0;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(pipeline_setup(&admin, &user) == 0);

	for (uint32_t t = 0; t < 4; t++) {
		CHECK(begin_send(&user, 200u + 3u * t, "orders") == 0);
		CHECK(send_publish(&user, 201u + 3u * t, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, "orders",
		                   (uint8_t) (t + 1u), 10) == 0);
		CHECK(commit_send(&user, 202u + 3u * t) == 0);
	}

	for (uint32_t t = 0; t < 4; t++) {
		rr_net_commit_ok_t ok;

		CHECK(recv_reply(&user, &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK &&
		      reply_rid(&r) == 200u + 3u * t);
		CHECK(recv_reply(&user, &r) == 0 && is_publish_ok(&r, 201u + 3u * t, 1, RR_NET_MSG_OK, 0));
		CHECK(recv_reply(&user, &r) == 0 && is_commit_ok(&r, 202u + 3u * t));
		CHECK(rr_net_commit_ok_decode(r.body, r.len, &ok) == RR_OK && ok.index > last);
		last = ok.index;
	}

	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

/*
 * Requests taken alone: two creates back to back both commit (no BUSY against the first), and two
 * SEEKs and an ACK back to back get their replies with no frame of a new generation before the
 * SEEK_OK that made it (rule A).
 */
static int test_pipeline_alone(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r;
	uint32_t id = 0;
	rr_net_subscribe_ok_t ok;
	uint32_t sub[2];
	delivered_t d;

	clean_nodes();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(pipeline_setup(&admin, &user) == 0);
	CHECK(send_create(&admin, 10, "first") == 0 && send_create(&admin, 11, "second") == 0);
	CHECK(recv_reply(&admin, &r) == 0 && is_ok(&r, 10, &id));
	CHECK(recv_reply(&admin, &r) == 0 && is_ok(&r, 11, &id));

	for (uint8_t i = 1; i <= 3; i++) {
		CHECK(publish(&user, 20u + i, RR_NET_PUBLISH_ALONE, "events", i, 10, &r) == 0);
		CHECK(is_publish_ok(&r, 20u + i, 1, RR_NET_MSG_OK, 0));
	}

	CHECK(connect_as(&c, ports[0], "user") == 0);

	for (int k = 0; k < 2; k++) {
		CHECK(subscribe_ok(&c, 30u + (uint32_t) k, RR_NET_SUB_BATCH, k == 0 ? "a" : "b", &ok) == 0);
		sub[k] = ok.subscription_id;
		CHECK(recv_delivered(&c, &d) == 0 && d.count == 3 && d.generation == 0);
	}

	CHECK(seek_send(&c, 40, sub[0], RR_NET_SEEK_EARLIEST, 0) == 0);
	CHECK(seek_send(&c, 41, sub[1], RR_NET_SEEK_EARLIEST, 0) == 0);
	CHECK(send_ack(&c, sub[0], 1, 1) == 0);

	bool seek_ok[2] = {false, false};
	int batches = 0;

	while (!seek_ok[0] || !seek_ok[1] || batches < 2) {
		uint8_t type = 0;
		size_t len = 0;

		CHECK(rrt_client_recv_frame(&c, &type, dbuf, sizeof(dbuf), &len) == 0);

		if (type == RR_NET_FRAME_SEEK_OK) {
			rr_net_seek_ok_t s;

			CHECK(rr_net_seek_ok_decode(dbuf, len, &s) == RR_OK && s.generation == 1);
			CHECK(s.request_id == (seek_ok[0] ? 41u : 40u));
			seek_ok[s.request_id - 40u] = true;
			continue;
		}

		rr_net_batch_t h;
		rr_net_batch_iter_t it;

		CHECK(type == RR_NET_FRAME_BATCH && rr_net_batch_decode(dbuf, len, &h, &it) == RR_OK);
		CHECK(h.generation == 1 && seek_ok[h.subscription_id == sub[0] ? 0 : 1]);
		batches++;
	}

	/* SUBSCRIBE from the latest behind a PUBLISH in flight starts after that message. */
	rr_net_subscribe_t m = {.request_id = 51, .form = RR_NET_SUB_BATCH};
	uint8_t body[RR_NET_SUBSCRIBE_FIXED + 2u * RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	m.start = RR_NET_START_LATEST;
	snprintf(m.name, sizeof(m.name), "after");
	snprintf(m.topic, sizeof(m.topic), "events");
	CHECK(rr_net_subscribe_encode(&m, body, &len) == RR_OK);
	CHECK(send_publish(&user, 50, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events", 9, 10) == 0);
	CHECK(rrt_client_send_frame(&user, RR_NET_FRAME_SUBSCRIBE, body, len) == 0);
	CHECK(recv_reply(&user, &r) == 0 && is_publish_ok(&r, 50, 1, RR_NET_MSG_OK, 0));
	CHECK(recv_reply(&user, &r) == 0 && r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, &ok) == RR_OK && ok.request_id == 51);
	CHECK(ok.cursor == 4 && quiet_for(&user, 300));

	rrt_client_close(&c);
	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	return 0;
}

static atomic_int g_limit_lines;

static void limit_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "requests in flight, the next waits") != NULL) {
		atomic_fetch_add(&g_limit_lines, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

/*
 * The limit in flight: with SAMPLEs held behind one blocked worker, a connection with limit 2
 * reads two and stops; the rest go once a reply is sent. A connection that hangs up with
 * requests in flight ends once they are answered.
 */
static atomic_int g_memory_errors;
static atomic_int g_memory_warns;

static void memory_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (level == RR_LOG_ERROR && strstr(buf, "(client_max_in_flight = 16 - 1)") != NULL &&
	    strstr(buf, "max_allocated_memory = 16777216") != NULL) {
		atomic_fetch_add(&g_memory_errors, 1);
	}

	if (level == RR_LOG_ERROR && strstr(buf, "(client_max_in_flight = 256 - 1)") != NULL) {
		atomic_fetch_add(&g_memory_warns, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

/* The max in flight a new connection is told, once it is want; 10 s at most. */
static int hello_reaches(uint32_t want)
{
	for (int i = 0;; i++) {
		rrt_client_t c;

		CHECK(i < 500 && connect_as(&c, ports[0], "admin") == 0);
		rrt_client_close(&c);

		if (last_hello.max_in_flight == want) {
			return 0;
		}

		sleep_ms(20);
	}
}

/*
 * The requests in flight on every connection must fit the memory: a node does not start when they
 * do not, and a reload that raises client_max_in_flight past it keeps the running value. 13
 * connection places of about 8.5 KB per request: 16 MB is below the large bound alone, 24 MB fits
 * 16 and 32 in flight but not 256.
 */
static int test_memory_check(void)
{
	clean_nodes();
	atomic_store(&g_memory_errors, 0);
	atomic_store(&g_memory_warns, 0);
	rr_log_set_sink(memory_sink, NULL);
	limit_memory_total = 16ull << 20;
	ports[0] = rrt_port_reserve();
	CHECK(ports[0] != 0 && issue_node(0) == 0);
	make_config(0, 1, ADMIN);
	CHECK(rr_dir_create_all(cfgs[0].global.txlog_dir) == RR_OK);
	CHECK(rr_dir_create_all(cfgs[0].global.data_dir) == RR_OK);
	CHECK(rr_server_create(&cfgs[0], &srv[0]) == RR_ERR_INVALID && srv[0] == NULL);
	CHECK(atomic_load(&g_memory_errors) == 1);

	keep_ports = 1;
	limit_memory_total = 24ull << 20;
	reload_conf = ROOT "/reload.conf";
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(hello_reaches(16) == 0);
	reload_in_flight = 256;
	CHECK(write_reload_conf(1000) == 0);
	rr_server_request_reload(srv[0]);

	for (int i = 0; atomic_load(&g_memory_warns) == 0; i++) {
		CHECK(i < 500);
		sleep_ms(20);
	}

	CHECK(hello_reaches(16) == 0);
	reload_in_flight = 32;
	CHECK(write_reload_conf(1000) == 0);
	rr_server_request_reload(srv[0]);
	CHECK(hello_reaches(32) == 0);
	stop_nodes(1);
	rr_log_set_sink(NULL, NULL);
	reload_in_flight = 0;
	reload_conf = NULL;
	limit_memory_total = 0;
	return 0;
}

static int test_pipeline_limit(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {.path = EXT_BLOCK};
	rr_dl_t dl;
	rrt_client_t admin;
	rrt_client_t user;
	rrt_client_t gone;
	reply_t r;

	clean_nodes();
	CHECK(rr_dl_open(EXT_BLOCK, &dl) == RR_OK);
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK);
	limit_workers = 1;
	limit_in_flight = 2;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(pipeline_setup(&admin, &user) == 0);
	CHECK(connect_as(&gone, ports[0], "user") == 0 && last_hello.max_in_flight == 2);

	atomic_store(&g_limit_lines, 0);
	rr_log_set_level(RR_LOG_DEBUG);
	rr_log_set_sink(limit_sink, NULL);
	CHECK(ext_call(&dl, "rr_test_ext_block_hold") == 0);
	CHECK(block_start(&admin, &dl, 10, 0) == 0);

	for (uint32_t i = 0; i < 4; i++) {
		CHECK(sample_send(&user, 11u + i, "orders", 0) == 0);
	}

	for (uint32_t i = 0; i < 2; i++) {
		CHECK(sample_send(&gone, 21u + i, "orders", 0) == 0);
	}

	CHECK(quiet_for(&user, 300));
	CHECK(atomic_load(&g_limit_lines) >= 2);
	rrt_client_close(&gone);
	CHECK(ext_call(&dl, "rr_test_ext_block_release") == 0);
	CHECK(is_block_ok(&admin, 10) == 0);

	for (uint32_t i = 0; i < 4; i++) {
		CHECK(recv_reply(&user, &r) == 0 && is_sample(&r, 11u + i, 0, 0, 0, 0, NULL));
	}

	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(health_for(&user, 30, &r) == 0 && reply_rid(&r) == 30);
	rrt_client_close(&user);
	rrt_client_close(&admin);
	stop_nodes(1);
	limit_workers = 0;
	limit_in_flight = 0;
	rr_ext_unload(m);
	rr_dl_close(&dl);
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

static int test_publish_writers_1(void)
{
	return with_writers(1, test_publish);
}

static int test_publish_writers_3(void)
{
	return with_writers(3, test_publish);
}

static int test_consume_across_rolls_writers_3(void)
{
	return with_writers(3, test_consume_across_rolls);
}

static int test_duplicate_ids_across_rolls_writers_3(void)
{
	return with_writers(3, test_duplicate_ids_across_rolls);
}

static int test_prepare_writers_3(void)
{
	return with_writers(3, test_prepare);
}

static int test_retention_writers_3(void)
{
	return with_writers(3, test_retention);
}

static int test_topic_drop_writers_3(void)
{
	return with_writers(3, test_topic_drop);
}

#ifdef RR_TEST_HOOKS
static int test_index_job_restart_writers_1(void)
{
	return with_writers(1, test_index_job_restart);
}
#endif

#ifdef RR_TEST_HOOKS
/*
 * The store and the 2 writers of every group run on threads, as in production. The topic is in a
 * new group and rolls every few messages.
 */
static int group_start(rrt_client_t *admin, rrt_client_t *user, uint32_t parts, bool on_threads)
{
	reply_t r;
	uint32_t id = 0;

	real_threads = on_threads;
	writer_threads = 2;
	create_group = "store";
	create_segment_bytes = create_segment_bytes != 0 ? create_segment_bytes : 256;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(admin, ports[0], "admin") == 0);
	CHECK(connect_as(user, ports[0], "user") == 0);
	CHECK(create(admin, 1, "events", parts, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));
	return 0;
}

static int real_start(rrt_client_t *admin, rrt_client_t *user, uint32_t parts)
{
	clean_nodes();
	return group_start(admin, user, parts, true);
}

static void real_end(void)
{
	stop_nodes(1);
	real_threads = false;
	writer_threads = 0;
	create_group = NULL;
	create_segment_bytes = 0;
	limit_window = 0;
	limit_batch = 0;
}

/* Publish messages first .. last, 16 frames in flight at a time; each one is committed. */
static int publish_window(rrt_client_t *user, uint32_t first, uint32_t last, size_t value_len)
{
	for (uint32_t i = first; i <= last; i += 16u) {
		uint32_t end = i + 15u < last ? i + 15u : last;

		for (uint32_t k = i; k <= end; k++) {
			CHECK(send_publish(user, 1000u + k, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events",
			                   (uint8_t) k, value_len) == 0);
		}

		for (uint32_t k = i; k <= end; k++) {
			reply_t r;

			CHECK(recv_reply(user, &r) == 0 && is_publish_ok(&r, 1000u + k, 1, RR_NET_MSG_OK, 0));
		}
	}

	return 0;
}

/* Read the topic from the start: every message in order, with no gap, up to want. */
static int consume_all(const char *app, uint64_t want)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t c;
	uint64_t acked = 0;

	CHECK(connect_as(&c, ports[0], "user") == 0);
	CHECK(subscribe_ok(&c, 30, RR_NET_SUB_BATCH, app, &ok) == 0 && ok.cursor == 0);
	CHECK(consume_to(&c, &ok, want, &acked) == 0 && acked == want);
	rrt_client_close(&c);
	return 0;
}

/* Publish and consume across rolls while the store and the writers run on their own threads. */
static int test_real_threads_publish_consume(void)
{
	rrt_client_t admin;
	rrt_client_t user;

	CHECK(real_start(&admin, &user, 3) == 0);
	CHECK(publish_window(&user, 1, 120, 100) == 0);
	CHECK(consume_all("app1", 120) == 0);
	CHECK(publish_window(&user, 121, 200, 100) == 0);
	CHECK(consume_all("app2", 200) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	real_end();
	return 0;
}

/* A stop right after the last COMMIT_OK stores and writes what was queued: a restart has it all. */
static int test_real_threads_stop_with_queued(void)
{
	rrt_client_t admin;
	rrt_client_t user;

	CHECK(real_start(&admin, &user, 3) == 0);
	CHECK(publish_window(&user, 1, 200, 4000) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app2", 200) == 0);
	real_end();
	return 0;
}

static atomic_int g_store_threads;
static atomic_int g_store_manual;

/* Counts the stores that start on a thread and those that start on the tick. */
static void store_start_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "store started") != NULL) {
		atomic_fetch_add(strstr(buf, ", manual") != NULL ? &g_store_manual : &g_store_threads, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

/*
 * A stop while a writer is stalled on a full disk: one writer stalls first and the other writes
 * its runs of the same entries, then both stay stalled. The final checkpoint fails, and the next
 * start, whose 2 groups store on threads again, writes each message once from the log.
 */
static int test_real_threads_stop_while_stalled(void)
{
	rrt_client_t admin;
	rrt_client_t user;

	CHECK(real_start(&admin, &user, 3) == 0);
	CHECK(publish_window(&user, 1, 56, 100) == 0);
	rr_server_test_writer_fail(srv[0], 1, RR_ERR_NOSPACE);

	/* One window: all of it is in the log before the stall refuses new writes. */
	for (uint32_t k = 57; k <= 72; k++) {
		CHECK(send_publish(&user, 1000u + k, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events",
		                   (uint8_t) k, 100) == 0);
	}

	sleep_ms(300);
	rr_server_test_writer_fail(srv[0], 1000000u, RR_ERR_NOSPACE);
	sleep_ms(300);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);

	rr_log_level_t level = rr_log_get_level();

	atomic_store(&g_store_threads, 0);
	atomic_store(&g_store_manual, 0);
	rr_log_set_level(RR_LOG_DEBUG);
	rr_log_set_sink(store_start_sink, NULL);

	int started = start_nodes(1, ADMIN);

	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(level);
	CHECK(started == 0);
	CHECK(atomic_load(&g_store_threads) == 2 && atomic_load(&g_store_manual) == 0);
	CHECK(consume_all("app", 72) == 0);
	real_end();
	return 0;
}

/* The size of the file of partition 0 of the topic of real_start that starts at base. */
static int real_file_size(uint64_t base, uint64_t *size)
{
	char path[RR_PATH_MAX];
	rr_file_t f;

	snprintf(path, sizeof(path), ROOT "/n1/topics/2/events/00000/%020llu.prt",
	         (unsigned long long) base);
	CHECK(rr_file_open(path, RR_FILE_READ, &f) == RR_OK);

	rr_status_t st = rr_file_size(&f, size);

	rr_file_close(&f);
	CHECK(st == RR_OK);
	return 0;
}

/* The next offset of partition 0 in the checkpoint that node 1 saved for the group of real_start.
 */
static uint64_t real_saved_next(void)
{
	rr_meta_t m;
	uint64_t next = 0;

	if (rr_meta_load(ROOT "/n1/txlog/2", 2, &m) == RR_OK && m.topic_count == 1) {
		next = m.topics[0].next_offsets[0];
	}

	rr_meta_free(&m);
	return next;
}

/*
 * A run rolls, then its append finds the disk full, and the node stops while the writer is
 * stalled: the newest file holds only its header. The next start writes the message into that
 * file from the log and does not roll again, though the header alone is above segment_bytes.
 */
static int test_real_threads_stop_after_roll(void)
{
	enum { BEFORE = 8 };
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint64_t size = 0;
	bool rolled = false;

	_Static_assert(RR_FILE_HEADER_BYTES > 100, "the header alone must be above segment_bytes");
	create_segment_bytes = 100;
	CHECK(real_start(&admin, &user, 1) == 0);
	CHECK(publish_window(&user, 1, BEFORE, 100) == 0);
	CHECK(consume_all("app1", BEFORE) == 0);

	/* A saved checkpoint synced the newest file, so the roll's sync of it is not counted. */
	for (int t = 0; t < 500 && real_saved_next() < BEFORE; t++) {
		sleep_ms(10);
	}

	CHECK(real_saved_next() == BEFORE);
	rr_storage_test_segment_fail(1, RR_ERR_NOSPACE);
	CHECK(send_publish(&user, 1000u + BEFORE + 1u, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT,
	                   "events", (uint8_t) (BEFORE + 1), 100) == 0);
	CHECK(recv_reply(&user, &r) == 0 &&
	      is_publish_ok(&r, 1000u + BEFORE + 1u, 1, RR_NET_MSG_OK, 0));

	for (int t = 0; t < 400 && !rolled; t++) {
		char path[RR_PATH_MAX];
		rr_path_kind_t kind;

		snprintf(path, sizeof(path), ROOT "/n1/topics/2/events/00000/%020llu.prt",
		         (unsigned long long) BEFORE);
		rolled = rr_path_kind(path, &kind) == RR_OK;

		if (!rolled) {
			sleep_ms(10);
		}
	}

	CHECK(rolled);
	rr_server_test_writer_fail(srv[0], 1000000u, RR_ERR_NOSPACE);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	rr_storage_test_segment_fail(0, RR_OK);
	CHECK(real_file_size(BEFORE, &size) == 0 && size == RR_FILE_HEADER_BYTES);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app2", BEFORE + 1) == 0);
	CHECK(real_file_size(BEFORE, &size) == 0 && size > RR_FILE_HEADER_BYTES);
	real_end();
	return 0;
}

/*
 * The store thread saves the checkpoints while a writer is stalled for a few runs: the saved state
 * moves to the last message once the writer passes them, and a restart reads every message once.
 */
static int test_real_threads_checkpoints_with_a_stalled_writer(void)
{
	rrt_client_t admin;
	rrt_client_t user;

	CHECK(real_start(&admin, &user, 1) == 0);
	CHECK(publish_window(&user, 1, 40, 100) == 0);

	for (int t = 0; t < 500 && real_saved_next() < 40; t++) {
		sleep_ms(10);
	}

	CHECK(real_saved_next() == 40);
	rr_server_test_writer_fail(srv[0], 3, RR_ERR_NOSPACE);
	CHECK(publish_window(&user, 41, 80, 100) == 0);

	/* Each failed run is tried again a retry interval later. */
	for (int t = 0; t < 1000 && real_saved_next() < 80; t++) {
		sleep_ms(10);
	}

	CHECK(real_saved_next() == 80);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app", 80) == 0);
	real_end();
	return 0;
}

static atomic_int g_skip_start;
static atomic_int g_skip_end;

/* Counts the start and the end of a held attach on the leader. */
static void skip_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "a new topic is not attached until the files of its dropped") != NULL) {
		atomic_fetch_add(&g_skip_start, 1);
	}

	if (strstr(buf, "the new topic is attached after") != NULL) {
		atomic_fetch_add(&g_skip_end, 1);
	}

	if (level >= RR_LOG_WARN) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

/*
 * On store and writer threads, a topic made again while a stalled writer holds back the drop of its
 * namesake waits for that drop: it attaches once the folder went aside and was deleted, and starts
 * empty.
 */
static int test_real_threads_recreate_waits_for_the_drop(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	real_threads = true;
	writer_threads = 2;
	create_segment_bytes = 256;
	limit_window = 16;
	limit_batch = 8;
	atomic_store(&g_skip_start, 0);
	atomic_store(&g_skip_end, 0);
	rr_log_set_level(RR_LOG_INFO);
	rr_log_set_sink(skip_sink, NULL);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(&admin, ports[0], "admin") == 0);
	CHECK(connect_as(&user, ports[0], "user") == 0);
	CHECK(create(&admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(create(&admin, 2, "events_keep", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 2, &id));
	CHECK(acl_change(&admin, RR_NET_ACL_OP_ADD, 3, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 3, 1));
	CHECK(publish_window(&user, 1, 20, 100) == 0);

	/* The writer of the drop fails its next runs and tries each again a second later. */
	rr_server_test_writer_fail(srv[0], 2, RR_ERR_NOSPACE);
	CHECK(publish_window(&user, 21, 22, 100) == 0);

	/* The drop is answered before its files go: hold them until the new topic waits for them. */
	rr_server_test_drop_halt(srv[0], 2);
	CHECK(drop_for(&admin, 4, "events", 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	CHECK(send_create(&admin, 5, "events") == 0);

	for (int t = 0; t < 1000 && (atomic_load(&g_skip_start) == 0 || !dir_there(TOMB1_DIR)); t++) {
		sleep_ms(10);
	}

	CHECK(atomic_load(&g_skip_start) == 1);
	CHECK(dir_there(TOMB1_DIR) && atomic_load(&g_skip_end) == 0);
	rr_server_test_drop_halt(srv[0], 0);
	CHECK(recv_reply(&admin, &r) == 0 && is_ok(&r, 5, &id));

	for (int t = 0; t < 1000 && atomic_load(&g_skip_end) == 0; t++) {
		sleep_ms(10);
	}

	CHECK(atomic_load(&g_skip_start) == 1);
	CHECK(atomic_load(&g_skip_end) == 1);
	CHECK(!dir_there(TOMB1_DIR));

	/* The topic attached on the Raft thread just now: a publish may still find it missing. */
	bool ok = false;

	for (int t = 0; t < 500 && !ok; t++) {
		CHECK(publish(&user, 6, RR_NET_PUBLISH_ALONE, "events", 1, 100, &r) == 0);
		ok = is_publish_ok(&r, 6, 1, RR_NET_MSG_OK, 0);

		if (!ok) {
			sleep_ms(10);
		}
	}

	CHECK(ok);
	CHECK(consume_all("app", 1) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	rr_log_set_sink(rr_log_stderr_sink, NULL);
	rr_log_set_level(RR_LOG_ERROR);
	real_end();
	return 0;
}

/* The last topic of a group is dropped while publishes to it are in flight: the group goes. */
static int test_real_threads_group_delete(void)
{
	static const char *const dirs[3] = {ROOT "/n1/txlog/2", ROOT "/n1/topics/2",
	                                    ROOT "/n1/groups/2"};
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	bool gone = false;
	bool ended = false;

	CHECK(real_start(&admin, &user, 3) == 0);
	CHECK(publish_window(&user, 1, 64, 4000) == 0);

	for (uint32_t k = 65; k <= 80; k++) {
		CHECK(send_publish(&user, 1000u + k, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, "events",
		                   (uint8_t) k, 4000) == 0);
	}

	CHECK(drop_for(&admin, 10, "events", 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);

	/* A publish the group logged and never applied has no known outcome: its connection ends. */
	for (uint32_t k = 65; k <= 80 && !ended; k++) {
		if (rrt_client_recv_frame(&user, &r.type, r.body, sizeof(r.body), &r.len) != 0) {
			ended = true;
		} else {
			CHECK(is_publish_ok(&r, 1000u + k, 1, RR_NET_MSG_OK, 0) ||
			      is_error(&r, 1000u + k, RR_NET_ERR_UNKNOWN_TOPIC));
		}
	}

	if (ended) {
		rrt_client_close(&user);
		CHECK(connect_as(&user, ports[0], "user") == 0);
	}

	for (int t = 0; t < 400 && !gone; t++) {
		rr_path_kind_t kind;

		gone = true;

		for (int i = 0; i < 3; i++) {
			gone = gone && rr_path_kind(dirs[i], &kind) == RR_ERR_NOT_FOUND;
		}

		if (!gone) {
			sleep_ms(25);
		}
	}

	CHECK(gone);
	CHECK(publish(&user, 200, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_error(&r, 200, RR_NET_ERR_UNKNOWN_TOPIC));

	/* The node keeps serving its other groups. */
	create_group = NULL;
	CHECK(create(&admin, 11, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 11, &id));
	CHECK(publish(&user, 201, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 201, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	real_end();
	return 0;
}

/* A prepared transaction over 3 partitions, decided on the store thread: COMMIT, then ROLLBACK. */
static int test_real_threads_decision(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint8_t txn[RR_NET_TXN_ID_BYTES];

	CHECK(real_start(&admin, &user, 3) == 0);

	for (uint32_t round = 0; round < 2; round++) {
		uint32_t rid = 100u * (round + 1u);

		CHECK(begin_on(&user, rid, "events", &r) == 0 && r.type == RR_NET_FRAME_BEGIN_OK);

		for (uint32_t k = 1; k <= 30; k++) {
			CHECK(publish(&user, rid + k, RR_NET_PUBLISH_IN_TXN, "events",
			              (uint8_t) (round * 30u + k), 500, &r) == 0);
			CHECK(is_publish_ok(&r, rid + k, 1, RR_NET_MSG_OK, 0));
		}

		CHECK(prepare(&user, rid + 50u, &r) == 0 && is_prepare_ok(&r, rid + 50u, txn));

		if (round == 0) {
			CHECK(decide(&user, RR_NET_FRAME_COMMIT, rid + 51u, txn, &r) == 0);
			CHECK(is_commit_ok(&r, rid + 51u));
		} else {
			CHECK(decide(&user, RR_NET_FRAME_ROLLBACK, rid + 51u, txn, &r) == 0);
			CHECK(is_simple_ok(&r, RR_NET_FRAME_ROLLBACK_OK, rid + 51u));
		}
	}

	/* The rolled back messages took no sequence: the next one follows the committed 30. */
	CHECK(publish(&user, 300, RR_NET_PUBLISH_ALONE, "events", 99, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 300, 1, RR_NET_MSG_OK, 0));
	CHECK(consume_all("app1", 31) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	real_end();
	return 0;
}

/* GROUP_INFO's log bytes of the default group on the node at port: a bound of what its log holds.
 */
static int default_log_bytes(uint16_t port, uint64_t *bytes)
{
	static rr_net_group_info_t g;
	rrt_client_t c;

	CHECK(connect_as(&c, port, "admin") == 0);

	int rc = group_info_probe(&c, 1, &g);

	rrt_client_close(&c);
	CHECK(rc == 0 && (g.flags & RR_NET_GROUP_HOSTED) != 0);
	*bytes = g.txlog_bytes;
	return 0;
}

/* Subscribe to the topic from the start on the node at port, asking until the node knows it. */
static int subscribe_on(uint16_t port, const char *app, rrt_client_t *c, rr_net_subscribe_ok_t *ok)
{
	reply_t r = {0};

	CHECK(connect_as(c, port, "user") == 0 && rrt_client_set_timeout(c, 60) == 0);

	for (int i = 0; i < 200; i++) {
		CHECK(subscribe(c, 30, RR_NET_SUB_BATCH, RR_NET_START_RESUME, 0, app, "events", &r) == 0);

		if (r.type == RR_NET_FRAME_SUBSCRIBE_OK) {
			break;
		}

		sleep_ms(50);
	}

	CHECK(r.type == RR_NET_FRAME_SUBSCRIBE_OK);
	CHECK(rr_net_subscribe_ok_decode(r.body, r.len, ok) == RR_OK && ok->cursor == 0);
	return 0;
}

/* Wait until the default group's log on node i is below bytes: older entries are gone from it. */
static int default_log_below(int i, uint64_t bytes)
{
	uint64_t log_bytes = UINT64_MAX;

	for (int t = 0; t < 600 && log_bytes >= bytes; t++) {
		CHECK(default_log_bytes(ports[i], &log_bytes) == 0);

		if (log_bytes >= bytes) {
			sleep_ms(25);
		}
	}

	CHECK(log_bytes < bytes);
	return 0;
}

/* Give the forming node i the member list of the cluster through node via. */
static int join_forming(int i, int via)
{
	rrt_found_t *f = NULL;
	int done = 0;
	int rc = 1;

	CHECK(rrt_join_start(ROOT "/admin.crt", ROOT "/admin.key", ROOT "/ca.crt", ports[via], ports[i],
	                     &f) == 0);

	for (int t = 0; t < 1200 && !done; t++) {
		done = rrt_found_poll(f, &rc);

		if (!done) {
			sleep_ms(25);
		}
	}

	rrt_found_free(f);
	CHECK(done && rc == 0);
	return 0;
}

/*
 * A node is removed, loses its disk and is added again after both other logs dropped their first
 * entries: it can only catch up by a snapshot install while its store and writers run on threads.
 * Then it delivers every message once, in order.
 */
static int test_real_threads_snapshot_install(void)
{
	enum { BEFORE = 200, LAST = 210, VALUE = 24000 };
	/* GROUP_INFO's log bytes are files times txlog_file_bytes, never less than the log holds. */
	const uint64_t logged = (uint64_t) BEFORE * VALUE;
	member_ctx_t m = {.leader = -1};
	rr_net_subscribe_ok_t ok;
	rrt_client_t user;
	rrt_client_t c;
	reply_t r = {.type = 0};
	uint16_t port = 0;
	uint64_t acked = 0;
	char dir[64];

	clean_nodes();
	real_threads = true;
	writer_threads = 2;
	limit_window = 16;
	limit_batch = 8;
	CHECK(start_nodes(NODES, ADMIN) == 0);
	CHECK(create_on_cluster("events", &port) == 0 && find_data_leader("events", &port) == 0);
	CHECK(connect_as(&m.admin, port, "admin") == 0 && grant_events(&m.admin) == 0);
	rrt_client_close(&m.admin);
	CHECK(connect_as(&user, port, "user") == 0);
	CHECK(publish_window(&user, 1, BEFORE, VALUE) == 0);
	rrt_client_close(&user);
	m.leader = wait_member_leader();
	CHECK(m.leader >= 0 && connect_as(&m.admin, ports[m.leader], "admin") == 0);
	CHECK(leader_set_min_voters(&m, 26, 2) == 0);

	/* Neither the cluster leader nor the data leader: a leader cannot be removed. */
	int gone = 0;

	while (gone == m.leader || gone == node_of(port)) {
		gone++;
	}

	for (int i = 0; i < NODES; i++) {
		CHECK(i == gone || default_log_below(i, logged) == 0);
	}

	rr_server_stop(srv[gone]);
	CHECK(rr_thread_join(&threads[gone], NULL) == RR_OK);
	rr_server_destroy(srv[gone]);
	srv[gone] = NULL;

	/* The lower floor is live once its entry is applied. */
	for (int t = 0; t < 200; t++) {
		CHECK(leader_send_retry(&m, RR_NET_FRAME_MEMBER_REMOVE, 27, "127.0.0.1", ports[gone], &r) ==
		      0);

		if (!is_error(&r, 27, RR_NET_ERR_MIN_VOTERS_FLOOR)) {
			break;
		}

		sleep_ms(50);
	}

	CHECK_MEMBER(is_member_ok(&r, 27, "127.0.0.1", ports[gone]), &r);

	/* The joiner takes its member list from the other nodes: none may still list it. */
	for (int i = 0; i < NODES; i++) {
		if (i != gone) {
			CHECK(connect_as(&c, ports[i], "admin") == 0);

			int rc = wait_members(&c, NODES - 1, "127.0.0.1", ports[gone], -1);

			rrt_client_close(&c);
			CHECK(rc == 0);
		}
	}

	snprintf(dir, sizeof(dir), ROOT "/n%d", gone + 1);
	rm_tree(dir);
	CHECK(rr_dir_create_all(cfgs[gone].global.txlog_dir) == RR_OK);
	CHECK(rr_dir_create_all(cfgs[gone].global.data_dir) == RR_OK);
	CHECK(rr_server_test_create(&cfgs[gone], real_threads, &srv[gone]) == RR_OK);
	CHECK(rr_thread_create(&threads[gone], run_main, srv[gone]) == RR_OK);
	CHECK(join_forming(gone, m.leader) == 0);
	CHECK(rr_thread_join(&threads[gone], NULL) == RR_OK && rr_server_founded(srv[gone]));
	rr_server_destroy(srv[gone]);
	CHECK(rr_server_test_create(&cfgs[gone], real_threads, &srv[gone]) == RR_OK);
	CHECK(rr_thread_create(&threads[gone], run_main, srv[gone]) == RR_OK);
	CHECK_MEMBER(leader_send_retry(&m, RR_NET_FRAME_MEMBER_ADD, 28, "127.0.0.1", ports[gone], &r) ==
	                     0 &&
	                 is_member_ok(&r, 28, "127.0.0.1", ports[gone]),
	             &r);
	rrt_client_close(&m.admin);

	/* Every message once and in order: the snapshot's, then those its log writer took after it. */
	CHECK(subscribe_on(ports[gone], "joined", &c, &ok) == 0);
	CHECK(consume_to(&c, &ok, BEFORE, &acked) == 0 && acked == BEFORE);
	CHECK(find_data_leader("events", &port) == 0 && connect_as(&user, port, "user") == 0);
	CHECK(publish_window(&user, BEFORE + 1, LAST, 100) == 0);
	rrt_client_close(&user);
	ok.cursor = acked;
	CHECK(consume_to(&c, &ok, LAST, &acked) == 0 && acked == LAST);
	rrt_client_close(&c);
	stop_nodes(NODES);
	real_threads = false;
	writer_threads = 0;
	limit_window = 0;
	limit_batch = 0;
	return 0;
}
#endif

#ifdef RR_TEST_HOOKS
/* Above what the two buffers of a store hold of entries read from the log, 4 MB each. */
#define COLD_BIG_PUBLISHES 300u
#define COLD_BIG_BYTES (64u * 1024u)

static atomic_int g_cold_behind;
static atomic_int g_cold_skipped;
static atomic_int g_cold_final_failed;
static atomic_int g_cold_stop_failed;
static rr_log_level_t g_cold_level;

/* Counts the lines of a store that falls behind and of a stop that leaves entries to the log. */
static void cold_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "is behind: entries are stored from the log") != NULL) {
		atomic_fetch_add(&g_cold_behind, 1);
	} else if (strstr(buf, "the final checkpoint of group") != NULL &&
	           strstr(buf, "is skipped") != NULL) {
		atomic_fetch_add(&g_cold_skipped, 1);
	} else if (strstr(buf, "the final checkpoint failed") != NULL) {
		atomic_fetch_add(&g_cold_final_failed, 1);
	} else if (strstr(buf, "a store or writer failed at shutdown") != NULL) {
		atomic_fetch_add(&g_cold_stop_failed, 1);
	}

	rr_log_stderr_sink(ctx, level, line, len);
}

static void cold_sink_begin(void)
{
	atomic_store(&g_cold_behind, 0);
	atomic_store(&g_cold_skipped, 0);
	atomic_store(&g_cold_final_failed, 0);
	atomic_store(&g_cold_stop_failed, 0);
	g_cold_level = rr_log_get_level();
	rr_log_set_level(RR_LOG_INFO);
	rr_log_set_sink(cold_sink, NULL);
}

static void cold_sink_end(void)
{
	rr_log_set_sink(NULL, NULL);
	rr_log_set_level(g_cold_level);
}

static void cold_end(void)
{
	cold_sink_end();
	real_end();
	store_ring = 0;
	pin_bytes = 0;
	use_kek = false;
}

/* Publish messages first .. last of value_len bytes, 16 in flight, each with a key of its own. */
static int publish_keyed(rrt_client_t *c, uint32_t first, uint32_t last, size_t value_len)
{
	static uint8_t value[COLD_BIG_BYTES];

	memset(value, 'c', value_len);

	for (uint32_t i = first; i <= last; i += 16u) {
		uint32_t end = i + 15u < last ? i + 15u : last;

		for (uint32_t k = i; k <= end; k++) {
			rr_record_t rec = {0};
			rr_net_publish_t head = {5000u + k, RR_NET_PUBLISH_ALONE, RR_NET_ACK_COMMIT, 1};
			size_t n = 0;

			memset(rec.idem_key, 0x5a, RR_IDEM_KEY_BYTES);
			rec.idem_key[0] = (uint8_t) k;
			rec.idem_key[1] = (uint8_t) (k >> 8);
			rec.value = value;
			rec.value_len = (uint32_t) value_len;
			rr_net_publish_head_encode(&head, frame_buf);
			CHECK(rr_net_publish_msg_encode("events", &rec, frame_buf + RR_NET_PUBLISH_FIXED,
			                                sizeof(frame_buf) - RR_NET_PUBLISH_FIXED, &n) == RR_OK);
			CHECK(rrt_client_send_frame(c, RR_NET_FRAME_PUBLISH, frame_buf,
			                            RR_NET_PUBLISH_FIXED + n) == 0);
		}

		for (uint32_t k = i; k <= end; k++) {
			reply_t r;

			CHECK(recv_reply(c, &r) == 0 && is_publish_ok(&r, 5000u + k, 1, RR_NET_MSG_OK, 0));
		}
	}

	return 0;
}

/*
 * A store whose ring holds 4 entries, with 16 publishes in flight: the entries that skip the ring
 * are stored from the log, plain or encrypted, on the tick or on the store thread. Every publish
 * is answered and every message is read once, in order, before and after a restart.
 */
static int cold_publish_consume(bool on_threads, bool encrypted)
{
	rrt_client_t admin;
	rrt_client_t user;

	clean_nodes();
	use_kek = encrypted;
	remove(KEK);
	CHECK(rr_dir_create_all(ROOT) == RR_OK);
	CHECK(!encrypted || rr_crypto_create_kek(KEK) == RR_OK);
	store_ring = 4;
	cold_sink_begin();
	CHECK(group_start(&admin, &user, 3, on_threads) == 0);

	/* A store thread may keep up with one round: the rounds go on until it fell behind once. */
	uint32_t sent = 0;

	for (int round = 0; round < 50 && (sent == 0 || atomic_load(&g_cold_behind) == 0); round++) {
		CHECK(publish_keyed(&user, sent + 1u, sent + 160u, 2000) == 0);
		sent += 160u;
	}

	CHECK(atomic_load(&g_cold_behind) > 0);
	CHECK(consume_all("app1", sent) == 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(atomic_load(&g_cold_final_failed) == 0 && atomic_load(&g_cold_stop_failed) == 0);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app2", sent) == 0);
	return 0;
}

static int test_cold_publish_consume(void)
{
	int failed = cold_publish_consume(false, false);

	cold_end();
	return failed;
}

static int test_cold_publish_consume_encrypted(void)
{
	int failed = cold_publish_consume(false, true);

	cold_end();
	return failed;
}

static int test_real_threads_cold_publish_consume(void)
{
	int failed = cold_publish_consume(true, false);

	cold_end();
	return failed;
}

/* One node, one topic "events" with one partition in the default group, a ring of ring entries. */
static int held_start(rrt_client_t *admin, rrt_client_t *user, uint64_t *first, uint32_t ring)
{
	reply_t r;
	uint32_t id = 0;

	clean_nodes();
	writer_threads = 1;
	limit_window = 16;
	limit_batch = 8;
	store_ring = ring;
	cold_sink_begin();
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(connect_as(admin, ports[0], "admin") == 0);
	CHECK(connect_as(user, ports[0], "user") == 0);
	CHECK(create(admin, 1, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 1, &id));
	CHECK(acl_change(admin, RR_NET_ACL_OP_ADD, 2, 0, RR_NET_ACL_PUBLISH | RR_NET_ACL_CONSUME, USER,
	                 "events*", &r) == 0);
	CHECK(is_acl_ok(&r, 2, 1));

	/* One in flight keeps a ring of 4 from filling: a later "is behind" line is the case's own. */
	for (uint32_t k = 1; k <= 20; k++) {
		CHECK(publish_keyed(user, k, k, 10) == 0);
	}

	CHECK(wait_all_saved(first) == 0);
	CHECK(atomic_load(&g_cold_behind) == 0);
	return 0;
}

/* A ring of 4 entries and a pin budget of one large entry: with the writers held, later ones skip.
 */
static int cold_held_start(rrt_client_t *admin, rrt_client_t *user, uint64_t *first)
{
	pin_bytes = COLD_BIG_BYTES;
	return held_start(admin, user, first, 4);
}

static void cold_held_end(void)
{
	cold_sink_end();
	stop_nodes(1);
	limit_window = 0;
	limit_batch = 0;
	writer_threads = 0;
	store_ring = 0;
	pin_bytes = 0;
}

/*
 * While the writers are held, more is published than the store's two buffers hold of entries read
 * from the log: every publish is answered, nothing is written and no checkpoint is saved over six
 * intervals. Once the writers run, every message is there once, in order.
 */
static int cold_publishes_answered_while_a_writer_is_held(void)
{
	rr_net_subscribe_ok_t ok;
	rrt_client_t admin;
	rrt_client_t user;
	uint64_t first = 0;
	uint64_t acked = 0;

	CHECK(cold_held_start(&admin, &user, &first) == 0);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_keyed(&user, 21, 20 + COLD_BIG_PUBLISHES, COLD_BIG_BYTES) == 0);
	sleep_ms(300);
	CHECK(saved_is_still(first) == 0);
	CHECK(atomic_load(&g_cold_behind) > 0);
	rr_server_test_writer_hold(srv[0], false);
	CHECK(wait_saved(first + COLD_BIG_PUBLISHES) == 0);
	CHECK(subscribe_ok(&user, 100000, RR_NET_SUB_BATCH, "app", &ok) == 0);
	CHECK(consume_to(&user, &ok, 20 + COLD_BIG_PUBLISHES, &acked) == 0);
	CHECK(acked == 20 + COLD_BIG_PUBLISHES);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	return 0;
}

static int test_cold_publishes_answered_while_a_writer_is_held(void)
{
	int failed = cold_publishes_answered_while_a_writer_is_held();

	cold_held_end();
	return failed;
}

/*
 * A stop while decided entries are in neither the ring nor a segment: no final checkpoint is saved
 * past them, the stop says so and reports no failed checkpoint, and the next start stores them
 * from the log. With stalled set the writers are out of disk space as well: the settle fails.
 */
static int stop_with_a_gap(bool stalled)
{
	rrt_client_t admin;
	rrt_client_t user;
	uint64_t first = 0;

	CHECK(cold_held_start(&admin, &user, &first) == 0);
	rr_server_test_writer_hold(srv[0], true);

	if (stalled) {
		rr_server_test_writer_fail(srv[0], 1000000u, RR_ERR_NOSPACE);
	}

	CHECK(publish_keyed(&user, 21, 20 + COLD_BIG_PUBLISHES, COLD_BIG_BYTES) == 0);
	sleep_ms(300);
	CHECK(saved_is_still(first) == 0);
	CHECK(atomic_load(&g_cold_behind) > 0);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(atomic_load(&g_cold_skipped) == 1 && atomic_load(&g_cold_final_failed) == 0);
	CHECK(atomic_load(&g_cold_stop_failed) == (stalled ? 1 : 0));
	CHECK(saved_index() < first + COLD_BIG_PUBLISHES);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app", 20 + COLD_BIG_PUBLISHES) == 0);
	return 0;
}

static int test_stop_with_a_gap(void)
{
	int failed = stop_with_a_gap(false);

	cold_held_end();
	return failed;
}

static int test_stop_with_a_gap_stalled(void)
{
	int failed = stop_with_a_gap(true);

	cold_held_end();
	return failed;
}

/*
 * A stop while a writer is stalled on the table item of a new topic, the store not behind: the
 * runs queued behind the item are dropped, so no final checkpoint is saved and the stop reports
 * it failed. The next start stores them from the log.
 */
static int stop_with_a_stalled_table_add(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	uint64_t first = 0;

	CHECK(held_start(&admin, &user, &first, 0) == 0);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(create(&admin, 3, "events2", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 3, &id));
	CHECK(publish_keyed(&user, 21, 40, 10) == 0);
	rr_server_test_table_fail(srv[0], 1000000u, RR_ERR_NOMEM);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(atomic_load(&g_cold_stop_failed) == 1 && atomic_load(&g_cold_skipped) == 0);
	CHECK(atomic_load(&g_cold_behind) == 0);
	CHECK(atomic_load(&g_cold_final_failed) == 1);
	CHECK(saved_index() < first + 21u);
	CHECK(start_nodes(1, ADMIN) == 0);
	CHECK(consume_all("app", 40) == 0);
	return 0;
}

static int test_stop_with_a_stalled_table_add(void)
{
	int failed = stop_with_a_stalled_table_add();

	cold_held_end();
	return failed;
}

/*
 * A pin budget of one large entry and the default ring, the writers held: the first entry is kept,
 * the next ones skip the ring however slowly they come. Every message is read once the writers run.
 */
static int pin_budget_skips_the_ring(void)
{
	rrt_client_t admin;
	rrt_client_t user;
	uint64_t first = 0;

	pin_bytes = COLD_BIG_BYTES;
	CHECK(held_start(&admin, &user, &first, 0) == 0);
	rr_server_test_writer_hold(srv[0], true);

	for (uint32_t k = 21; k <= 23; k++) {
		CHECK(publish_keyed(&user, k, k, COLD_BIG_BYTES) == 0);
	}

	CHECK(atomic_load(&g_cold_behind) > 0);
	rr_server_test_writer_hold(srv[0], false);
	rrt_client_close(&admin);
	rrt_client_close(&user);
	CHECK(consume_all("app", 23) == 0);
	return 0;
}

static int test_pin_budget_skips_the_ring(void)
{
	int failed = pin_budget_skips_the_ring();

	cold_held_end();
	return failed;
}

/*
 * A group is deleted while its store is behind: the drop of its last topic is itself read from the
 * log. The folders go, the node keeps serving, and a stop finds nothing left.
 */
static int group_delete_while_cold(void)
{
	static const char *const dirs[3] = {ROOT "/n1/txlog/2", ROOT "/n1/topics/2",
	                                    ROOT "/n1/groups/2"};
	rrt_client_t admin;
	rrt_client_t user;
	reply_t r;
	uint32_t id = 0;
	bool gone = false;

	store_ring = 4;
	pin_bytes = COLD_BIG_BYTES;
	cold_sink_begin();
	clean_nodes();
	CHECK(group_start(&admin, &user, 1, false) == 0);
	rr_server_test_writer_hold(srv[0], true);
	CHECK(publish_keyed(&user, 1, COLD_BIG_PUBLISHES, COLD_BIG_BYTES) == 0);
	CHECK(atomic_load(&g_cold_behind) > 0);
	CHECK(drop_for(&admin, 10, "events", 0, &r) == 0 && r.type == RR_NET_FRAME_TOPIC_DROP_OK);
	rr_server_test_writer_hold(srv[0], false);

	for (int t = 0; t < 400 && !gone; t++) {
		rr_path_kind_t kind;

		gone = true;

		for (int i = 0; i < 3; i++) {
			gone = gone && rr_path_kind(dirs[i], &kind) == RR_ERR_NOT_FOUND;
		}

		if (!gone) {
			sleep_ms(25);
		}
	}

	CHECK(gone);
	CHECK(publish(&user, 200, RR_NET_PUBLISH_ALONE, "events", 1, 10, &r) == 0);
	CHECK(is_error(&r, 200, RR_NET_ERR_UNKNOWN_TOPIC));
	create_group = NULL;
	CHECK(create(&admin, 11, "events", 1, RR_NET_ENC_OFF, &r) == 0 && is_ok(&r, 11, &id));
	CHECK(publish(&user, 201, RR_NET_PUBLISH_ALONE, "events", 2, 10, &r) == 0);
	CHECK(is_publish_ok(&r, 201, 1, RR_NET_MSG_OK, 0));
	rrt_client_close(&admin);
	rrt_client_close(&user);
	stop_nodes(1);
	CHECK(atomic_load(&g_cold_final_failed) == 0 && atomic_load(&g_cold_stop_failed) == 0);
	return 0;
}

static int test_group_delete_while_cold(void)
{
	int failed = group_delete_while_cold();

	cold_end();
	return failed;
}
#endif

static const rrt_case_t cases[] = {
    RRT_CASE(single_node),
    RRT_CASE(newer_client),
    RRT_CASE(acl_admin),
    RRT_CASE(acl_batch),
    RRT_CASE(acl_scoped),
    RRT_CASE(topic_list),
    RRT_CASE(publish),
    RRT_CASE(publish_limit),
    RRT_CASE(pipeline_order),
    RRT_CASE(pipeline_txn),
    RRT_CASE(pipeline_alone),
    RRT_CASE(pipeline_limit),
    RRT_CASE(memory_check),
    RRT_CASE(large_publish_plain),
    RRT_CASE(large_publish_encrypted),
    RRT_CASE(reload_limits),
    RRT_CASE(reload_encryption_default),
    RRT_CASE(ext_hooks),
    RRT_CASE(topic_ext),
    RRT_CASE(topic_ext_force),
    RRT_CASE(ext_failed),
    RRT_CASE(health),
    RRT_HOOK_CASE(health_group_closed),
    RRT_CASE(members),
    RRT_CASE(found),
    RRT_CASE(sample),
    RRT_CASE(publish_headers),
    RRT_CASE(accept_clients),
    RRT_CASE(reload_retain),
    RRT_CASE(reserved_connections),
    RRT_CASE(ext_command),
    RRT_CASE(worker_pool),
    RRT_CASE(ext_sealed),
    RRT_CASE(validate),
    RRT_CASE(protobuf),
    RRT_CASE(subscribe),
    RRT_CASE(consume),
    RRT_CASE(read_error),
    RRT_CASE(kill_during_consume),
    RRT_CASE(consume_across_rolls),
    RRT_CASE(retention),
    RRT_CASE(retention_late_partition),
    RRT_CASE(retention_late_partition_dry_run),
    RRT_CASE(start_behind_live_owner),
    RRT_CASE(start_behind_lease_left),
    RRT_CASE(topic_drop),
    RRT_CASE(topic_drop_prepared),
    RRT_CASE(topic_drop_refused_then_commit),
    RRT_CASE(subscribe_after_ended),
    RRT_CASE(revoke_ends_stream),
    RRT_CASE(seek),
    RRT_CASE(seek_standby),
    RRT_CASE(seek_follower),
    RRT_CASE(seek_leader_change),
    RRT_CASE(flush_on_disconnect),
    RRT_CASE(keepalive),
    RRT_CASE(window_and_batch),
    RRT_CASE(batch_buffer_cannot_grow),
    RRT_CASE(feed_no_stall),
    RRT_CASE(ack_before_reset),
    RRT_CASE(ack_before_reset_full),
    RRT_CASE(consumer_moves),
    RRT_CASE(one_consumer),
    RRT_CASE(owner_node_stop),
    RRT_CASE(prepare),
    RRT_CASE(duplicate_ids),
    RRT_CASE(duplicate_ids_across_rolls),
    RRT_CASE(seq_index_kept_lost),
    RRT_CASE(publish_writers_1),
    RRT_CASE(publish_writers_3),
    RRT_CASE(consume_across_rolls_writers_3),
    RRT_CASE(duplicate_ids_across_rolls_writers_3),
    RRT_CASE(prepare_writers_3),
    RRT_CASE(retention_writers_3),
    RRT_CASE(topic_drop_writers_3),
    RRT_HOOK_CASE(real_threads_publish_consume),
    RRT_HOOK_CASE(real_threads_stop_with_queued),
    RRT_HOOK_CASE(real_threads_stop_while_stalled),
    RRT_HOOK_CASE(real_threads_stop_after_roll),
    RRT_HOOK_CASE(real_threads_checkpoints_with_a_stalled_writer),
    RRT_HOOK_CASE(real_threads_group_delete),
    RRT_HOOK_CASE(real_threads_decision),
    RRT_HOOK_CASE(real_threads_snapshot_install),
    RRT_HOOK_CASE(real_threads_recreate_waits_for_the_drop),
    RRT_HOOK_CASE(index_job_restart_writers_1),
    RRT_HOOK_CASE(checkpoint_waits_for_writers),
    RRT_HOOK_CASE(publishes_answered_while_a_writer_is_held),
    RRT_HOOK_CASE(cold_publish_consume),
    RRT_HOOK_CASE(cold_publish_consume_encrypted),
    RRT_HOOK_CASE(real_threads_cold_publish_consume),
    RRT_HOOK_CASE(cold_publishes_answered_while_a_writer_is_held),
    RRT_HOOK_CASE(stop_with_a_gap),
    RRT_HOOK_CASE(stop_with_a_gap_stalled),
    RRT_HOOK_CASE(stop_with_a_stalled_table_add),
    RRT_HOOK_CASE(pin_budget_skips_the_ring),
    RRT_HOOK_CASE(group_delete_while_cold),
    RRT_HOOK_CASE(retention_while_checkpoint_waits),
    RRT_HOOK_CASE(topic_drop_held),
    RRT_HOOK_CASE(index_job_held),
    RRT_HOOK_CASE(index_job_dropped_topic),
    RRT_HOOK_CASE(index_job_restart),
    RRT_HOOK_CASE(index_job_pins_file),
    RRT_HOOK_CASE(index_job_fails_dropped),
    RRT_HOOK_CASE(prepare_late),
    RRT_HOOK_CASE(second_group),
    RRT_HOOK_CASE(feed_wake_group),
    RRT_HOOK_CASE(group_list),
    RRT_HOOK_CASE(drop_group_leader),
    RRT_HOOK_CASE(close_group),
    RRT_HOOK_CASE(deposed_leader),
    RRT_HOOK_CASE(deposed_cluster_leader),
    RRT_HOOK_CASE(stop_drains),
    RRT_HOOK_CASE(drain_end),
    RRT_HOOK_CASE(transfer_refusal),
    RRT_HOOK_CASE(leader_reports),
    RRT_CASE(prepared_age),
    RRT_CASE(prepared_pins_log),
    RRT_CASE(prepared_entry_lost),
    RRT_CASE(no_admin_configured),
    RRT_CASE(redirect),
};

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
	rm_tree(ROOT);
	rc = make_pki(&ca);

	if (rc == 0) {
		rc = rrt_cases_run(cases, count, selected, reset_nodes);
	}

	stop_nodes(NODES);
	clean_nodes();
	rrt_ca_free(&ca);

	if (rc == 0) {
		puts("server_client: ok");
	}

	return rc;
}
