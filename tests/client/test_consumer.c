/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "fakeserver.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/client/rr_client_test.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/thread.h"
#include "testcase.h"
#include "testcluster.h"
#include "testpki.h"
#include "testport.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/consumer"
#define FAKE_ROOT "testdata/consumer_fake"
#define BIG_BYTES 200000u
#define WORKERS 3
#define WORKER_MESSAGES 10u

typedef struct opt {
	char cert[160];
	char key[160];
	char ca[160];
	rrc_options_t *o; /* NULL when one did not set */
} opt_t;

static void opts_make(opt_t *p, uint16_t port, uint32_t timeout_ms)
{
	rrc_options_free(p->o);
	p->o = NULL;

	if (rrc_options_new(&p->o) != RRC_OK ||
	    rrc_options_set_node(p->o, "127.0.0.1", port) != RRC_OK ||
	    rrc_options_set_tls(p->o, p->cert, p->key, p->ca) != RRC_OK ||
	    rrc_options_set_timeout_ms(p->o, timeout_ms) != RRC_OK) {
		rrc_options_free(p->o);
		p->o = NULL;
	}
}

static void opts_free(opt_t *p)
{
	rrc_options_free(p->o);
	p->o = NULL;
}

static void cluster_opts(opt_t *p, uint16_t port, const char *who)
{
	tc_cert_path(who, p->cert, sizeof(p->cert));
	tc_key_path(who, p->key, sizeof(p->key));
	tc_ca_path(p->ca, sizeof(p->ca));
	opts_make(p, port, 5000);
}

static void fake_opts(opt_t *p, uint16_t port, uint32_t timeout_ms)
{
	snprintf(p->cert, sizeof(p->cert), FAKE_ROOT "/user.crt");
	snprintf(p->key, sizeof(p->key), FAKE_ROOT "/user.key");
	snprintf(p->ca, sizeof(p->ca), FAKE_ROOT "/ca.crt");
	opts_make(p, port, timeout_ms);
}

static uint64_t now_ms(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us / 1000u : 0;
}

static int transient(rrc_status_t rc, int code)
{
	return rc == RRC_ERR_REDIRECTS ||
	       (rc == RRC_ERR_SERVER && (code == RRC_SRV_BUSY || code == RRC_SRV_NO_LEADER));
}

/* Consumer options of these values; NULL when a setter refuses one. */
static rrc_consumer_options_t *copts_make(uint32_t messages, uint32_t start, uint32_t keepalive_ms,
                                          const rrc_node_addrs_t *nodes)
{
	rrc_consumer_options_t *copts = NULL;

	if (rrc_consumer_options_new(&copts) != RRC_OK ||
	    rrc_consumer_options_set_batch_max_messages(copts, messages) != RRC_OK ||
	    rrc_consumer_options_set_start(copts, start) != RRC_OK ||
	    rrc_consumer_options_set_keepalive_ms(copts, keepalive_ms) != RRC_OK ||
	    rrc_consumer_options_set_nodes(copts, nodes) != RRC_OK) {
		rrc_consumer_options_free(copts);
		return NULL;
	}

	return copts;
}

/* The groups need a moment to elect: the test retries what was not taken. */
static rrc_status_t open_settled(const rrc_options_t *o, const char *topic, const char *name,
                                 const rrc_consumer_options_t *copts, rrc_consumer_t **out,
                                 int *code)
{
	rrc_status_t rc = RRC_ERR_IO;

	for (int attempt = 0; attempt < 300; attempt++) {
		rc = rrc_consumer_open(o, topic, name, copts, out, code);

		if (!transient(rc, *code)) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	return rc;
}

/* A node that has not applied the create yet answers a subscribe with UNKNOWN_TOPIC. */
static int wait_known(const char *name)
{
	for (int attempt = 0; attempt < 400; attempt++) {
		int known = 0;

		for (int i = 0; i < TC_NODES; i++) {
			uint32_t id = 0;

			known += tc_topic_find(i, name, &id) == RR_OK ? 1 : 0;
		}

		if (known == TC_NODES) {
			return 0;
		}

		rr_clock_sleep_ms(25);
	}

	return 1;
}

static int create_topic(rrc_conn_t *admin, const char *name)
{
	tc_topic_t t = {.encryption = RRC_ENC_OFF};

	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = tc_topic_create(admin, name, &t, NULL);

		if (rc == RRC_OK) {
			return wait_known(name);
		}

		if (!transient(rc, rrc_last_server_error(admin))) {
			fprintf(stderr, "create failed: %s (%d)\n", rrc_strerror(rc),
			        rrc_last_server_error(admin));
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static void message_id(uint32_t n, uint8_t tag, uint8_t *id)
{
	memset(id, 0, RRC_ID_BYTES);
	rr_put_le32(id, n);
	id[4] = tag;
}

/* Publish message n of a topic: key "k<n>", value "value-<n>". */
static int publish_n(rrc_conn_t *c, const char *topic, uint32_t n, uint8_t tag)
{
	uint8_t id[RRC_ID_BYTES];
	char key[16];
	char value[32];

	message_id(n, tag, id);
	snprintf(key, sizeof(key), "k%u", (unsigned) n);
	snprintf(value, sizeof(value), "value-%u", (unsigned) n);

	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc =
		    rrc_publish(c, topic, id, key, strlen(key), value, strlen(value), NULL, 0, NULL);

		if (rc == RRC_OK) {
			return 0;
		}

		if (!transient(rc, rrc_last_server_error(c))) {
			fprintf(stderr, "publish failed: %s (%d)\n", rrc_strerror(rc),
			        rrc_last_server_error(c));
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int is_message_n(const rrc_message_t *m, uint32_t n, uint8_t tag)
{
	uint8_t id[RRC_ID_BYTES];
	char key[16];
	char value[32];

	message_id(n, tag, id);
	snprintf(key, sizeof(key), "k%u", (unsigned) n);
	snprintf(value, sizeof(value), "value-%u", (unsigned) n);
	return m->sequence == n && m->commit_time_us != 0 &&
	       memcmp(m->message_id, id, sizeof(id)) == 0 && m->key_len == strlen(key) &&
	       m->key != NULL && memcmp(m->key, key, m->key_len) == 0 &&
	       m->value_len == strlen(value) && m->value != NULL &&
	       memcmp(m->value, value, m->value_len) == 0 && m->header_count == 0;
}

/*
 * Read messages first to last of publish_n, in order, in any number of batches. keep, when not
 * NULL, gets the last sequence.
 */
static int read_keep(rrc_consumer_t *c, uint32_t first, uint32_t last, uint8_t tag, uint64_t *keep)
{
	uint32_t want = first;
	uint64_t end = now_ms() + 20000u;

	while (want <= last) {
		const rrc_batch_t *b = NULL;

		CHECK(now_ms() < end);
		CHECK(rrc_consumer_next(c, 1000, &b) == RRC_OK && b != NULL);

		if (b->count == 0) {
			continue;
		}

		CHECK(b->first_sequence == want && b->last_sequence == want + b->count - 1u);

		for (size_t i = 0; i < b->count; i++) {
			CHECK(want <= last && is_message_n(rrc_batch_message(b, i), want, tag));
			want++;
		}

		if (keep != NULL) {
			*keep = b->last_sequence;
		}
	}

	return 0;
}

static int read_range(rrc_consumer_t *c, uint32_t first, uint32_t last, uint8_t tag)
{
	return read_keep(c, first, last, tag, NULL);
}

static int grant_user(rrc_conn_t *admin)
{
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	tc_acl_row_t row = {.op = RRC_ACL_ADD};

	CHECK(rrc_acl_list(admin, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "ct_*");
	row.rule.actions = RRC_ACL_PUBLISH | RRC_ACL_CONSUME;
	CHECK(tc_acl_change(admin, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "ct_x", RRC_ACL_PUBLISH) == 0);
	CHECK(tc_wait_allowed(TC_USER, "ct_x", RRC_ACL_CONSUME) == 0);
	return 0;
}

static int cluster_up;

/* Each cluster case starts its own servers, so that it leaves the process as it found it. */
static int start_cluster(void)
{
	opt_t a = {0};
	rrc_conn_t *admin = NULL;
	int rc;

	CHECK(tc_setup(ROOT) == 0);
	cluster_up = 1;
	CHECK(tc_start() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	rc = create_topic(admin, "ct_first");

	if (rc == 0) {
		rc = grant_user(admin);
	}

	rrc_close(admin);
	opts_free(&a);
	return rc;
}

#ifdef RR_TEST_HOOKS
/* What librr_client held when the cases started: it has its own copy of the memory counters. */
static uint64_t library_bytes;
#endif

static int stop_cluster(void)
{
	if (cluster_up) {
		tc_stop();
		cluster_up = 0;
	}

	tc_set_window(0);
	tc_set_client_keepalive(0);

#ifdef RR_TEST_HOOKS
	uint64_t held = rrc_test_memory_in_use();

	if (held != library_bytes) {
		fprintf(stderr, "FAIL: librr_client holds %llu bytes, %llu before the cases\n",
		        (unsigned long long) held, (unsigned long long) library_bytes);
		library_bytes = held;
		return 1;
	}
#endif

	return 0;
}

static int test_args(void)
{
	opt_t a = {0};
	opt_t u = {0};
	opt_t nowhere = {0};
	rrc_conn_t *admin = NULL;
	rrc_consumer_t *c = NULL;
	rrc_consumer_options_t *copts = copts_make(RRC_BATCH_MESSAGES_MAX, RRC_START_RESUME, 0, NULL);
	const rrc_batch_t *b = NULL;
	char long_name[RRC_SUB_NAME_MAX + 2];
	char long_topic[258];
	int code = -1;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[0], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_args") == 0);
	memset(long_name, 'n', sizeof(long_name) - 1);
	long_name[sizeof(long_name) - 1] = '\0';
	memset(long_topic, 't', sizeof(long_topic) - 1);
	long_topic[sizeof(long_topic) - 1] = '\0';

	CHECK(rrc_consumer_open(NULL, "ct_args", "app", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(code == RRC_SRV_NONE && c == NULL);
	CHECK(rrc_consumer_open(u.o, "ct_args", "app", NULL, NULL, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, NULL, "app", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, "", "app", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, long_topic, "app", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, "ct_args", NULL, NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, "ct_args", "", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(u.o, "ct_args", long_name, NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(c == NULL && copts != NULL);

	/* A bad argument is refused before anything connects: no server listens on this port. */
	cluster_opts(&nowhere, rrt_port_reserve(), "user");
	CHECK(rrc_consumer_open(nowhere.o, "ct_args", "app", NULL, &c, &code) == RRC_ERR_IO);
	CHECK(rrc_consumer_open(nowhere.o, "", "app", NULL, &c, &code) == RRC_ERR_ARG);
	CHECK(rrc_consumer_open(nowhere.o, "ct_args", "", NULL, &c, &code) == RRC_ERR_ARG);

	/* The longest name and the largest batch are accepted. The code pointer may be NULL. */
	long_name[RRC_SUB_NAME_MAX] = '\0';
	CHECK(open_settled(u.o, "ct_args", long_name, copts, &c, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	CHECK(c != NULL && code == RRC_SRV_NONE);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_NONE);
	b = (const rrc_batch_t *) &code;
	CHECK(rrc_consumer_next(NULL, 0, &b) == RRC_ERR_ARG && b == NULL);
	CHECK(rrc_consumer_next(c, 0, NULL) == RRC_ERR_ARG);
	rrc_consumer_close(c);
	rrc_consumer_close(NULL);
	CHECK(strcmp(rrc_strerror(RRC_ERR_ENDED), "unknown status") != 0);

	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	opts_free(&nowhere);
	return 0;
}

static int test_refused(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_consumer_t *c = NULL;
	int code = -1;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "xt_closed") == 0);

	CHECK(open_settled(u.o, "xt_closed", "app", NULL, &c, &code) == RRC_ERR_SERVER);
	CHECK(code == RRC_SRV_DENIED && c == NULL);
	CHECK(open_settled(u.o, "ct_missing", "app", NULL, &c, &code) == RRC_ERR_SERVER);
	CHECK(code == RRC_SRV_UNKNOWN_TOPIC && c == NULL);

	/* No code pointer: the refusal is still told apart from a failure of the connection. */
	CHECK(rrc_consumer_open(u.o, "xt_closed", "app", NULL, &c, NULL) == RRC_ERR_SERVER);

	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* Open on the leader of the data group until the server sends the consumer to another node. */
static int open_redirected(const char *topic, const char *name, rrc_consumer_t **out)
{
	for (int attempt = 0; attempt < 200; attempt++) {
		opt_t u = {0};
		int leader = tc_leader();
		int code = 0;

		if (leader >= 0) {
			cluster_opts(&u, tc_ports[leader], "user");
			CHECK(open_settled(u.o, topic, name, NULL, out, &code) == RRC_OK);

			if (tc_leader() == leader && rrc_consumer_peer_port(*out) != tc_ports[leader]) {
				CHECK(strcmp(rrc_consumer_peer_host(*out), "127.0.0.1") == 0);
				opts_free(&u);
				return 0;
			}

			rrc_consumer_close(*out);
			*out = NULL;
		}

		opts_free(&u);
		rr_clock_sleep_ms(100);
	}

	return 1;
}

static int test_deliver(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	uint64_t t0;
	int code = 0;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[2], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_orders") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 5; n++) {
		CHECK(publish_n(pub, "ct_orders", n, 0xC1) == 0);
	}

	/* The leader sends a consumer to another member, and the library follows. */
	CHECK(open_redirected("ct_orders", "app", &c) == 0);
	CHECK(read_range(c, 1, 5, 0xC1) == 0);

	/* Nothing new: no batch, after the wait and not before. */
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 300, &b) == RRC_OK);
	CHECK(b->count == 0 && b->first_sequence == 0 && b->last_sequence == 0);
	CHECK(now_ms() - t0 >= 250);
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
	CHECK(now_ms() - t0 < 250);

	CHECK(publish_n(pub, "ct_orders", 6, 0xC1) == 0);
	CHECK(read_range(c, 6, 6, 0xC1) == 0);
	rrc_consumer_close(c);

	/* Nothing was acknowledged: the name starts at the same message again. */
	CHECK(open_settled(u.o, "ct_orders", "app", NULL, &c, &code) == RRC_OK);
	CHECK(read_range(c, 1, 6, 0xC1) == 0);
	rrc_consumer_close(c);

	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* A message above the first size of the receive buffer and above the batch limit comes alone. */
static int test_big_message(void)
{
	static uint8_t big[BIG_BYTES];
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	rrc_consumer_options_t *copts = copts_make(2, RRC_START_RESUME, 0, NULL);
	uint8_t id[RRC_ID_BYTES];
	uint64_t want = 1;
	uint64_t end;
	int code = 0;

	CHECK(start_cluster() == 0);

	for (size_t i = 0; i < sizeof(big); i++) {
		big[i] = (uint8_t) (i % 251u);
	}

	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_big") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);
	CHECK(publish_n(pub, "ct_big", 1, 0xB1) == 0);
	message_id(2, 0xB1, id);
	CHECK(rrc_publish(pub, "ct_big", id, NULL, 0, big, sizeof(big), NULL, 0, NULL) == RRC_OK);
	CHECK(publish_n(pub, "ct_big", 3, 0xB1) == 0);

	CHECK(rrc_consumer_options_set_batch_max_bytes(copts, 4096) == RRC_OK);
	CHECK(open_settled(u.o, "ct_big", "app", copts, &c, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	end = now_ms() + 20000u;

	while (want <= 3) {
		const rrc_batch_t *b = NULL;

		CHECK(now_ms() < end);
		CHECK(rrc_consumer_next(c, 1000, &b) == RRC_OK);
		CHECK(b->count <= 2);

		for (size_t i = 0; i < b->count; i++) {
			const rrc_message_t *m = rrc_batch_message(b, i);

			CHECK(m->sequence == want);

			if (want == 2) {
				CHECK(b->count == 1 && m->key == NULL && m->key_len == 0);
				CHECK(m->value_len == sizeof(big) && memcmp(m->value, big, sizeof(big)) == 0);
			} else {
				CHECK(is_message_n(m, (uint32_t) want, 0xB1));
			}

			want++;
		}
	}

	rrc_consumer_close(c);
	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

static int test_topic_drop(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	rrc_status_t rc = RRC_OK;
	uint64_t end;
	int code = 0;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_gone") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);
	CHECK(publish_n(pub, "ct_gone", 1, 0xD1) == 0);
	CHECK(open_settled(u.o, "ct_gone", "app", NULL, &c, &code) == RRC_OK);
	CHECK(read_range(c, 1, 1, 0xD1) == 0);

	CHECK(rrc_topic_drop(admin, "ct_gone", 0, 0, NULL) == RRC_OK);
	end = now_ms() + 20000u;

	while (rc == RRC_OK) {
		CHECK(now_ms() < end);
		rc = rrc_consumer_next(c, 500, &b);
		CHECK(rc != RRC_OK || b->count == 0);
	}

	CHECK(rc == RRC_ERR_ENDED && rrc_consumer_server_error(c) == RRC_SRV_TOPIC_DELETED);
	CHECK(b == NULL);
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_ERR_ENDED);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_TOPIC_DELETED);
	rrc_consumer_close(c);

	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/*
 * Open the name again until its first batch starts at want: an acknowledgment reaches the stored
 * place of the name a moment after it was sent. The batch goes to first.
 */
static int reopen_at(const rrc_options_t *o, const char *topic, uint64_t want, rrc_consumer_t **out,
                     const rrc_batch_t **first)
{
	rrc_consumer_options_t *copts = copts_make(2, RRC_START_RESUME, 0, NULL);

	CHECK(copts != NULL);

	for (int attempt = 0; attempt < 100; attempt++) {
		uint64_t end = now_ms() + 5000u;
		int code = 0;
		const rrc_batch_t *b = NULL;

		CHECK(open_settled(o, topic, "app", copts, out, &code) == RRC_OK);

		while ((b == NULL || b->count == 0) && now_ms() < end) {
			CHECK(rrc_consumer_next(*out, 500, &b) == RRC_OK);
		}

		if (b != NULL && b->count != 0 && b->first_sequence == want) {
			*first = b;
			rrc_consumer_options_free(copts);
			return 0;
		}

		CHECK(b == NULL || b->count == 0 || b->first_sequence < want);
		rrc_consumer_close(*out);
		*out = NULL;
		rr_clock_sleep_ms(100);
	}

	rrc_consumer_options_free(copts);
	return 1;
}

static int test_ack(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_ack") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 6; n++) {
		CHECK(publish_n(pub, "ct_ack", n, 0xA1) == 0);
	}

	CHECK(reopen_at(u.o, "ct_ack", 1, &c, &b) == 0);
	CHECK(b->count == 2 && b->last_sequence == 2);

	/* Bad arguments send nothing: the place of the name does not move. */
	CHECK(rrc_consumer_ack(NULL, b->last_sequence) == RRC_ERR_ARG);
	CHECK(rrc_consumer_ack(c, 0) == RRC_ERR_ARG);
	CHECK(rrc_consumer_ack(c, 3) == RRC_ERR_ARG);

	/* Up to a sequence inside the batch: the rest of the batch comes again. */
	CHECK(rrc_consumer_ack(c, 1) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(reopen_at(u.o, "ct_ack", 2, &c, &b) == 0);
	CHECK(b->count == 2 && b->last_sequence == 3);

	/* A batch read past: its sequence is enough. */
	uint64_t three = b->last_sequence;

	CHECK(read_range(c, 4, 6, 0xA1) == 0);
	CHECK(rrc_consumer_ack(c, three) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(reopen_at(u.o, "ct_ack", 4, &c, &b) == 0);

	/* The last sequence of a batch is the whole batch. */
	CHECK(b->last_sequence == 5);
	CHECK(rrc_consumer_ack(c, 5) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(reopen_at(u.o, "ct_ack", 6, &c, &b) == 0);
	rrc_consumer_close(c);

	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* Seek, trying again while the group has no leader or the node is busy. */
static rrc_status_t seek_settled(rrc_consumer_t *c, uint8_t kind, uint64_t value, uint64_t *cursor)
{
	rrc_status_t rc = RRC_ERR_IO;

	for (int attempt = 0; attempt < 300; attempt++) {
		rc = rrc_consumer_seek(c, kind, value, cursor);

		if (!transient(rc, rrc_consumer_server_error(c))) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	return rc;
}

#define SEEK_MESSAGES 6u

/*
 * Read messages 1 to SEEK_MESSAGES. times gets the commit time of each, by sequence, and first the
 * last sequence of the first batch.
 */
static int read_times(rrc_consumer_t *c, uint8_t tag, uint64_t *times, uint64_t *first)
{
	uint32_t want = 1;
	uint64_t end = now_ms() + 20000u;

	while (want <= SEEK_MESSAGES) {
		const rrc_batch_t *b = NULL;

		CHECK(now_ms() < end);
		CHECK(rrc_consumer_next(c, 1000, &b) == RRC_OK);

		if (b->count != 0 && want == 1) {
			*first = b->last_sequence;
		}

		for (size_t i = 0; i < b->count; i++) {
			CHECK(want <= SEEK_MESSAGES && is_message_n(rrc_batch_message(b, i), want, tag));
			times[want] = rrc_batch_message(b, i)->commit_time_us;
			want++;
		}
	}

	return 0;
}

static int test_seek(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	rrc_consumer_t *standby = NULL;
	rrc_consumer_options_t *copts = copts_make(2, RRC_START_RESUME, 0, NULL);
	uint64_t first = 0;
	const rrc_batch_t *b = NULL;
	uint64_t times[SEEK_MESSAGES + 1u] = {0};
	uint64_t cursor = 99;
	int code = 0;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_seek") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	/* The wait keeps the commit times of two messages apart. */
	for (uint32_t n = 1; n <= SEEK_MESSAGES; n++) {
		CHECK(publish_n(pub, "ct_seek", n, 0x5E) == 0);
		rr_clock_sleep_ms(3);
	}

	CHECK(open_settled(u.o, "ct_seek", "app", copts, &c, &code) == RRC_OK);

	/* Bad arguments. */
	CHECK(rrc_consumer_seek(NULL, RRC_SEEK_LATEST, 0, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(c, RRC_SEEK_TIME + 1u, 0, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(c, RRC_SEEK_EARLIEST, 1, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(c, RRC_SEEK_LATEST, 1, &cursor) == RRC_ERR_ARG);
	CHECK(cursor == 99);
	CHECK(read_times(c, 0x5E, times, &first) == 0);
	CHECK(first == 2 && times[3] < times[4]);

	/* To a sequence: that message is the next one. The server stored the place for the name. */
	CHECK(seek_settled(c, RRC_SEEK_SEQUENCE, 3, &cursor) == RRC_OK && cursor == 2);
	CHECK(read_range(c, 3, SEEK_MESSAGES, 0x5E) == 0);
	CHECK(rrc_consumer_ack(c, first) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(reopen_at(u.o, "ct_seek", 3, &c, &b) == 0);

	/* To the first message, and past the last one: only a new message comes then. */
	CHECK(seek_settled(c, RRC_SEEK_EARLIEST, 0, &cursor) == RRC_OK && cursor == 0);
	CHECK(read_range(c, 1, SEEK_MESSAGES, 0x5E) == 0);
	CHECK(seek_settled(c, RRC_SEEK_LATEST, 0, &cursor) == RRC_OK && cursor == SEEK_MESSAGES);
	CHECK(rrc_consumer_next(c, 300, &b) == RRC_OK && b->count == 0);
	CHECK(publish_n(pub, "ct_seek", SEEK_MESSAGES + 1u, 0x5E) == 0);
	CHECK(read_range(c, SEEK_MESSAGES + 1u, SEEK_MESSAGES + 1u, 0x5E) == 0);

	/* To a time: the first message committed at or after it, the last place when there is none. */
	CHECK(seek_settled(c, RRC_SEEK_TIME, times[4], &cursor) == RRC_OK && cursor == 3);
	CHECK(read_range(c, 4, SEEK_MESSAGES + 1u, 0x5E) == 0);
	CHECK(seek_settled(c, RRC_SEEK_TIME, times[4] - 1u, &cursor) == RRC_OK && cursor == 3);
	CHECK(seek_settled(c, RRC_SEEK_TIME, 1, &cursor) == RRC_OK && cursor == 0);
	CHECK(seek_settled(c, RRC_SEEK_TIME, UINT64_MAX, &cursor) == RRC_OK);
	CHECK(cursor == SEEK_MESSAGES + 1u);
	CHECK(rrc_consumer_next(c, 300, &b) == RRC_OK && b->count == 0);

	/* Sequence 0 and a sequence past the end are refused. One past the last message is the end. */
	cursor = 99;
	CHECK(seek_settled(c, RRC_SEEK_SEQUENCE, SEEK_MESSAGES + 3u, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_BAD_REQUEST && cursor == 99);
	CHECK(seek_settled(c, RRC_SEEK_SEQUENCE, 0, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_BAD_REQUEST);
	CHECK(seek_settled(c, RRC_SEEK_SEQUENCE, SEEK_MESSAGES + 2u, &cursor) == RRC_OK);
	CHECK(cursor == SEEK_MESSAGES + 1u);

	/* No batch arrived during the refusals, so the consumer goes on. */
	CHECK(publish_n(pub, "ct_seek", SEEK_MESSAGES + 2u, 0x5E) == 0);
	CHECK(read_range(c, SEEK_MESSAGES + 2u, SEEK_MESSAGES + 2u, 0x5E) == 0);
	CHECK(seek_settled(c, RRC_SEEK_SEQUENCE, 5, NULL) == RRC_OK);
	CHECK(read_range(c, 5, SEEK_MESSAGES + 2u, 0x5E) == 0);

	/* A second consumer of the name stands by: it cannot move the place. */
	CHECK(open_settled(u.o, "ct_seek", "app", copts, &standby, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	CHECK(seek_settled(standby, RRC_SEEK_EARLIEST, 0, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(standby) == RRC_SRV_STANDBY);
	CHECK(rrc_consumer_next(standby, 300, &b) == RRC_OK && b->count == 0);
	CHECK(seek_settled(c, RRC_SEEK_EARLIEST, 0, &cursor) == RRC_OK && cursor == 0);
	CHECK(read_range(c, 1, SEEK_MESSAGES + 2u, 0x5E) == 0);

	rrc_consumer_close(standby);
	rrc_consumer_close(c);
	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* The server sends no more than its window of messages that are not acknowledged. */
static int test_window(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	rrc_consumer_options_t *one = copts_make(1, RRC_START_RESUME, 0, NULL);
	const rrc_batch_t *b = NULL;
	uint64_t last = 0;
	int code = 0;

	tc_set_window(4);
	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[1], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_window") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 10; n++) {
		CHECK(publish_n(pub, "ct_window", n, 0xA2) == 0);
	}

	CHECK(open_settled(u.o, "ct_window", "app", one, &c, &code) == RRC_OK);
	rrc_consumer_options_free(one);
	CHECK(read_keep(c, 1, 4, 0xA2, &last) == 0);
	CHECK(rrc_consumer_next(c, 700, &b) == RRC_OK && b->count == 0);

	/* An acknowledgment makes room for as many messages as it covers. */
	CHECK(last == 4 && rrc_consumer_ack(c, last) == RRC_OK);
	CHECK(read_keep(c, 5, 8, 0xA2, &last) == 0);
	CHECK(rrc_consumer_next(c, 700, &b) == RRC_OK && b->count == 0);
	CHECK(last == 8 && rrc_consumer_ack(c, last) == RRC_OK);
	CHECK(read_range(c, 9, 10, 0xA2) == 0);
	rrc_consumer_close(c);

	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

typedef struct worker {
	int index;
	rrc_consumer_t *shared; /* a consumer that another thread opened and used */
	uint32_t shared_first;
	uint32_t shared_last;
} worker_t;

/* A publisher and a consumer of its own on each thread, at the same time as the others. */
static int work(const worker_t *w)
{
	opt_t u = {0};
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	char topic[32];
	int code = 0;

	if (w->shared != NULL) {
		opts_free(&u);
		return read_range(w->shared, w->shared_first, w->shared_last, 0xE0);
	}

	snprintf(topic, sizeof(topic), "ct_t%d", w->index);
	cluster_opts(&u, tc_ports[w->index % TC_NODES], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);
	CHECK(open_settled(u.o, topic, "app", NULL, &c, &code) == RRC_OK);

	for (uint32_t n = 1; n <= WORKER_MESSAGES; n++) {
		CHECK(publish_n(pub, topic, n, (uint8_t) (0xE1 + w->index)) == 0);
	}

	CHECK(read_range(c, 1, WORKER_MESSAGES, (uint8_t) (0xE1 + w->index)) == 0);
	rrc_consumer_close(c);
	rrc_close(pub);
	opts_free(&u);
	return 0;
}

static void *work_main(void *arg)
{
	return work(arg) == 0 ? NULL : arg;
}

static int test_threads(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *shared = NULL;
	rr_thread_t threads[WORKERS];
	worker_t workers[WORKERS];
	worker_t hand = {0, NULL, 0, 0};
	rrc_consumer_options_t *one = copts_make(1, RRC_START_RESUME, 0, NULL);
	rr_thread_t hand_thread;
	void *result = NULL;
	int code = 0;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[0], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_hand") == 0);

	for (int i = 0; i < WORKERS; i++) {
		char topic[32];

		snprintf(topic, sizeof(topic), "ct_t%d", i);
		CHECK(create_topic(admin, topic) == 0);
	}

	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 6; n++) {
		CHECK(publish_n(pub, "ct_hand", n, 0xE0) == 0);
	}

	CHECK(open_settled(u.o, "ct_hand", "app", one, &shared, &code) == RRC_OK);
	rrc_consumer_options_free(one);

	for (int i = 0; i < WORKERS; i++) {
		workers[i] = (worker_t) {i, NULL, 0, 0};
		CHECK(rr_thread_create(&threads[i], work_main, &workers[i]) == RR_OK);
	}

	/* One consumer, one message per batch, moves from thread to thread while the others run. */
	hand.shared = shared;

	for (uint32_t n = 1; n <= 6; n++) {
		hand.shared_first = n;
		hand.shared_last = n;

		if (n % 2u == 0) {
			CHECK(read_range(shared, n, n, 0xE0) == 0);
			continue;
		}

		CHECK(rr_thread_create(&hand_thread, work_main, &hand) == RR_OK);
		CHECK(rr_thread_join(&hand_thread, &result) == RR_OK && result == NULL);
	}

	for (int i = 0; i < WORKERS; i++) {
		CHECK(rr_thread_join(&threads[i], &result) == RR_OK && result == NULL);
	}

	rrc_consumer_close(shared);
	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

#define HDR_NAME_LONG "n0123456789abcdefghijklmnopqrstu"
#define HDR_NAME_33 "n0123456789abcdefghijklmnopqrstuv"

/* Whether header i of m is name and value. */
static int has_header(const rrc_message_t *m, size_t i, const char *name, const uint8_t *value,
                      size_t value_len)
{
	rrc_header_t h;

	return rrc_message_header(m, i, &h) == RRC_OK && h.name_len == strlen(name) &&
	       memcmp(h.name, name, h.name_len) == 0 && h.value_len == value_len &&
	       (value_len == 0 ? h.value == NULL : memcmp(h.value, value, value_len) == 0);
}

/* The fake server cases. The first request of a connection has request id 1. */

#define SUB 7u
#define ACCEPT() {FS_ACCEPT, 0, NULL, 0, 0, NULL}
#define EXPECT(type, capture) {FS_EXPECT, (type), NULL, 0, 0, (capture)}
#define SEND(type, data, len) {FS_SEND, (type), (data), (len), 0, NULL}
#define RAW(data, len) {FS_RAW, 0, (data), (len), 0, NULL}
#define SLEEP(ms) {FS_SLEEP, 0, NULL, 0, (ms), NULL}
#define KEYS() {FS_KEYS, 0, NULL, 0, 0, NULL}
#define END() {FS_END, 0, NULL, 0, 0, NULL}
#define REFUSE(data, len) {FS_REFUSE, 0, (data), (len), 0, NULL}
#define REFUSE_ALL(data, len, ms) {FS_REFUSE_ALL, 0, (data), (len), (ms), NULL}
#define UNLISTEN() {FS_UNLISTEN, 0, NULL, 0, 0, NULL}
#define CLOSE() {FS_CLOSE, 0, NULL, 0, 0, NULL}
#define STEPS_MAX 16u

static void sub_ok(uint8_t *out, uint32_t rid, uint32_t generation, uint32_t max_messages)
{
	rr_net_subscribe_ok_t ok = {rid, SUB, generation, 0, max_messages, 1u << 20, 0};

	rr_net_subscribe_ok_encode(&ok, out);
}

/* A BATCH body: one entry per sequence, key "k", value "v" or none (even). Returns its length. */
static size_t batch(uint8_t *out, size_t cap, uint32_t sub, uint32_t generation, uint64_t first,
                    const uint64_t *seqs, uint32_t count)
{
	rr_net_batch_t b = {sub, generation, 0, 1, first, count};
	size_t pos = RR_NET_BATCH_FIXED;

	rr_net_batch_head_encode(&b, out);

	for (uint32_t i = 0; i < count; i++) {
		rr_net_batch_entry_t e;
		size_t used = 0;

		memset(&e, 0, sizeof(e));
		e.sequence = seqs[i];
		e.commit_time_us = 1000u + i;
		e.flags = RR_NET_DELIVER_REDELIVERED | RR_NET_DELIVER_TXN_LAST;
		e.rec.idem_key[0] = (uint8_t) seqs[i];
		e.rec.payload_tag = 77;
		e.rec.key = (const uint8_t *) "k";
		e.rec.key_len = 1;
		e.rec.value = (const uint8_t *) "v";
		e.rec.value_len = 1;

		if (seqs[i] % 2u == 0) {
			e.rec.value = NULL;
			e.rec.value_len = 0;
		}
		rr_net_batch_entry_head_encode(&e, out + pos);
		pos += RR_NET_BATCH_ENTRY_FIXED;

		if (rr_record_encode(&e.rec, out + pos, cap - pos, &used) != RR_OK) {
			return 0;
		}

		pos += used;
	}

	return pos;
}

static void error_body(uint8_t *out, uint32_t rid, uint16_t code)
{
	rr_net_error_t e = {rid, code};

	rr_net_error_encode(&e, out);
}

/*
 * A fake server that accepts the subscribe (granting max_messages per batch) and then runs extra.
 * The consumer is open on return, with the timeout as its connection timeout.
 */
typedef struct fake {
	fs_t fs;
	fs_step_t steps[STEPS_MAX];
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	fs_capture_t subscribe;
	rrc_consumer_t *c;
} fake_t;

static int fake_open(fake_t *f, uint32_t generation, uint32_t max_messages, uint32_t timeout_ms,
                     const fs_step_t *extra, size_t count)
{
	opt_t u = {0};
	rrc_consumer_options_t *copts = copts_make(7, RRC_START_RESUME, 0, NULL);
	const fs_step_t head[3] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, &f->subscribe),
	                           SEND(RR_NET_FRAME_SUBSCRIBE_OK, f->ok, sizeof(f->ok))};
	int code = -1;

	CHECK(count + 3u <= STEPS_MAX);
	memcpy(f->steps, head, sizeof(head));
	memcpy(f->steps + 3, extra, count * sizeof(extra[0]));
	sub_ok(f->ok, 1, generation, max_messages);
	f->c = NULL;
	CHECK(fs_listen(&f->fs) == 0);
	CHECK(fs_start(&f->fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt",
	               f->steps, count + 3u) == 0);
	fake_opts(&u, f->fs.port, timeout_ms);
	CHECK(rrc_consumer_options_set_batch_max_bytes(copts, 9000) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &f->c, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	CHECK(code == RRC_SRV_NONE && rrc_consumer_peer_port(f->c) == f->fs.port);
	opts_free(&u);
	return 0;
}

static int fake_close(fake_t *f)
{
	rrc_consumer_close(f->c);
	return fs_join(&f->fs);
}

/*
 * One frame after the subscribe that the library must refuse: the link is closed after it. The
 * server stops listening first, so a reconnect is refused at once with RRC_ERR_IO.
 */
static int fake_refuses(uint8_t type, const uint8_t *body, size_t len, uint32_t max_messages,
                        rrc_status_t want, int want_code)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	const fs_step_t extra[3] = {UNLISTEN(), SEND(type, body, len), SLEEP(300)};

	CHECK(fake_open(&f, 5, max_messages, 5000, extra, 3) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == want);
	CHECK(b == NULL);
	CHECK(rrc_consumer_server_error(f.c) == want_code);
	CHECK(rrc_consumer_next(f.c, 0, &b) == (want == RRC_ERR_ENDED ? RRC_ERR_ENDED : RRC_ERR_IO));
	CHECK(rrc_consumer_reconnects(f.c) == 0);
	CHECK(fake_close(&f) == 0);
	return 0;
}

static int test_fake_batches(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	rr_net_subscribe_t sub;
	fs_capture_t pong = {{0}, 0};
	uint8_t ping[RR_NET_PING_BYTES];
	uint8_t old[256];
	uint8_t cur[256];
	uint8_t newer[256];
	uint8_t wrapped[256];
	const uint64_t two[2] = {1, 2};
	const uint64_t gap[2] = {10, 14};
	const uint64_t one[1] = {20};
	uint64_t token = 0;
	size_t old_len = batch(old, sizeof(old), SUB, UINT32_MAX - 2u, 1, two, 2);
	size_t cur_len = batch(cur, sizeof(cur), SUB, UINT32_MAX - 1u, 1, two, 2);
	size_t newer_len = batch(newer, sizeof(newer), SUB, 2, 10, gap, 2);
	size_t wrapped_len = batch(wrapped, sizeof(wrapped), SUB, UINT32_MAX, 20, one, 1);
	const fs_step_t extra[8] = {SEND(RR_NET_FRAME_PING, ping, sizeof(ping)),
	                            SEND(RR_NET_FRAME_PONG, ping, sizeof(ping)),
	                            SEND(RR_NET_FRAME_BATCH, old, old_len),
	                            SEND(RR_NET_FRAME_BATCH, cur, cur_len),
	                            SEND(RR_NET_FRAME_BATCH, newer, newer_len),
	                            SEND(RR_NET_FRAME_BATCH, wrapped, wrapped_len),
	                            EXPECT(RR_NET_FRAME_PONG, &pong),
	                            SLEEP(800)};

	rr_net_ping_encode(0x1122334455667788ull, ping);
	CHECK(old_len != 0 && cur_len != 0 && newer_len != 0 && wrapped_len != 0);
	CHECK(fake_open(&f, UINT32_MAX - 1u, 2, 5000, extra, 8) == 0);

	/* The PING is answered, the PONG skipped, the batch of an older generation dropped. */
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK);
	CHECK(b->count == 2 && b->first_sequence == 1 && b->last_sequence == 2);
	CHECK(rrc_batch_message(b, 0)->sequence == 1 && rrc_batch_message(b, 1)->sequence == 2);
	CHECK(rrc_batch_message(b, 0)->commit_time_us == 1000 &&
	      rrc_batch_message(b, 1)->commit_time_us == 1001);
	CHECK(rrc_batch_message(b, 1)->payload_tag == 77 &&
	      rrc_batch_message(b, 1)->message_id[0] == 2);
	CHECK(rrc_batch_message(b, 0)->key_len == 1 && rrc_batch_message(b, 0)->key[0] == 'k');
	CHECK(rrc_batch_message(b, 0)->value_len == 1 && rrc_batch_message(b, 0)->value[0] == 'v');
	CHECK(rrc_batch_message(b, 1)->value_len == 0 && rrc_batch_message(b, 1)->value == NULL);
	CHECK(rrc_batch_message(b, 0)->redelivered == 1 && rrc_batch_message(b, 0)->txn_first == 0);
	CHECK(rrc_batch_message(b, 0)->txn_last == 1);

	/* A newer generation is taken, also across the wrap of the counter. Sequences may skip. */
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK);
	CHECK(b->count == 2 && b->first_sequence == 10 && b->last_sequence == 14);
	CHECK(rrc_batch_message(b, 1)->sequence == 14);

	/* After the wrap, the generation before it is the older one. */
	CHECK(rrc_consumer_next(f.c, 300, &b) == RRC_OK && b->count == 0);
	CHECK(fake_close(&f) == 0);

	CHECK(rr_net_ping_decode(pong.body, pong.len, &token) == RR_OK);
	CHECK(token == 0x1122334455667788ull);
	CHECK(rr_net_subscribe_decode(f.subscribe.body, f.subscribe.len, &sub) == RR_OK);
	CHECK(sub.request_id == 1 && sub.form == RR_NET_SUB_BATCH && sub.start == RR_NET_START_RESUME);
	CHECK(sub.batch_max_messages == 7 && sub.batch_max_bytes == 9000);
	CHECK(strcmp(sub.name, "app") == 0 && strcmp(sub.topic, "orders") == 0);
	return 0;
}

static int test_fake_bad_frames(void)
{
	uint8_t body[256];
	uint8_t err[RR_NET_ERROR_BYTES];
	const uint64_t two[2] = {1, 2};
	const uint64_t same[2] = {1, 1};
	const uint64_t three[3] = {1, 2, 3};
	size_t len = batch(body, sizeof(body), SUB + 1u, 5, 1, two, 2);

	/* Another subscription id. */
	CHECK(len != 0);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* The first entry is not first_sequence. Sequences that do not ascend. */
	len = batch(body, sizeof(body), SUB, 5, 2, two, 2);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	len = batch(body, sizeof(body), SUB, 5, 1, same, 2);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* More messages than the server granted. Bytes after the last entry. A cut entry. */
	len = batch(body, sizeof(body), SUB, 5, 1, three, 3);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len + 1u, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len - 1u, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* An entry whose record is not whole: its key length points past the frame. */
	len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	rr_put_le32(body + len - 9u, 4000u);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	len = batch(body, sizeof(body), SUB, 5, 1, two, 2);

	/* A frame that a batch subscription never gets. */
	CHECK(fake_refuses(RR_NET_FRAME_MESSAGE, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	CHECK(fake_refuses(RR_NET_FRAME_SEEK_OK, body, 16, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* A pushed error has request id 0: any other id is not for the subscription. */
	error_body(err, 9, RR_NET_ERR_TOPIC_DELETED);
	CHECK(fake_refuses(RR_NET_FRAME_ERROR, err, sizeof(err), 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) ==
	      0);
	CHECK(fake_refuses(RR_NET_FRAME_ERROR, err, sizeof(err) - 1u, 2, RRC_ERR_PROTOCOL,
	                   RRC_SRV_NONE) == 0);
	return 0;
}

/* A BATCH body from sequence 1, entry i with header block blocks[i] (NULL for an empty one). */
static size_t header_batch(uint8_t *out, size_t cap, const uint8_t *const *blocks,
                           const size_t *lens, uint32_t count)
{
	rr_net_batch_t b = {SUB, 5, 0, 1, 1, count};
	size_t pos = RR_NET_BATCH_FIXED;

	rr_net_batch_head_encode(&b, out);

	for (uint32_t i = 0; i < count; i++) {
		rr_net_batch_entry_t e;
		size_t used = 0;

		memset(&e, 0, sizeof(e));
		e.sequence = i + 1u;
		e.commit_time_us = 1000u;
		e.rec.idem_key[0] = 1;
		e.rec.value = (const uint8_t *) "v";
		e.rec.value_len = 1;
		e.rec.hdr_block = blocks[i];
		e.rec.hdr_block_len = (uint32_t) lens[i];
		rr_net_batch_entry_head_encode(&e, out + pos);
		pos += RR_NET_BATCH_ENTRY_FIXED;

		if (rr_record_encode(&e.rec, out + pos, cap - pos, &used) != RR_OK) {
			return 0;
		}

		pos += used;
	}

	return pos;
}

/* Where the header block of the first entry of a header_batch starts. */
#define FIRST_BLOCK (RR_NET_BATCH_FIXED + RR_NET_BATCH_ENTRY_FIXED + RR_RECORD_FIXED_BYTES)

/* The views of a batch: a broker's header is returned, an empty block has none. */
static int test_fake_headers(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	rrc_header_t h;
	uint8_t big[RR_HDR_VALUE_MAX];
	uint8_t first[1200];
	uint8_t third[64];
	uint8_t body[2048];
	size_t first_len = 0;
	size_t third_len = 0;
	const rr_header_t hdrs[4] = {{"rr.broker", 9, (const uint8_t *) "1", 1},
	                             {HDR_NAME_LONG, RR_HDR_NAME_MAX, big, RR_HDR_VALUE_MAX},
	                             {"empty", 5, NULL, 0},
	                             {"last", 4, (const uint8_t *) "end", 3}};
	const rr_header_t tail = {"a", 1, (const uint8_t *) "b", 1};

	memset(big, 'v', sizeof(big));
	CHECK(strcmp(RRC_HEADER_BROKER_PREFIX, RR_HDR_BROKER_PREFIX) == 0);
	CHECK(rr_hdrblock_encode(hdrs, 4, first, sizeof(first), &first_len) == RR_OK);
	CHECK(rr_hdrblock_encode(&tail, 1, third, sizeof(third), &third_len) == RR_OK);

	const uint8_t *blocks[3] = {first, NULL, third};
	const size_t lens[3] = {first_len, 0, third_len};
	size_t len = header_batch(body, sizeof(body), blocks, lens, 3);
	const fs_step_t extra[2] = {SEND(RR_NET_FRAME_BATCH, body, len), SLEEP(300)};

	CHECK(len != 0);
	CHECK(fake_open(&f, 5, 3, 5000, extra, 2) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->count == 3);
	CHECK(rrc_batch_message(b, 0)->header_count == 4);
	CHECK(has_header(rrc_batch_message(b, 0), 0, "rr.broker", (const uint8_t *) "1", 1));
	CHECK(has_header(rrc_batch_message(b, 0), 1, HDR_NAME_LONG, big, sizeof(big)));
	CHECK(has_header(rrc_batch_message(b, 0), 2, "empty", NULL, 0));
	CHECK(has_header(rrc_batch_message(b, 0), 3, "last", (const uint8_t *) "end", 3));
	CHECK(rrc_message_header(rrc_batch_message(b, 0), 4, &h) == RRC_ERR_ARG);
	CHECK(rrc_batch_message(b, 1)->header_count == 0);
	CHECK(rrc_message_header(rrc_batch_message(b, 1), 0, &h) == RRC_ERR_ARG);
	CHECK(rrc_batch_message(b, 2)->header_count == 1);
	CHECK(has_header(rrc_batch_message(b, 2), 0, "a", (const uint8_t *) "b", 1));
	CHECK(rrc_batch_message(b, 2)->value_len == 1 && rrc_batch_message(b, 2)->value[0] == 'v');
	CHECK(rrc_message_header(NULL, 0, &h) == RRC_ERR_ARG);
	CHECK(rrc_message_header(rrc_batch_message(b, 2), 0, NULL) == RRC_ERR_ARG);
	CHECK(fake_close(&f) == 0);
	return 0;
}

/* A header block that breaks the format ends the link as any bad frame does. */
static int test_fake_bad_headers(void)
{
	uint8_t block[64];
	uint8_t body[256];
	size_t block_len = 0;
	const rr_header_t one = {"ab", 2, (const uint8_t *) "cd", 2};
	const uint8_t *blocks[1] = {block};
	size_t lens[1];
	size_t len;

	CHECK(rr_hdrblock_encode(&one, 1, block, sizeof(block), &block_len) == RR_OK);
	lens[0] = block_len;

	/* The count names a second header that is not there. */
	len = header_batch(body, sizeof(body), blocks, lens, 1);
	CHECK(len != 0);
	rr_put_le16(body + FIRST_BLOCK, 2);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* A name byte outside [A-Za-z0-9._-]. */
	len = header_batch(body, sizeof(body), blocks, lens, 1);
	body[FIRST_BLOCK + 4u] = ' ';
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);

	/* A value length past the record. */
	len = header_batch(body, sizeof(body), blocks, lens, 1);
	rr_put_le16(body + FIRST_BLOCK + 6u, 200);
	CHECK(fake_refuses(RR_NET_FRAME_BATCH, body, len, 2, RRC_ERR_PROTOCOL, RRC_SRV_NONE) == 0);
	return 0;
}

static int test_fake_ends(void)
{
	static const uint16_t final[5] = {RR_NET_ERR_TOPIC_DELETED, RR_NET_ERR_UNKNOWN_TOPIC,
	                                  RR_NET_ERR_DENIED, RR_NET_ERR_CURSOR_BEHIND_RETENTION,
	                                  RR_NET_ERR_BAD_REQUEST};
	static const uint16_t passing[5] = {RR_NET_ERR_INTERNAL, RR_NET_ERR_BUSY, RR_NET_ERR_NO_LEADER,
	                                    RR_NET_ERR_UNKNOWN_SUBSCRIPTION, RR_NET_ERR_STOPPING};
	uint8_t err[RR_NET_ERROR_BYTES];

	for (size_t i = 0; i < 5; i++) {
		error_body(err, 0, final[i]);
		CHECK(fake_refuses(RR_NET_FRAME_ERROR, err, sizeof(err), 2, RRC_ERR_ENDED, final[i]) == 0);
	}

	/*
	 * A passing code starts a reconnect in the same call, which this server refuses: RRC_ERR_IO,
	 * the code kept. STOPPING leaves its node out, and no other is left: the call gives it.
	 */
	for (size_t i = 0; i < 5; i++) {
		rrc_status_t want = passing[i] == RR_NET_ERR_STOPPING ? RRC_ERR_SERVER : RRC_ERR_IO;

		error_body(err, 0, passing[i]);
		CHECK(fake_refuses(RR_NET_FRAME_ERROR, err, sizeof(err), 2, want, passing[i]) == 0);
	}

	return 0;
}

/* Run a script against rrc_consumer_open. */
static int fake_open_gives(const fs_step_t *steps, size_t count, uint32_t max_redirects,
                           rrc_status_t want, int want_code, fs_t *fs)
{
	opt_t u = {0};
	rrc_consumer_t *c = NULL;
	int code = -1;

	CHECK(fs_start(fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt", steps,
	               count) == 0);
	fake_opts(&u, fs->port, 5000);
	CHECK(rrc_options_set_max_redirects(u.o, max_redirects) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", NULL, &c, &code) == want);
	CHECK(code == want_code && (c != NULL) == (want == RRC_OK));
	rrc_consumer_close(c);
	CHECK(fs_join(fs) == 0);
	opts_free(&u);
	return 0;
}

static int test_fake_open(void)
{
	fs_t fs;
	rr_net_redirect_t to = {.request_id = 1,
	                        .term = 3,
	                        .host = "127.0.0.1",
	                        .group_id = 7,
	                        .role = RR_NET_REDIRECT_MEMBER};
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t e1[RR_NET_ERROR_BYTES];
	uint8_t redirect[RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX];
	size_t redirect_len = 0;
	const fs_step_t refused[3] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_ERROR, e1, sizeof(e1))};
	const fs_step_t granted[3] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok))};
	const fs_step_t loop[10] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                            ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                            ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_REDIRECT, redirect, redirect_len),
	                            ACCEPT()};
	fs_step_t loop_sized[10];
	uint8_t e0[RR_NET_ERROR_BYTES];
	const fs_step_t hello_refused[1] = {REFUSE(e0, sizeof(e0))};

	/* A refused hello gives its code, with or without a place for it, and no consumer. */
	error_body(e0, 0, RR_NET_ERR_STOPPING);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(hello_refused, 1, 5, RRC_ERR_SERVER, RRC_SRV_STOPPING, &fs) == 0);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt",
	               hello_refused, 1) == 0);
	{
		opt_t u = {0};
		rrc_consumer_t *c = NULL;

		fake_opts(&u, fs.port, 5000);
		CHECK(rrc_consumer_open(u.o, "orders", "app", NULL, &c, NULL) == RRC_ERR_SERVER);
		CHECK(c == NULL);
		opts_free(&u);
	}
	CHECK(fs_join(&fs) == 0);

	/* A refusal gives its code, and no consumer. */
	error_body(e1, 1, RR_NET_ERR_DENIED);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(refused, 3, 5, RRC_ERR_SERVER, RRC_SRV_DENIED, &fs) == 0);

	/* BUSY and NO_LEADER come back after one SUBSCRIBE, redirects left or not: open again. */
	error_body(e1, 1, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(refused, 3, 5, RRC_ERR_SERVER, RRC_SRV_BUSY, &fs) == 0);
	error_body(e1, 1, RR_NET_ERR_NO_LEADER);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(refused, 3, 5, RRC_ERR_SERVER, RRC_SRV_NO_LEADER, &fs) == 0);

	/* A grant the library cannot hold: no messages per batch, or more than the protocol has. */
	sub_ok(ok, 1, 5, 0);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(granted, 3, 5, RRC_ERR_PROTOCOL, RRC_SRV_NONE, &fs) == 0);
	sub_ok(ok, 1, 5, RR_NET_BATCH_COUNT_MAX + 1u);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(granted, 3, 5, RRC_ERR_PROTOCOL, RRC_SRV_NONE, &fs) == 0);
	sub_ok(ok, 1, 5, RR_NET_BATCH_COUNT_MAX);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fake_open_gives(granted, 3, 5, RRC_OK, RRC_SRV_NONE, &fs) == 0);

	/* A server that keeps redirecting to itself: the open gives up after max_redirects. */
	CHECK(fs_listen(&fs) == 0);
	to.port = fs.port;
	CHECK(rr_net_redirect_encode(&to, redirect, &redirect_len) == RR_OK);
	memcpy(loop_sized, loop, sizeof(loop));
	loop_sized[2].len = redirect_len;
	loop_sized[5].len = redirect_len;
	loop_sized[8].len = redirect_len;
	CHECK(fake_open_gives(loop_sized, 10, 2, RRC_ERR_REDIRECTS, RRC_SRV_NONE, &fs) == 0);
	return 0;
}

static volatile sig_atomic_t alarms;

static void on_alarm(int sig)
{
	RR_UNUSED(sig);
	alarms = alarms + 1;
}

/* The fake server thread starts with SIGALRM blocked, so the alarm reaches the calling thread. */
static int block_alarm(int how)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	return pthread_sigmask(how, &set, NULL);
}

static int alarm_in(uint32_t ms)
{
	struct sigaction sa;
	struct itimerval it;

	memset(&sa, 0, sizeof(sa));
	memset(&it, 0, sizeof(it));
	sa.sa_handler = on_alarm;
	sigemptyset(&sa.sa_mask);
	it.it_value.tv_sec = (time_t) (ms / 1000u);
	it.it_value.tv_usec = (suseconds_t) (ms % 1000u) * 1000;
	alarms = 0;
	return sigaction(SIGALRM, &sa, NULL) == 0 && setitimer(ITIMER_REAL, &it, NULL) == 0 ? 0 : 1;
}

/* The start of the options goes on the wire as it is. */
static int test_fake_start(void)
{
	fs_t fs;
	fs_capture_t got = {{0}, 0};
	rr_net_subscribe_t sub;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	const fs_step_t granted[3] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, &got),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok))};
	const uint32_t starts[3] = {RRC_START_RESUME, RRC_START_EARLIEST, RRC_START_LATEST};

	sub_ok(ok, 1, 5, 2);

	for (size_t i = 0; i < 3; i++) {
		opt_t u = {0};
		rrc_consumer_t *c = NULL;
		rrc_consumer_options_t *copts = copts_make(0, starts[i], 0, NULL);
		int code = -1;

		CHECK(fs_listen(&fs) == 0);
		CHECK(fs_start(&fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt",
		               granted, 3) == 0);
		fake_opts(&u, fs.port, 5000);
		CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_OK);
		rrc_consumer_options_free(copts);
		rrc_consumer_close(c);
		CHECK(fs_join(&fs) == 0);
		CHECK(rr_net_subscribe_decode(got.body, got.len, &sub) == RR_OK);
		CHECK(sub.start == starts[i]);
		opts_free(&u);
	}

	return 0;
}

static int test_fake_timing(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	uint8_t body[256];
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 256];
	uint8_t huge[RR_NET_FRAME_HEADER_BYTES];
	uint8_t damaged[RR_NET_FRAME_HEADER_BYTES + 256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	size_t total = rr_net_client_frame_build(frame, RR_NET_FRAME_BATCH, body, len);
	size_t half = RR_NET_FRAME_HEADER_BYTES + len / 2u;
	const fs_step_t cut_header[3] = {UNLISTEN(), RAW(frame, 10), SLEEP(1500)};
	const fs_step_t cut_body[3] = {UNLISTEN(), RAW(frame, half), SLEEP(1500)};
	const fs_step_t split[3] = {RAW(frame, half), SLEEP(700), RAW(frame + half, total - half)};
	const fs_step_t split_header[3] = {RAW(frame, 10), SLEEP(700), RAW(frame + 10, total - 10)};
	const fs_step_t quiet[1] = {SLEEP(900)};
	const fs_step_t bad_crc[2] = {RAW(damaged, total), SLEEP(300)};
	const fs_step_t too_big[2] = {RAW(huge, sizeof(huge)), SLEEP(1500)};
	uint64_t t0;

	CHECK(len != 0);

	/*
	 * A frame that stops inside its header or its body: the connection timeout ends it, after the
	 * call's time, so the call makes no reconnect. The next call dials, and is refused.
	 */
	CHECK(fake_open(&f, 5, 2, 300, cut_header, 3) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 200, &b) == RRC_ERR_TIMEOUT && b == NULL);
	CHECK(now_ms() - t0 >= 250 && now_ms() - t0 < 1400);
	CHECK(rrc_consumer_next(f.c, 0, &b) == RRC_ERR_IO);
	CHECK(fake_close(&f) == 0);
	CHECK(fake_open(&f, 5, 2, 300, cut_body, 3) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 200, &b) == RRC_ERR_TIMEOUT && b == NULL);
	CHECK(now_ms() - t0 >= 250 && now_ms() - t0 < 1400);
	CHECK(fake_close(&f) == 0);

	/* The wait of the call covers the start of a frame only: a frame that started is read whole. */
	CHECK(fake_open(&f, 5, 2, 5000, split, 3) == 0);
	rr_clock_sleep_ms(300);
	CHECK(rrc_consumer_next(f.c, 20, &b) == RRC_OK && b->count == 2);
	CHECK(fake_close(&f) == 0);
	CHECK(fake_open(&f, 5, 2, 5000, split_header, 3) == 0);
	rr_clock_sleep_ms(300);
	CHECK(rrc_consumer_next(f.c, 20, &b) == RRC_OK && b->count == 2);
	CHECK(fake_close(&f) == 0);

	/* A signal inside a frame does not cut it. */
	CHECK(block_alarm(SIG_BLOCK) == 0);
	CHECK(fake_open(&f, 5, 2, 5000, split, 3) == 0);
	CHECK(block_alarm(SIG_UNBLOCK) == 0);
	rr_clock_sleep_ms(300);
	CHECK(alarm_in(150) == 0);
	CHECK(rrc_consumer_next(f.c, 20, &b) == RRC_OK && b->count == 2 && alarms == 1);
	CHECK(fake_close(&f) == 0);

	/* A signal during the wait does not end the wait, and is no failure. */
	CHECK(block_alarm(SIG_BLOCK) == 0);
	CHECK(fake_open(&f, 5, 2, 5000, quiet, 1) == 0);
	CHECK(block_alarm(SIG_UNBLOCK) == 0);
	CHECK(alarm_in(100) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 500, &b) == RRC_OK && b->count == 0 && alarms == 1);
	CHECK(now_ms() - t0 >= 450);
	CHECK(fake_close(&f) == 0);

	/* A frame whose checksum does not match its body. */
	memcpy(damaged, frame, total);
	damaged[total - 1u] ^= 1u;
	CHECK(fake_open(&f, 5, 2, 5000, bad_crc, 2) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_ERR_PROTOCOL);
	CHECK(fake_close(&f) == 0);

	/* A body above the largest frame is refused from its header, before a byte of it is read. */
	rr_net_frame_header_encode(huge, RR_NET_FRAME_BATCH, body, 0);
	rr_put_le32(huge + 8, RR_NET_CLIENT_BODY_MAX + 1u);
	CHECK(fake_open(&f, 5, 2, 5000, too_big, 2) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 5000, &b) == RRC_ERR_PROTOCOL);
	CHECK(now_ms() - t0 < 1400);
	CHECK(fake_close(&f) == 0);
	return 0;
}

/* What wakes or shortens the wait of rrc_consumer_next without being a batch for the caller. */
static int test_fake_waits(void)
{
	fake_t f;
	fs_t fs;
	opt_t u = {0};
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	uint8_t first[256];
	uint8_t second[256];
	uint8_t stale[256];
	uint8_t both[2u * (RR_NET_FRAME_HEADER_BYTES + 256u)];
	uint8_t ping[RR_NET_PING_BYTES];
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	size_t first_len = batch(first, sizeof(first), SUB, 5, 1, two, 2);
	size_t second_len = batch(second, sizeof(second), SUB, 5, 3, next_two, 2);
	size_t stale_len = batch(stale, sizeof(stale), SUB, 4, 1, two, 2);
	size_t both_len = rr_net_client_frame_build(both, RR_NET_FRAME_BATCH, first, first_len);
	const fs_step_t keys[4] = {KEYS(), SLEEP(900), SEND(RR_NET_FRAME_BATCH, first, first_len),
	                           SLEEP(300)};
	const fs_step_t late_stale[3] = {SLEEP(500), SEND(RR_NET_FRAME_BATCH, stale, stale_len),
	                                 SLEEP(1200)};
	const fs_step_t late_ping[4] = {SLEEP(500), SEND(RR_NET_FRAME_PING, ping, sizeof(ping)),
	                                EXPECT(RR_NET_FRAME_PONG, NULL), SLEEP(1200)};
	const fs_step_t slow_tls[4] = {SLEEP(400), ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                               SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok))};
	fs_step_t one_record[2] = {RAW(both, 0), SLEEP(1200)};
	uint64_t t0;
	int code = -1;

	CHECK(first_len != 0 && second_len != 0 && stale_len != 0);
	both_len += rr_net_client_frame_build(both + both_len, RR_NET_FRAME_BATCH, second, second_len);
	one_record[0].len = both_len;
	rr_net_ping_encode(5, ping);

	/* A TLS record without frame data wakes the wait: it is no batch and no failure. */
	CHECK(fake_open(&f, 5, 2, 300, keys, 4) == 0);
	rr_clock_sleep_ms(150);
	CHECK(rrc_consumer_next(f.c, 100, &b) == RRC_OK && b->count == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->count == 2);
	CHECK(fake_close(&f) == 0);

	/* Two frames in one TLS record: the second is read without a wait on the socket. */
	CHECK(fake_open(&f, 5, 2, 5000, one_record, 2) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->count == 2 && b->first_sequence == 1);
	CHECK(rrc_consumer_next(f.c, 300, &b) == RRC_OK && b->count == 2 && b->first_sequence == 3);
	CHECK(fake_close(&f) == 0);

	/* A dropped batch or a PING in the middle of the wait does not start the wait again. */
	CHECK(fake_open(&f, 5, 2, 5000, late_stale, 3) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 700, &b) == RRC_OK && b->count == 0);
	CHECK(now_ms() - t0 >= 650 && now_ms() - t0 < 1000);
	CHECK(fake_close(&f) == 0);
	CHECK(fake_open(&f, 5, 2, 5000, late_ping, 4) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(f.c, 700, &b) == RRC_OK && b->count == 0);
	CHECK(now_ms() - t0 >= 650 && now_ms() - t0 < 1000);
	CHECK(fake_close(&f) == 0);

	/* A signal inside the TLS handshake does not fail the open. */
	sub_ok(ok, 1, 5, 2);
	CHECK(block_alarm(SIG_BLOCK) == 0);
	CHECK(fs_listen(&fs) == 0);
	CHECK(fs_start(&fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt",
	               slow_tls, 4) == 0);
	CHECK(block_alarm(SIG_UNBLOCK) == 0);
	fake_opts(&u, fs.port, 5000);
	CHECK(alarm_in(150) == 0);
	CHECK(rrc_consumer_open(u.o, "orders", "app", NULL, &c, &code) == RRC_OK && alarms == 1);
	rrc_consumer_close(c);
	CHECK(fs_join(&fs) == 0);
	opts_free(&u);
	return 0;
}

static int is_ack(const fs_capture_t *k, uint32_t rid, uint32_t generation, uint64_t sequence)
{
	rr_net_ack_t m;

	return rr_net_ack_decode(k->body, k->len, &m) == RR_OK && m.request_id == rid &&
	       m.subscription_id == SUB && m.generation == generation && m.sequence == sequence;
}

static int test_fake_ack(void)
{
	fake_t f;
	const rrc_batch_t *b1 = NULL;
	const rrc_batch_t *b2 = NULL;
	uint64_t old = 0;
	fs_capture_t ack1 = {{0}, 0};
	fs_capture_t ack2 = {{0}, 0};
	uint8_t first[256];
	uint8_t second[256];
	uint8_t newer[256];
	uint8_t err[RR_NET_ERROR_BYTES];
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	const uint64_t gap[2] = {10, 14};
	size_t first_len = batch(first, sizeof(first), SUB, 5, 1, two, 2);
	size_t second_len = batch(second, sizeof(second), SUB, 5, 3, next_two, 2);
	size_t newer_len = batch(newer, sizeof(newer), SUB, 6, 10, gap, 2);
	const fs_step_t both[5] = {
	    SEND(RR_NET_FRAME_BATCH, first, first_len), EXPECT(RR_NET_FRAME_ACK, &ack1),
	    SEND(RR_NET_FRAME_BATCH, second, second_len), EXPECT(RR_NET_FRAME_ACK, &ack2), SLEEP(200)};
	const fs_step_t moved[4] = {SEND(RR_NET_FRAME_BATCH, first, first_len),
	                            SEND(RR_NET_FRAME_BATCH, newer, newer_len),
	                            EXPECT(RR_NET_FRAME_ACK, &ack1), SLEEP(200)};
	const fs_step_t broken[3] = {SEND(RR_NET_FRAME_BATCH, first, first_len),
	                             SEND(RR_NET_FRAME_MESSAGE, first, first_len), SLEEP(300)};
	const fs_step_t ended[3] = {SEND(RR_NET_FRAME_BATCH, first, first_len),
	                            SEND(RR_NET_FRAME_ERROR, err, sizeof(err)), SLEEP(300)};

	CHECK(first_len != 0 && second_len != 0 && newer_len != 0);
	error_body(err, 0, RR_NET_ERR_TOPIC_DELETED);

	/* The frames: the subscribe took request id 1, each acknowledgment takes the next one. */
	CHECK(fake_open(&f, 5, 2, 5000, both, 5) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->count == 2);
	CHECK(rrc_consumer_ack(f.c, b1->last_sequence) == RRC_OK);
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_OK && b2->count == 2);
	CHECK(rrc_consumer_ack(f.c, 3) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_ack(&ack1, 2, 5, 2) && is_ack(&ack2, 3, 5, 3));

	/*
	 * A sequence of a generation that the server replaced is not acknowledged, and one above every
	 * delivered sequence is refused: the first frame the server sees is for the newer batch.
	 */
	CHECK(fake_open(&f, 5, 2, 5000, moved, 4) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 1);
	old = b1->last_sequence;
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_OK && b2->first_sequence == 10);
	CHECK(b1 == b2 && b2->last_sequence == 14);
	CHECK(rrc_consumer_ack(f.c, old) == RRC_OK);
	CHECK(rrc_consumer_ack(f.c, 15) == RRC_ERR_ARG);
	CHECK(rrc_consumer_ack(f.c, 9) == RRC_OK);
	CHECK(rrc_consumer_ack(f.c, 12) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_ack(&ack1, 2, 6, 12));

	/* After a failure the connection is closed; after the end the consumer stays ended. */
	CHECK(fake_open(&f, 5, 2, 5000, broken, 3) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->count == 2);
	old = b1->last_sequence;
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_ERR_PROTOCOL && b2 == NULL);
	CHECK(rrc_consumer_ack(f.c, old) == RRC_ERR_IO);
	CHECK(fake_close(&f) == 0);
	CHECK(fake_open(&f, 5, 2, 5000, ended, 3) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->count == 2);
	old = b1->last_sequence;
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_ERR_ENDED);
	CHECK(rrc_consumer_ack(f.c, old) == RRC_ERR_ENDED);
	CHECK(fake_close(&f) == 0);
	return 0;
}

static void seek_ok_body(uint8_t *out, uint32_t rid, uint32_t generation, uint64_t cursor)
{
	rr_net_seek_ok_t ok = {rid, generation, cursor};

	rr_net_seek_ok_encode(&ok, out);
}

static int is_seek(const fs_capture_t *k, uint32_t rid, uint8_t kind, uint64_t value)
{
	rr_net_seek_t m;

	return rr_net_seek_decode(k->body, k->len, &m) == RR_OK && m.request_id == rid &&
	       m.subscription_id == SUB && m.kind == kind && m.value == value;
}

/*
 * A seek, request id 2, on a consumer of generation 5 that gets an optional batch and then one
 * frame. The seek fails with want, and unless it is a refusal the connection is closed.
 */
static int seek_gives(const uint8_t *pre, size_t pre_len, uint8_t type, const uint8_t *body,
                      size_t len, rrc_status_t want, int want_code)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	uint64_t cursor = 99;
	const fs_step_t with[5] = {UNLISTEN(), EXPECT(RR_NET_FRAME_SEEK, NULL),
	                           SEND(RR_NET_FRAME_BATCH, pre, pre_len), SEND(type, body, len),
	                           SLEEP(100)};
	const fs_step_t without[4] = {UNLISTEN(), EXPECT(RR_NET_FRAME_SEEK, NULL),
	                              SEND(type, body, len), SLEEP(100)};
	rrc_status_t after = want == RRC_ERR_ENDED ? RRC_ERR_ENDED : RRC_ERR_IO;

	/* The seek does not dial; next does, and this server refuses it. */
	CHECK(fake_open(&f, 5, 2, 5000, pre != NULL ? with : without, pre != NULL ? 5 : 4) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, &cursor) == want);
	CHECK(cursor == 99 && rrc_consumer_server_error(f.c) == want_code);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, &cursor) == after);
	CHECK(rrc_consumer_next(f.c, 0, &b) == after);
	CHECK(fake_close(&f) == 0);
	return 0;
}

static int test_fake_seek(void)
{
	fake_t f;
	const rrc_batch_t *b1 = NULL;
	const rrc_batch_t *b2 = NULL;
	uint64_t before = 0;
	fs_capture_t seek1 = {{0}, 0};
	fs_capture_t seek2 = {{0}, 0};
	fs_capture_t pong = {{0}, 0};
	fs_capture_t ack = {{0}, 0};
	uint8_t ping[RR_NET_PING_BYTES];
	uint8_t older[256];
	uint8_t first[256];
	uint8_t second[256];
	uint8_t moved[256];
	uint8_t late[256];
	uint8_t ok6[RR_NET_SEEK_OK_BYTES];
	uint8_t ok6_next[RR_NET_SEEK_OK_BYTES];
	uint8_t ok7[RR_NET_SEEK_OK_BYTES];
	uint8_t e2[RR_NET_ERROR_BYTES];
	uint8_t ok_again[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t again_first[256];
	fs_capture_t resub = {{0}, 0};
	rr_net_subscribe_t sub;
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	const uint64_t gap[2] = {10, 14};
	uint64_t cursor = 99;
	size_t again_first_len = batch(again_first, sizeof(again_first), SUB, 8, 1, two, 2);
	size_t older_len = batch(older, sizeof(older), SUB, 4, 1, two, 2);
	size_t first_len = batch(first, sizeof(first), SUB, 5, 1, two, 2);
	size_t second_len = batch(second, sizeof(second), SUB, 5, 3, next_two, 2);
	size_t moved_len = batch(moved, sizeof(moved), SUB, 6, 10, gap, 2);
	size_t late_len = batch(late, sizeof(late), SUB, 7, 1, two, 2);
	const fs_step_t moves[9] = {SEND(RR_NET_FRAME_BATCH, first, first_len),
	                            EXPECT(RR_NET_FRAME_SEEK, &seek1),
	                            SEND(RR_NET_FRAME_PING, ping, sizeof(ping)),
	                            SEND(RR_NET_FRAME_BATCH, second, second_len),
	                            EXPECT(RR_NET_FRAME_PONG, &pong),
	                            SEND(RR_NET_FRAME_SEEK_OK, ok6, sizeof(ok6)),
	                            SEND(RR_NET_FRAME_BATCH, moved, moved_len),
	                            EXPECT(RR_NET_FRAME_ACK, &ack),
	                            SLEEP(100)};
	const fs_step_t clean[5] = {EXPECT(RR_NET_FRAME_SEEK, NULL),
	                            SEND(RR_NET_FRAME_BATCH, older, older_len),
	                            SEND(RR_NET_FRAME_ERROR, e2, sizeof(e2)),
	                            SEND(RR_NET_FRAME_BATCH, first, first_len), SLEEP(100)};
	const fs_step_t again[7] = {EXPECT(RR_NET_FRAME_SEEK, &seek1),
	                            SEND(RR_NET_FRAME_BATCH, first, first_len),
	                            SEND(RR_NET_FRAME_ERROR, e2, sizeof(e2)),
	                            EXPECT(RR_NET_FRAME_SEEK, &seek2),
	                            SEND(RR_NET_FRAME_SEEK_OK, ok6_next, sizeof(ok6_next)),
	                            SEND(RR_NET_FRAME_BATCH, moved, moved_len),
	                            SLEEP(100)};
	const fs_step_t lost[10] = {EXPECT(RR_NET_FRAME_SEEK, NULL),
	                            SEND(RR_NET_FRAME_BATCH, first, first_len),
	                            SEND(RR_NET_FRAME_ERROR, e2, sizeof(e2)),
	                            SEND(RR_NET_FRAME_BATCH, second, second_len),
	                            ACCEPT(),
	                            UNLISTEN(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, &resub),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_again, sizeof(ok_again)),
	                            SEND(RR_NET_FRAME_BATCH, again_first, again_first_len),
	                            SLEEP(300)};
	const fs_step_t between[5] = {EXPECT(RR_NET_FRAME_SEEK, NULL),
	                              SEND(RR_NET_FRAME_BATCH, moved, moved_len),
	                              SEND(RR_NET_FRAME_SEEK_OK, ok7, sizeof(ok7)),
	                              SEND(RR_NET_FRAME_BATCH, late, late_len), SLEEP(100)};

	CHECK(older_len != 0 && first_len != 0 && second_len != 0 && moved_len != 0 && late_len != 0);
	rr_net_ping_encode(7, ping);
	seek_ok_body(ok6, 2, 6, 9);
	seek_ok_body(ok6_next, 3, 6, 9);
	seek_ok_body(ok7, 2, 7, 0);

	/*
	 * The seek is request 2. A PING before the reply is answered, a batch before it is not
	 * delivered, and the batch from before the seek is not acknowledged: the acknowledgment the
	 * server sees is request 3, for the batch of the new generation.
	 */
	CHECK(fake_open(&f, 5, 2, 5000, moves, 9) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 1);
	before = b1->last_sequence;
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_TIME + 1u, 0, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_EARLIEST, 1, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 1, &cursor) == RRC_ERR_ARG);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_SEQUENCE, 10, &cursor) == RRC_OK && cursor == 9);
	CHECK(rrc_consumer_ack(f.c, before) == RRC_OK);
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_OK && b2->first_sequence == 10);
	CHECK(rrc_consumer_ack(f.c, b2->last_sequence) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_seek(&seek1, 2, RR_NET_SEEK_SEQUENCE, 10) && is_ack(&ack, 3, 6, 14));
	CHECK(pong.len == RR_NET_PING_BYTES);

	/* A refusal keeps the connection. A batch of an older generation before it changes nothing. */
	error_body(e2, 2, RR_NET_ERR_BUSY);
	CHECK(fake_open(&f, 5, 2, 5000, clean, 5) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(f.c) == RRC_SRV_BUSY && cursor == 9);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 1);
	CHECK(fake_close(&f) == 0);

	/* A batch that the consumer stood at came before the refusal: a second seek takes its place. */
	error_body(e2, 2, RR_NET_ERR_BAD_REQUEST);
	CHECK(fake_open(&f, 5, 2, 5000, again, 7) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_SEQUENCE, 99, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(f.c) == RRC_SRV_BAD_REQUEST);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_TIME, 1234, &cursor) == RRC_OK && cursor == 9);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 10);
	CHECK(fake_close(&f) == 0);
	CHECK(is_seek(&seek1, 2, RR_NET_SEEK_SEQUENCE, 99) &&
	      is_seek(&seek2, 3, RR_NET_SEEK_TIME, 1234));

	/*
	 * Without a second seek that batch is lost to the connection: the next read closes it, does not
	 * deliver the batch that follows the lost one, and reconnects (the subscribe is request 3), so
	 * the lost batch comes again.
	 */
	error_body(e2, 2, RR_NET_ERR_CURSOR_BEHIND_RETENTION);
	sub_ok(ok_again, 3, 8, 2);
	CHECK(again_first_len != 0);
	CHECK(fake_open(&f, 5, 2, 5000, lost, 10) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_SEQUENCE, 1, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(f.c) == RRC_SRV_CURSOR_BEHIND_RETENTION);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 1);
	CHECK(rrc_consumer_next(f.c, 200, &b2) == RRC_OK && b2->count == 0);
	CHECK(rrc_consumer_reconnects(f.c) == 1);
	CHECK(fake_close(&f) == 0);
	CHECK(rr_net_subscribe_decode(resub.body, resub.len, &sub) == RR_OK);
	CHECK(sub.request_id == 3 && sub.start == RR_NET_START_RESUME);

	/* A batch of a generation between the old one and the one of the reply is replaced too. */
	CHECK(fake_open(&f, 5, 2, 5000, between, 5) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_EARLIEST, 0, NULL) == RRC_OK);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->first_sequence == 1);
	CHECK(rrc_consumer_ack(f.c, b1->last_sequence) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	return 0;
}

/* The batch belongs to the consumer: one object, read by index, kept by an ack, refilled by next.
 */
static int test_fake_batch_owned(void)
{
	fake_t f;
	const rrc_batch_t *b1 = NULL;
	const rrc_batch_t *b2 = NULL;
	fs_capture_t ack1 = {{0}, 0};
	fs_capture_t ack2 = {{0}, 0};
	uint8_t first[256];
	uint8_t second[256];
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	size_t first_len = batch(first, sizeof(first), SUB, 5, 1, two, 2);
	size_t second_len = batch(second, sizeof(second), SUB, 5, 3, next_two, 2);
	const fs_step_t steps[5] = {
	    SEND(RR_NET_FRAME_BATCH, first, first_len), EXPECT(RR_NET_FRAME_ACK, &ack1),
	    SEND(RR_NET_FRAME_BATCH, second, second_len), EXPECT(RR_NET_FRAME_ACK, &ack2), SLEEP(200)};

	CHECK(first_len != 0 && second_len != 0);
	CHECK(fake_open(&f, 5, 2, 5000, steps, 5) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b1) == RRC_OK && b1->count == 2);
	CHECK(rrc_batch_message(NULL, 0) == NULL && rrc_batch_message(b1, 2) == NULL);
	CHECK(rrc_batch_message(b1, 1)->sequence == 2);

	/* An ack leaves the batch as it was. */
	CHECK(rrc_consumer_ack(f.c, 2) == RRC_OK);
	CHECK(b1->count == 2 && b1->last_sequence == 2 && rrc_batch_message(b1, 0)->sequence == 1);

	/* The next batch fills the same object; a sequence of the batch before is still acked. */
	CHECK(rrc_consumer_next(f.c, 3000, &b2) == RRC_OK && b2 == b1 && b2->first_sequence == 3);
	CHECK(rrc_batch_message(b2, 0)->sequence == 3);
	CHECK(rrc_consumer_ack(f.c, 1) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_ack(&ack1, 2, 5, 2) && is_ack(&ack2, 3, 5, 1));
	return 0;
}

/* After a seek back, a sequence the consumer got before it is acked only once it came again. */
static int test_fake_ack_seek_back(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	fs_capture_t ack = {{0}, 0};
	uint8_t high[256];
	uint8_t low[256];
	uint8_t ok6[RR_NET_SEEK_OK_BYTES];
	const uint64_t gap[2] = {10, 14};
	const uint64_t two[2] = {1, 2};
	size_t high_len = batch(high, sizeof(high), SUB, 5, 10, gap, 2);
	size_t low_len = batch(low, sizeof(low), SUB, 6, 1, two, 2);
	const fs_step_t steps[6] = {SEND(RR_NET_FRAME_BATCH, high, high_len),
	                            EXPECT(RR_NET_FRAME_SEEK, NULL),
	                            SEND(RR_NET_FRAME_SEEK_OK, ok6, sizeof(ok6)),
	                            SEND(RR_NET_FRAME_BATCH, low, low_len),
	                            EXPECT(RR_NET_FRAME_ACK, &ack),
	                            SLEEP(100)};

	CHECK(high_len != 0 && low_len != 0);
	seek_ok_body(ok6, 2, 6, 0);
	CHECK(fake_open(&f, 5, 2, 5000, steps, 6) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->last_sequence == 14);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_SEQUENCE, 1, NULL) == RRC_OK);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->first_sequence == 1);
	CHECK(rrc_consumer_ack(f.c, 12) == RRC_OK);
	CHECK(rrc_consumer_ack(f.c, 2) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_ack(&ack, 3, 6, 2));
	return 0;
}

/* Two batches come before a reply of generation 6: the seek fails and the connection is closed. */
static int seek_after_two(const uint8_t *one, size_t one_len, const uint8_t *two, size_t two_len)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	uint8_t ok[RR_NET_SEEK_OK_BYTES];
	const fs_step_t steps[6] = {UNLISTEN(),
	                            EXPECT(RR_NET_FRAME_SEEK, NULL),
	                            SEND(RR_NET_FRAME_BATCH, one, one_len),
	                            SEND(RR_NET_FRAME_BATCH, two, two_len),
	                            SEND(RR_NET_FRAME_SEEK_OK, ok, sizeof(ok)),
	                            SLEEP(100)};

	seek_ok_body(ok, 2, 6, 0);
	CHECK(fake_open(&f, 5, 2, 5000, steps, 6) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, NULL) == RRC_ERR_PROTOCOL);
	CHECK(rrc_consumer_next(f.c, 0, &b) == RRC_ERR_IO);
	CHECK(fake_close(&f) == 0);
	return 0;
}

/* Replies to a seek that the library must not take. */
static int test_fake_seek_bad(void)
{
	uint8_t current[256];
	uint8_t body[256];
	uint8_t ok[RR_NET_SEEK_OK_BYTES];
	uint8_t err[RR_NET_ERROR_BYTES];
	const uint64_t two[2] = {1, 2};
	size_t len = 0;

	/* A reply for another request, of a generation that is not newer, or of a bad length. */
	seek_ok_body(ok, 3, 6, 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok), RRC_ERR_PROTOCOL, 0) == 0);
	seek_ok_body(ok, 2, 5, 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok), RRC_ERR_PROTOCOL, 0) == 0);
	seek_ok_body(ok, 2, 4, 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok), RRC_ERR_PROTOCOL, 0) == 0);
	seek_ok_body(ok, 2, 6, 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok) - 1u, RRC_ERR_PROTOCOL, 0) == 0);

	/* A batch of the generation of the reply, or of a newer one, came before the reply. */
	len = batch(body, sizeof(body), SUB, 6, 1, two, 2);
	CHECK(len != 0);
	CHECK(seek_gives(body, len, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok), RRC_ERR_PROTOCOL, 0) == 0);
	len = batch(body, sizeof(body), SUB, 7, 1, two, 2);
	CHECK(seek_gives(body, len, RR_NET_FRAME_SEEK_OK, ok, sizeof(ok), RRC_ERR_PROTOCOL, 0) == 0);

	/* The newest of the batches counts, whichever came first. */
	len = batch(body, sizeof(body), SUB, 6, 1, two, 2);

	size_t current_len = batch(current, sizeof(current), SUB, 5, 1, two, 2);

	CHECK(current_len != 0);
	CHECK(seek_after_two(current, current_len, body, len) == 0);
	CHECK(seek_after_two(body, len, current, current_len) == 0);

	/* A batch of another subscription, a cut batch, and frames that a seek never gets. */
	len = batch(body, sizeof(body), SUB + 1u, 5, 1, two, 2);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_BATCH, body, len, RRC_ERR_PROTOCOL, 0) == 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_BATCH, body, 4, RRC_ERR_PROTOCOL, 0) == 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_MESSAGE, body, len, RRC_ERR_PROTOCOL, 0) == 0);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_SUBSCRIBE_OK, body, RR_NET_SUBSCRIBE_OK_BYTES,
	                 RRC_ERR_PROTOCOL, 0) == 0);

	/* An error for another request, and a cut one. */
	error_body(err, 9, RR_NET_ERR_BUSY);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_ERROR, err, sizeof(err), RRC_ERR_PROTOCOL, 0) == 0);
	error_body(err, 2, RR_NET_ERR_BUSY);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_ERROR, err, sizeof(err) - 1u, RRC_ERR_PROTOCOL, 0) == 0);

	/* The server ends the subscription while the seek waits: for good, or with a passing code. */
	error_body(err, 0, RR_NET_ERR_TOPIC_DELETED);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_ERROR, err, sizeof(err), RRC_ERR_ENDED,
	                 RRC_SRV_TOPIC_DELETED) == 0);
	error_body(err, 0, RR_NET_ERR_INTERNAL);
	CHECK(seek_gives(NULL, 0, RR_NET_FRAME_ERROR, err, sizeof(err), RRC_ERR_SERVER,
	                 RRC_SRV_INTERNAL) == 0);
	return 0;
}

/* The waits of a seek: no reply waits out the timeout; a group with no leader answers at once. */
static int test_fake_seek_waits(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	fs_capture_t seek2 = {{0}, 0};
	uint8_t first[256];
	uint8_t ok[RR_NET_SEEK_OK_BYTES];
	uint8_t err[RR_NET_ERROR_BYTES];
	const uint64_t two[2] = {1, 2};
	uint64_t cursor = 99;
	uint64_t start = 0;
	uint64_t spent = 0;
	size_t first_len = batch(first, sizeof(first), SUB, 4, 1, two, 2);
	const fs_step_t silent[12] = {UNLISTEN(),
	                              EXPECT(RR_NET_FRAME_SEEK, NULL),
	                              SEND(RR_NET_FRAME_BATCH, first, first_len),
	                              SLEEP(150),
	                              SEND(RR_NET_FRAME_BATCH, first, first_len),
	                              SLEEP(150),
	                              SEND(RR_NET_FRAME_BATCH, first, first_len),
	                              SLEEP(150),
	                              SEND(RR_NET_FRAME_BATCH, first, first_len),
	                              SLEEP(150),
	                              SEND(RR_NET_FRAME_BATCH, first, first_len),
	                              SLEEP(150)};
	const fs_step_t once[5] = {
	    EXPECT(RR_NET_FRAME_SEEK, NULL), SEND(RR_NET_FRAME_ERROR, err, sizeof(err)),
	    EXPECT(RR_NET_FRAME_SEEK, &seek2), SEND(RR_NET_FRAME_SEEK_OK, ok, sizeof(ok)), SLEEP(100)};

	CHECK(first_len != 0);

	/*
	 * No reply: the seek gives up after the timeout of the connection, counted from its start.
	 * Batches that keep coming do not move the end. The script may stop early, on a closed link.
	 */
	CHECK(fake_open(&f, 5, 2, 300, silent, 12) == 0);
	start = now_ms();
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, &cursor) == RRC_ERR_TIMEOUT);
	spent = now_ms() - start;
	CHECK(spent >= 250u && spent < 900u && cursor == 99);
	CHECK(rrc_consumer_next(f.c, 0, &b) == RRC_ERR_IO);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_LATEST, 0, &cursor) == RRC_ERR_IO);
	rrc_consumer_close(f.c);
	RR_UNUSED(fs_join(&f.fs));

	/* NO_LEADER comes back after one SEEK; the connection stays, and the caller seeks again. */
	error_body(err, 2, RR_NET_ERR_NO_LEADER);
	seek_ok_body(ok, 3, 6, 4);
	CHECK(fake_open(&f, 5, 2, 5000, once, 5) == 0);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_EARLIEST, 0, &cursor) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(f.c) == RRC_SRV_NO_LEADER && cursor == 99);
	CHECK(rrc_consumer_seek(f.c, RRC_SEEK_EARLIEST, 0, &cursor) == RRC_OK && cursor == 4);
	CHECK(fake_close(&f) == 0);
	CHECK(is_seek(&seek2, 3, RR_NET_SEEK_EARLIEST, 0));
	return 0;
}

/*
 * The last frame before a close arrives, although the server sent frames that were never read and
 * writes once more before it reads: a close that resets the connection fails that write, and a
 * server that ends on a failed write never reads the frame.
 */
static int test_fake_close(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	fs_capture_t ack = {{0}, 0};
	uint8_t first[256];
	uint8_t second[256];
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	size_t first_len = batch(first, sizeof(first), SUB, 5, 1, two, 2);
	size_t second_len = batch(second, sizeof(second), SUB, 5, 3, next_two, 2);
	const fs_step_t unread[7] = {SEND(RR_NET_FRAME_BATCH, first, first_len),
	                             SEND(RR_NET_FRAME_BATCH, second, second_len),
	                             SLEEP(500),
	                             SEND(RR_NET_FRAME_BATCH, second, second_len),
	                             SEND(RR_NET_FRAME_BATCH, second, second_len),
	                             EXPECT(RR_NET_FRAME_ACK, &ack),
	                             END()};
	const fs_step_t silent[1] = {SLEEP(2000)};
	uint64_t t0;

	CHECK(first_len != 0 && second_len != 0);
	CHECK(fake_open(&f, 5, 2, 5000, unread, 7) == 0);
	CHECK(rrc_consumer_next(f.c, 3000, &b) == RRC_OK && b->count == 2);
	rr_clock_sleep_ms(150);
	CHECK(rrc_consumer_ack(f.c, b->last_sequence) == RRC_OK);
	CHECK(fake_close(&f) == 0);
	CHECK(is_ack(&ack, 2, 5, 2));

	/* A server that does not end the connection holds a close for a second, or for the timeout. */
	CHECK(fake_open(&f, 5, 2, 5000, silent, 1) == 0);
	t0 = now_ms();
	rrc_consumer_close(f.c);
	CHECK(now_ms() - t0 >= 900 && now_ms() - t0 < 1700);
	CHECK(fs_join(&f.fs) == 0);
	CHECK(fake_open(&f, 5, 2, 300, silent, 1) == 0);
	t0 = now_ms();
	rrc_consumer_close(f.c);
	CHECK(now_ms() - t0 >= 250 && now_ms() - t0 < 800);
	CHECK(fs_join(&f.fs) == 0);
	return 0;
}

/* The reconnect cases: node A is opts->host, node B is in copts->nodes. */

static int fs_go(fs_t *fs, const fs_step_t *steps, size_t count)
{
	return fs_start(fs, FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key", FAKE_ROOT "/ca.crt",
	                steps, count);
}

/* Open on a, with b (when not NULL) as the one more node, after both scripts started. */
static int open_on(const fs_t *a, const fs_t *b, uint32_t timeout_ms, uint32_t start,
                   uint32_t keepalive_ms, rrc_consumer_t **out)
{
	opt_t u = {0};
	rrc_node_addrs_t *nodes = NULL;
	rrc_consumer_options_t *copts = NULL;
	int code = -1;

	if (b != NULL) {
		/* A is listed too: the round dials it once. */
		CHECK(rrc_node_addrs_new(&nodes) == RRC_OK);
		CHECK(rrc_node_addrs_add(nodes, "127.0.0.1", a->port) == RRC_OK);
		CHECK(rrc_node_addrs_add(nodes, "127.0.0.1", b->port) == RRC_OK);
	}

	copts = copts_make(2, start, keepalive_ms, nodes);
	rrc_node_addrs_free(nodes);
	CHECK(copts != NULL);
	fake_opts(&u, a->port, timeout_ms);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, out, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	opts_free(&u);
	return 0;
}

/* A drops after a batch: the same call dials A (refused), then B, which resumes there. */
static int test_fake_reconnect_next_node(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	const rrc_batch_t *b2 = NULL;
	fs_capture_t sub_a = {{0}, 0};
	fs_capture_t sub_b = {{0}, 0};
	fs_capture_t ack_old = {{0}, 0};
	fs_capture_t ack = {{0}, 0};
	rr_net_subscribe_t sub;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	uint8_t on_a[256];
	uint8_t on_b[256];
	uint64_t old = 0;
	const uint64_t two[2] = {1, 2};
	size_t a_len = batch(on_a, sizeof(on_a), SUB, 5, 1, two, 2);
	const uint64_t three[3] = {1, 2, 3};
	size_t b_len = batch(on_b, sizeof(on_b), SUB, 9, 1, three, 3);
	const fs_step_t steps_a[7] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, &sub_a),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)),
	                              SEND(RR_NET_FRAME_BATCH, on_a, a_len),
	                              CLOSE(),
	                              REFUSE(busy, sizeof(busy)),
	                              REFUSE_ALL(busy, sizeof(busy), 400)};
	const fs_step_t steps_b[7] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, &sub_b),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)),
	                              SEND(RR_NET_FRAME_BATCH, on_b, b_len),
	                              EXPECT(RR_NET_FRAME_ACK, &ack_old),
	                              EXPECT(RR_NET_FRAME_ACK, &ack),
	                              SLEEP(100)};

	CHECK(a_len != 0 && b_len != 0);
	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 9, 4);
	error_body(busy, 0, RR_NET_ERR_NO_LEADER);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 7) == 0 && fs_go(&b, steps_b, 7) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_LATEST, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_OK && b1->count == 2);
	old = b1->last_sequence;
	CHECK(rrc_consumer_reconnects(c) == 0);
	/* B grants a larger batch than A did. */
	CHECK(rrc_consumer_next(c, 3000, &b2) == RRC_OK && b2->count == 3 && b2->first_sequence == 1);
	CHECK(rrc_batch_message(b2, 2)->sequence == 3);
	CHECK(rrc_consumer_reconnects(c) == 1 && rrc_consumer_peer_port(c) == b.port);

	/* A sequence of the first connection that came again is acknowledged on the new one. */
	CHECK(rrc_consumer_ack(c, old) == RRC_OK);
	CHECK(rrc_consumer_ack(c, b2->last_sequence) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&a.repeats) == 0);
	CHECK(is_ack(&ack_old, 3, 9, 2) && is_ack(&ack, 4, 9, 3));

	/* The open had LATEST; the reconnect resumes. */
	CHECK(rr_net_subscribe_decode(sub_a.body, sub_a.len, &sub) == RR_OK);
	CHECK(sub.start == RR_NET_START_LATEST);
	CHECK(rr_net_subscribe_decode(sub_b.body, sub_b.len, &sub) == RR_OK);
	CHECK(sub.request_id == 2 && sub.start == RR_NET_START_RESUME && sub.batch_max_messages == 2);
	CHECK(strcmp(sub.name, "app") == 0 && strcmp(sub.topic, "orders") == 0);
	return 0;
}

/*
 * A drops after a batch and B serves the same generation from 3 on: a sequence of the first
 * connection that did not come again is not acknowledged.
 */
static int test_fake_reconnect_range(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *got = NULL;
	fs_capture_t ack = {{0}, 0};
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	uint8_t on_a[256];
	uint8_t on_b[256];
	uint64_t old = 0;
	const uint64_t two[2] = {1, 2};
	const uint64_t next_two[2] = {3, 4};
	size_t a_len = batch(on_a, sizeof(on_a), SUB, 5, 1, two, 2);
	size_t b_len = batch(on_b, sizeof(on_b), SUB, 5, 3, next_two, 2);
	const fs_step_t steps_a[7] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)),
	                              SEND(RR_NET_FRAME_BATCH, on_a, a_len),
	                              CLOSE(),
	                              REFUSE(busy, sizeof(busy)),
	                              REFUSE_ALL(busy, sizeof(busy), 400)};
	const fs_step_t steps_b[6] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)),
	                              SEND(RR_NET_FRAME_BATCH, on_b, b_len),
	                              EXPECT(RR_NET_FRAME_ACK, &ack),
	                              SLEEP(100)};

	CHECK(a_len != 0 && b_len != 0);
	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 5, 2);
	error_body(busy, 0, RR_NET_ERR_NO_LEADER);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 7) == 0 && fs_go(&b, steps_b, 6) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &got) == RRC_OK && got->count == 2);
	old = got->last_sequence;
	CHECK(rrc_consumer_next(c, 3000, &got) == RRC_OK && got->first_sequence == 3);
	CHECK(rrc_consumer_reconnects(c) == 1 && rrc_consumer_peer_port(c) == b.port);
	CHECK(rrc_consumer_ack(c, old) == RRC_OK);
	CHECK(rrc_consumer_ack(c, got->last_sequence) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(is_ack(&ack, 3, 5, 4));
	return 0;
}

/* A node list set and then cleared is not dialed: the round after the drop tries A alone. */
static int test_fake_nodes_cleared(void)
{
	fs_t a;
	opt_t u = {0};
	rrc_consumer_t *c = NULL;
	rrc_consumer_options_t *copts = NULL;
	rrc_node_addrs_t *nodes = NULL;
	const rrc_batch_t *got = NULL;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint16_t elsewhere = rrt_port_reserve();
	int code = -1;
	const fs_step_t steps_a[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)), UNLISTEN(),
	                              CLOSE()};

	sub_ok(ok_a, 1, 5, 2);
	CHECK(rrc_node_addrs_new(&nodes) == RRC_OK);
	CHECK(rrc_node_addrs_add(nodes, "127.0.0.1", elsewhere) == RRC_OK);
	copts = copts_make(2, RRC_START_RESUME, 0, nodes);
	rrc_node_addrs_free(nodes);
	CHECK(copts != NULL && rrc_consumer_options_set_nodes(copts, NULL) == RRC_OK);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps_a, 5) == 0);
	fake_opts(&u, a.port, 1000);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	CHECK(rrc_consumer_next(c, 2000, &got) == RRC_ERR_IO && got == NULL);
	CHECK(rrc_consumer_peer_port(c) == a.port);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	opts_free(&u);
	return 0;
}

/* A reconnect to the same node resumes, also when the open had EARLIEST. */
static int test_fake_reconnect_resume(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	fs_capture_t again = {{0}, 0};
	rr_net_subscribe_t sub;
	uint8_t ok1[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok2[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	const fs_step_t steps[9] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok1, sizeof(ok1)),
	                            CLOSE(),
	                            ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, &again),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok2, sizeof(ok2)),
	                            SEND(RR_NET_FRAME_BATCH, body, len),
	                            SLEEP(100)};

	CHECK(len != 0);
	sub_ok(ok1, 1, 5, 2);
	sub_ok(ok2, 2, 5, 2);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 9) == 0);
	CHECK(open_on(&a, NULL, 5000, RRC_START_EARLIEST, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_OK && b1->count == 2);
	CHECK(rrc_consumer_reconnects(c) == 1);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(rr_net_subscribe_decode(again.body, again.len, &sub) == RR_OK);
	CHECK(sub.start == RR_NET_START_RESUME);
	return 0;
}

/* A pushes STOPPING: the same call moves to B, and A is not dialed, though listed twice. */
static int test_fake_reconnect_skip_stopping(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t stopping[RR_NET_ERROR_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 9, 1, two, 2);
	const fs_step_t steps_a[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)),
	                              SEND(RR_NET_FRAME_ERROR, stopping, sizeof(stopping)),
	                              REFUSE_ALL(stopping, sizeof(stopping), 600)};
	const fs_step_t steps_b[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)),
	                              SEND(RR_NET_FRAME_BATCH, body, len), SLEEP(100)};

	CHECK(len != 0);
	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 9, 2);
	error_body(stopping, 0, RR_NET_ERR_STOPPING);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 5) == 0 && fs_go(&b, steps_b, 5) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_OK && b1->count == 2);
	CHECK(rrc_consumer_peer_port(c) == b.port && rrc_consumer_reconnects(c) == 1);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_STOPPING);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&a.repeats) == 0);
	return 0;
}

/*
 * Every node refuses: one round, each node once, no sleep, the last refusal returned. The next
 * round starts past the last try.
 */
static int test_fake_reconnect_all_refuse(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	const fs_step_t steps_a[6] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                              CLOSE(),
	                              REFUSE(busy, sizeof(busy)),
	                              REFUSE_ALL(busy, sizeof(busy), 500)};
	const fs_step_t steps_b[2] = {REFUSE(busy, sizeof(busy)), REFUSE_ALL(busy, sizeof(busy), 500)};
	uint64_t t0;

	sub_ok(ok, 1, 5, 2);
	error_body(busy, 0, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 6) == 0 && fs_go(&b, steps_b, 2) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_RESUME, 0, &c) == 0);
	t0 = now_ms();

	rrc_status_t rc = rrc_consumer_next(c, 3000, &b1);

	CHECK(rc == RRC_ERR_SERVER && rrc_consumer_server_error(c) == RRC_SRV_BUSY);
	CHECK(rrc_not_taken(rc, rrc_consumer_server_error(c)) == 1);
	CHECK(now_ms() - t0 < 1000 && b1 == NULL && rrc_consumer_reconnects(c) == 0);

	/* B was the last try of that round: the next one starts past it, at A. */
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_ERR_SERVER && rrc_consumer_peer_port(c) == a.port);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&a.repeats) == 1 && atomic_load(&b.repeats) == 0);
	return 0;
}

/* A refuses the subscribe for good: the consumer ends, and B is not dialed. */
static int test_fake_reconnect_ended(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t denied[RR_NET_ERROR_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	const fs_step_t steps_a[8] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                              CLOSE(),
	                              ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_ERROR, denied, sizeof(denied)),
	                              SLEEP(100)};
	const fs_step_t steps_b[1] = {REFUSE_ALL(busy, sizeof(busy), 500)};

	sub_ok(ok, 1, 5, 2);
	error_body(denied, 2, RR_NET_ERR_DENIED);
	error_body(busy, 0, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 8) == 0 && fs_go(&b, steps_b, 1) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_ERR_ENDED);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_DENIED);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_ERR_ENDED);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&b.repeats) == 0);
	return 0;
}

/*
 * The time bounds. A drop after the call's time returns its failure without a dial. A call of 0 on
 * a closed link still makes its first try. No later try starts after the call's time. The round
 * after a failed one starts past the address that failed.
 */
static int test_fake_reconnect_bound(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 256];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	const fs_step_t steps_a[7] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                              RAW(frame, 10),
	                              SLEEP(500),
	                              REFUSE(busy, sizeof(busy)),
	                              REFUSE_ALL(busy, sizeof(busy), 300)};
	const fs_step_t steps_b[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL), SLEEP(250),
	                              CLOSE(), REFUSE_ALL(busy, sizeof(busy), 300)};
	uint64_t t0;

	CHECK(len != 0);
	rr_net_client_frame_build(frame, RR_NET_FRAME_BATCH, body, len);
	sub_ok(ok, 1, 5, 2);
	error_body(busy, 0, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 7) == 0 && fs_go(&b, steps_b, 5) == 0);
	CHECK(open_on(&a, &b, 300, RRC_START_RESUME, 0, &c) == 0);

	/* The frame stops inside its header: the connection timeout cuts it after the call's time. */
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 200, &b1) == RRC_ERR_TIMEOUT);
	CHECK(now_ms() - t0 < 450);

	/* A wait of 0 makes the first try, on A, and no other. */
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_BUSY);

	/* This round starts at B, which takes longer than the call's time: A is not dialed again. */
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 200, &b1) == RRC_ERR_IO);
	CHECK(now_ms() - t0 >= 200 && rrc_consumer_peer_port(c) == b.port);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&a.repeats) == 0 && atomic_load(&b.repeats) == 0);
	return 0;
}

/*
 * A call that starts on a closed link dials, and B drops right after its subscribe: the call
 * returns that failure and makes no second round.
 */
static int test_fake_reconnect_once_per_call(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	const fs_step_t steps_a[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)), CLOSE(),
	                              REFUSE_ALL(busy, sizeof(busy), 800)};
	const fs_step_t steps_b[6] = {REFUSE(busy, sizeof(busy)),
	                              ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)),
	                              CLOSE(),
	                              REFUSE_ALL(busy, sizeof(busy), 800)};

	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 9, 2);
	error_body(busy, 0, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 5) == 0 && fs_go(&b, steps_b, 6) == 0);
	CHECK(open_on(&a, &b, 5000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_ERR_IO);
	CHECK(rrc_consumer_reconnects(c) == 1);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	CHECK(atomic_load(&a.repeats) == 2 && atomic_load(&b.repeats) == 0);
	return 0;
}

/* Wait up to 2 s for the fake server to run at least n steps. */
static int steps_reach(const fs_t *fs, size_t n)
{
	for (int i = 0; i < 200 && atomic_load(&fs->done) < n; i++) {
		rr_clock_sleep_ms(10);
	}

	return atomic_load(&fs->done) >= n ? 0 : 1;
}

/*
 * Calls of 0 make one try each, and each starts past the address that failed: A refuses at once,
 * the next call reaches B. A round after a connection that worked starts at its node again.
 */
static int test_fake_reconnect_moves_on(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b2[RR_NET_SUBSCRIBE_OK_BYTES];
	const fs_step_t steps_a[5] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)), CLOSE(),
	                              UNLISTEN()};
	const fs_step_t steps_b[9] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)),
	                              EXPECT(RR_NET_FRAME_PING, NULL),
	                              CLOSE(),
	                              ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b2, sizeof(ok_b2)),
	                              SLEEP(100)};

	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 9, 2);
	sub_ok(ok_b2, 3, 11, 2);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 5) == 0 && fs_go(&b, steps_b, 9) == 0);
	CHECK(open_on(&a, &b, 1000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(steps_reach(&a, 5) == 0);
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_ERR_IO);
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_ERR_IO);
	CHECK(rrc_consumer_peer_port(c) == a.port && rrc_consumer_reconnects(c) == 0);
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_OK && b1->count == 0);
	CHECK(rrc_consumer_peer_port(c) == b.port && rrc_consumer_reconnects(c) == 1);

	/* B drops after the PING: the round starts at B, not past A's failure. */
	CHECK(rrc_consumer_ping(c) == RRC_OK);
	CHECK(steps_reach(&b, 5) == 0);
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_ERR_IO);
	CHECK(rrc_consumer_next(c, 0, &b1) == RRC_OK && b1->count == 0);
	CHECK(rrc_consumer_peer_port(c) == b.port && rrc_consumer_reconnects(c) == 2);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	return 0;
}

/*
 * A hangs (it takes the connection and runs no TLS): the try uses the call's time, and the next
 * call starts at B instead of waiting on A again.
 */
static int test_fake_reconnect_passes_hung_node(void)
{
	fs_t a;
	fs_t b;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok_a[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok_b[RR_NET_SUBSCRIBE_OK_BYTES];
	const fs_step_t steps_a[6] = {ACCEPT(),
	                              EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_a, sizeof(ok_a)),
	                              CLOSE(),
	                              SLEEP(1000),
	                              UNLISTEN()};
	const fs_step_t steps_b[4] = {ACCEPT(), EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                              SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok_b, sizeof(ok_b)), SLEEP(500)};
	uint64_t t0;

	sub_ok(ok_a, 1, 5, 2);
	sub_ok(ok_b, 2, 9, 2);
	CHECK(fs_listen(&a) == 0 && fs_listen(&b) == 0);
	CHECK(fs_go(&a, steps_a, 6) == 0 && fs_go(&b, steps_b, 4) == 0);
	CHECK(open_on(&a, &b, 300, RRC_START_RESUME, 0, &c) == 0);
	CHECK(steps_reach(&a, 4) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 200, &b1) == RRC_ERR_TIMEOUT);
	CHECK(now_ms() - t0 >= 250 && rrc_consumer_reconnects(c) == 0);
	CHECK(rrc_consumer_next(c, 200, &b1) == RRC_OK && b1->count == 0);
	CHECK(rrc_consumer_peer_port(c) == b.port && rrc_consumer_reconnects(c) == 1);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0 && fs_join(&b) == 0);
	return 0;
}

/*
 * A silent server gets a PING after keepalive_ms and not before, also across calls. Its PONG counts
 * as a frame: the link is not dead 3 x keepalive_ms after the subscribe.
 */
static int test_fake_keepalive_ping(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	fs_capture_t ping = {{0}, 0};
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t pong[RR_NET_PING_BYTES];
	uint64_t token = 0;
	const fs_step_t steps[6] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                            EXPECT(RR_NET_FRAME_PING, &ping),
	                            SEND(RR_NET_FRAME_PONG, pong, sizeof(pong)),
	                            SLEEP(1400)};

	sub_ok(ok, 1, 5, 2);
	rr_net_ping_encode(1, pong);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 6) == 0);
	CHECK(open_on(&a, NULL, 1000, RRC_START_RESUME, 400, &c) == 0);
	CHECK(rrc_consumer_next(c, 200, &b1) == RRC_OK && b1->count == 0);
	CHECK(rrc_consumer_next(c, 100, &b1) == RRC_OK && b1->count == 0);
	rr_clock_sleep_ms(30);
	CHECK(atomic_load(&a.done) == 3);
	CHECK(rrc_consumer_next(c, 400, &b1) == RRC_OK && b1->count == 0);
	CHECK(steps_reach(&a, 5) == 0);
	CHECK(rrc_consumer_next(c, 700, &b1) == RRC_OK && b1->count == 0);
	CHECK(rrc_consumer_reconnects(c) == 0);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(rr_net_ping_decode(ping.body, ping.len, &token) == RR_OK && token == 1);
	return 0;
}

/*
 * A server that reads the PINGs and answers nothing is dead after 3 x keepalive_ms. With time left
 * the call reconnects: here the dial times out, and next time it works.
 */
static int test_fake_keepalive_dead(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ok2[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	const fs_step_t silent[6] = {ACCEPT(),
	                             EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                             SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             SLEEP(1200)};
	const fs_step_t moves[10] = {ACCEPT(),
	                             EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                             SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             SLEEP(400),
	                             ACCEPT(),
	                             EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                             SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok2, sizeof(ok2)),
	                             SEND(RR_NET_FRAME_BATCH, body, len)};
	uint64_t t0;
	uint64_t spent;

	CHECK(len != 0);
	sub_ok(ok, 1, 5, 2);
	sub_ok(ok2, 2, 5, 2);

	/* Dead at 600 ms; the dial reaches a server that does not answer: the TLS timeout ends it. */
	CHECK(fs_listen(&a) == 0 && fs_go(&a, silent, 6) == 0);
	CHECK(open_on(&a, NULL, 300, RRC_START_RESUME, 200, &c) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 5000, &b1) == RRC_ERR_TIMEOUT);
	spent = now_ms() - t0;
	CHECK(spent >= 550 && spent < 1500);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);

	CHECK(fs_listen(&a) == 0 && fs_go(&a, moves, 10) == 0);
	CHECK(open_on(&a, NULL, 5000, RRC_START_RESUME, 200, &c) == 0);
	t0 = now_ms();
	CHECK(rrc_consumer_next(c, 5000, &b1) == RRC_OK && b1->count == 2);
	CHECK(now_ms() - t0 >= 550 && rrc_consumer_reconnects(c) == 1);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	return 0;
}

/*
 * A caller that polls with timeout 0 and was away for more than 3 x keepalive_ms finds the PONG to
 * its PING unread: the link is alive. A pause below that is the control.
 */
static int test_fake_keepalive_late_pong(void)
{
	const uint32_t pause_ms[2] = {200, 1100};

	for (size_t i = 0; i < 2; i++) {
		fs_t a;
		rrc_consumer_t *c = NULL;
		const rrc_batch_t *b = NULL;
		uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
		uint8_t pong[RR_NET_PING_BYTES];
		const fs_step_t steps[7] = {ACCEPT(),
		                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
		                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
		                            EXPECT(RR_NET_FRAME_PING, NULL),
		                            SLEEP(50),
		                            SEND(RR_NET_FRAME_PONG, pong, sizeof(pong)),
		                            SLEEP(3000)};

		sub_ok(ok, 1, 5, 2);
		rr_net_ping_encode(1, pong);
		CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 7) == 0);
		CHECK(open_on(&a, NULL, 1000, RRC_START_RESUME, 300, &c) == 0);

		/* The PING goes out, and the call returns before its PONG. */
		rr_clock_sleep_ms(350);
		CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
		CHECK(steps_reach(&a, 6) == 0);
		rr_clock_sleep_ms(pause_ms[i]);

		rrc_status_t st = rrc_consumer_next(c, 0, &b);

		fprintf(stderr, "next after a pause of %u ms: %s\n", (unsigned) pause_ms[i],
		        rrc_strerror(st));
		CHECK(st == RRC_OK && b->count == 0);
		CHECK(rrc_consumer_reconnects(c) == 0);
		rrc_consumer_close(c);
		CHECK(fs_join(&a) == 0);
	}

	return 0;
}

/*
 * After the late PONG the delivered range stands: the acknowledgment of a sequence from before the
 * pause is sent, on the same connection.
 */
static int test_fake_keepalive_late_pong_ack(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	fs_capture_t ack = {{0}, 0};
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t pong[RR_NET_PING_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	const fs_step_t steps[9] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                            SEND(RR_NET_FRAME_BATCH, body, len),
	                            EXPECT(RR_NET_FRAME_PING, NULL),
	                            SLEEP(50),
	                            SEND(RR_NET_FRAME_PONG, pong, sizeof(pong)),
	                            EXPECT(RR_NET_FRAME_ACK, &ack),
	                            SLEEP(100)};
	uint64_t old;

	CHECK(len != 0);
	sub_ok(ok, 1, 5, 2);
	rr_net_ping_encode(1, pong);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 9) == 0);
	CHECK(open_on(&a, NULL, 1000, RRC_START_RESUME, 300, &c) == 0);
	CHECK(rrc_consumer_next(c, 3000, &b) == RRC_OK && b->count == 2);
	old = b->last_sequence;
	rr_clock_sleep_ms(350);
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
	CHECK(steps_reach(&a, 7) == 0);
	rr_clock_sleep_ms(1100);

	/* With time left, a link taken for dead would be replaced within the call. */
	CHECK(rrc_consumer_next(c, 100, &b) == RRC_OK && b->count == 0);
	CHECK(rrc_consumer_reconnects(c) == 0);
	CHECK(rrc_consumer_ack(c, old) == RRC_OK);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(is_ack(&ack, 2, 5, 2));
	return 0;
}

/* The late PONG does not end a call that has time left: a batch within that time is returned. */
static int test_fake_keepalive_late_pong_wait(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t pong[RR_NET_PING_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	const fs_step_t steps[9] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                            EXPECT(RR_NET_FRAME_PING, NULL),
	                            SLEEP(50),
	                            SEND(RR_NET_FRAME_PONG, pong, sizeof(pong)),
	                            SLEEP(1500),
	                            SEND(RR_NET_FRAME_BATCH, body, len),
	                            SLEEP(500)};

	CHECK(len != 0);
	sub_ok(ok, 1, 5, 2);
	rr_net_ping_encode(1, pong);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 9) == 0);
	CHECK(open_on(&a, NULL, 1000, RRC_START_RESUME, 300, &c) == 0);
	rr_clock_sleep_ms(350);
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
	CHECK(steps_reach(&a, 6) == 0);
	rr_clock_sleep_ms(1100);
	CHECK(rrc_consumer_next(c, 5000, &b) == RRC_OK && b->count == 2);
	CHECK(rrc_consumer_reconnects(c) == 0);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	return 0;
}

/* A PING of the server that waits unread after the pause is a frame too, and it is answered. */
static int test_fake_keepalive_late_ping(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b = NULL;
	fs_capture_t answer = {{0}, 0};
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t ping[RR_NET_PING_BYTES];
	uint64_t token = 0;
	const fs_step_t steps[8] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                            EXPECT(RR_NET_FRAME_PING, NULL),
	                            SLEEP(50),
	                            SEND(RR_NET_FRAME_PING, ping, sizeof(ping)),
	                            EXPECT(RR_NET_FRAME_PONG, &answer),
	                            SLEEP(100)};

	sub_ok(ok, 1, 5, 2);
	rr_net_ping_encode(9, ping);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 8) == 0);
	CHECK(open_on(&a, NULL, 1000, RRC_START_RESUME, 300, &c) == 0);
	rr_clock_sleep_ms(350);
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
	CHECK(steps_reach(&a, 6) == 0);
	rr_clock_sleep_ms(1100);
	CHECK(rrc_consumer_next(c, 0, &b) == RRC_OK && b->count == 0);
	CHECK(rrc_consumer_reconnects(c) == 0);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(rr_net_ping_decode(answer.body, answer.len, &token) == RR_OK && token == 9);
	return 0;
}

/*
 * An SSL error that the caller left on this thread does not turn the timeout of a reconnect's TLS
 * handshake, on the context of the first connection, into a TLS error.
 */
static int test_fake_stale_error_reconnect(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	const fs_step_t silent[6] = {ACCEPT(),
	                             EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                             SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             EXPECT(RR_NET_FRAME_PING, NULL),
	                             SLEEP(2000)};

	sub_ok(ok, 1, 5, 2);

	/* The listener takes each dial, and nobody answers its TLS: the first call ends dead. */
	CHECK(fs_listen(&a) == 0 && fs_go(&a, silent, 6) == 0);
	CHECK(open_on(&a, NULL, 300, RRC_START_RESUME, 200, &c) == 0);
	CHECK(rrc_consumer_next(c, 5000, &b1) == RRC_ERR_TIMEOUT);

	/* The next call starts with the dial. */
	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);

	rrc_status_t st = rrc_consumer_next(c, 5000, &b1);

	ERR_clear_error();
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(st == RRC_ERR_TIMEOUT);
	return 0;
}

/* A stale SSL error does not turn a read timeout with no write before it into RRC_ERR_IO. */
static int test_fake_stale_error_cut_frame(void)
{
	fake_t f;
	const rrc_batch_t *b = NULL;
	uint8_t body[256];
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + 256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);

	CHECK(len != 0);
	rr_net_client_frame_build(frame, RR_NET_FRAME_BATCH, body, len);

	const fs_step_t cut_body[3] = {UNLISTEN(), RAW(frame, RR_NET_FRAME_HEADER_BYTES + len / 2u),
	                               SLEEP(1500)};

	CHECK(fake_open(&f, 5, 2, 300, cut_body, 3) == 0);
	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);

	rrc_status_t st = rrc_consumer_next(f.c, 200, &b);

	ERR_clear_error();
	CHECK(fake_close(&f) == 0);
	CHECK(st == RRC_ERR_TIMEOUT && b == NULL);
	return 0;
}

/* rrc_consumer_ping writes a PING; on a closed link it, ack and seek give RRC_ERR_IO, no dial. */
static int test_fake_ping(void)
{
	fs_t a;
	rrc_consumer_t *c = NULL;
	const rrc_batch_t *b1 = NULL;
	const rrc_batch_t *b2 = NULL;
	uint64_t old = 0;
	fs_capture_t ping = {{0}, 0};
	uint8_t ok[RR_NET_SUBSCRIBE_OK_BYTES];
	uint8_t busy[RR_NET_ERROR_BYTES];
	uint8_t body[256];
	const uint64_t two[2] = {1, 2};
	size_t len = batch(body, sizeof(body), SUB, 5, 1, two, 2);
	uint64_t token = 0;
	const fs_step_t steps[7] = {ACCEPT(),
	                            EXPECT(RR_NET_FRAME_SUBSCRIBE, NULL),
	                            SEND(RR_NET_FRAME_SUBSCRIBE_OK, ok, sizeof(ok)),
	                            EXPECT(RR_NET_FRAME_PING, &ping),
	                            SEND(RR_NET_FRAME_BATCH, body, len),
	                            CLOSE(),
	                            REFUSE_ALL(busy, sizeof(busy), 500)};

	CHECK(len != 0);
	sub_ok(ok, 1, 5, 2);
	error_body(busy, 0, RR_NET_ERR_BUSY);
	CHECK(fs_listen(&a) == 0 && fs_go(&a, steps, 7) == 0);
	CHECK(open_on(&a, NULL, 5000, RRC_START_RESUME, 0, &c) == 0);
	CHECK(rrc_consumer_ping(NULL) == RRC_ERR_ARG);
	CHECK(rrc_consumer_ping(c) == RRC_OK);
	CHECK(rrc_consumer_next(c, 3000, &b1) == RRC_OK && b1->count == 2);
	old = b1->last_sequence;
	CHECK(rrc_consumer_next(c, 3000, &b2) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(c) == RRC_SRV_BUSY);
	CHECK(rrc_consumer_ping(c) == RRC_ERR_IO);
	CHECK(rrc_consumer_ack(c, old) == RRC_ERR_IO);
	CHECK(rrc_consumer_seek(c, RRC_SEEK_LATEST, 0, NULL) == RRC_ERR_IO);
	rrc_consumer_close(c);
	CHECK(fs_join(&a) == 0);
	CHECK(atomic_load(&a.repeats) == 1);
	CHECK(rr_net_ping_decode(ping.body, ping.len, &token) == RR_OK && token == 1);
	return 0;
}

/* Each option is checked by its setter, which keeps the old value; no server listens here. */
static int test_open_args(void)
{
	opt_t u = {0};
	rrc_consumer_t *c = NULL;
	rrc_consumer_options_t *copts = NULL;
	rrc_node_addrs_t *nodes = NULL;
	rrc_node_addrs_t *none = NULL;
	char long_host[RRC_NODE_HOST_MAX + 2];
	int code = -1;

	rrc_consumer_options_free(NULL);
	CHECK(rrc_consumer_options_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_batch_max_messages(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_batch_max_bytes(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_start(NULL, RRC_START_LATEST) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_keepalive_ms(NULL, 0) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_nodes(NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_new(&copts) == RRC_OK && copts != NULL);

	CHECK(rrc_consumer_options_set_batch_max_messages(copts, RRC_BATCH_MESSAGES_MAX) == RRC_OK);
	CHECK(rrc_consumer_options_set_batch_max_messages(copts, RRC_BATCH_MESSAGES_MAX + 1u) ==
	      RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_batch_max_messages(copts, 0) == RRC_OK);
	CHECK(rrc_consumer_options_set_batch_max_bytes(copts, UINT32_MAX) == RRC_OK);
	CHECK(rrc_consumer_options_set_start(copts, RRC_START_LATEST) == RRC_OK);
	CHECK(rrc_consumer_options_set_start(copts, RRC_START_LATEST + 1u) == RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_start(copts, RRC_START_RESUME) == RRC_OK);

	/* The keepalive: 0 or 100 ms to one hour. */
	CHECK(rrc_consumer_options_set_keepalive_ms(copts, RRC_CONSUMER_KEEPALIVE_MIN_MS - 1u) ==
	      RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_keepalive_ms(copts, RRC_CONSUMER_KEEPALIVE_MAX_MS + 1u) ==
	      RRC_ERR_ARG);
	CHECK(rrc_consumer_options_set_keepalive_ms(copts, RRC_CONSUMER_KEEPALIVE_MIN_MS) == RRC_OK);
	CHECK(rrc_consumer_options_set_keepalive_ms(copts, RRC_CONSUMER_KEEPALIVE_MAX_MS) == RRC_OK);
	CHECK(rrc_consumer_options_set_keepalive_ms(copts, 0) == RRC_OK);

	/* No list, an empty one and a full one; rrc_node_addrs_add keeps a bad node out. */
	CHECK(rrc_node_addrs_new(&nodes) == RRC_OK);
	CHECK(rrc_node_addrs_new(&none) == RRC_OK);

	for (size_t i = 0; i < RRC_CONSUMER_NODES_MAX; i++) {
		CHECK(rrc_node_addrs_add(nodes, "127.0.0.1", (uint16_t) (1000u + i)) == RRC_OK);
	}

	fake_opts(&u, rrt_port_reserve(), 1000);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_IO);
	CHECK(rrc_consumer_options_set_nodes(copts, none) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_IO);
	CHECK(rrc_consumer_options_set_nodes(copts, nodes) == RRC_OK);
	rrc_node_addrs_free(none);
	rrc_node_addrs_free(nodes);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_IO);
	CHECK(rrc_consumer_options_set_nodes(copts, NULL) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_IO);

	/* A consumer must follow the server to the node that serves it: max_redirects 0 is refused. */
	CHECK(rrc_options_set_max_redirects(u.o, 0) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_ARG && c == NULL);
	CHECK(rrc_options_set_max_redirects(u.o, 1) == RRC_OK);
	CHECK(rrc_consumer_open(u.o, "orders", "app", copts, &c, &code) == RRC_ERR_IO);

	/* The node of opts is kept for a reconnect: up to the DNS limit. */
	memset(long_host, 'h', sizeof(long_host) - 1u);
	long_host[sizeof(long_host) - 1u] = '\0';
	CHECK(rrc_options_set_node(u.o, long_host, 1) == RRC_ERR_ARG);
	CHECK(c == NULL);
	rrc_consumer_options_free(copts);
	opts_free(&u);
	return 0;
}

/* The node that serves a consumer stops: next moves to another node, and what was not acked. */
static int test_cluster_stop_serving_node(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	rrc_node_addrs_t *nodes = NULL;
	rrc_consumer_options_t *copts = NULL;
	const rrc_batch_t *b = NULL;
	int code = 0;
	int served = -1;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_move") == 0);
	cluster_opts(&u, tc_ports[0], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 4; n++) {
		CHECK(publish_n(pub, "ct_move", n, 0xD1) == 0);
	}

	rrc_close(pub);
	CHECK(rrc_node_addrs_new(&nodes) == RRC_OK);

	for (int i = 0; i < TC_NODES; i++) {
		CHECK(rrc_node_addrs_add(nodes, "127.0.0.1", tc_ports[i]) == RRC_OK);
	}

	copts = copts_make(0, RRC_START_RESUME, 0, nodes);
	rrc_node_addrs_free(nodes);
	CHECK(copts != NULL);
	CHECK(open_settled(u.o, "ct_move", "app", copts, &c, &code) == RRC_OK);
	rrc_consumer_options_free(copts);
	CHECK(read_range(c, 1, 4, 0xD1) == 0);

	for (int i = 0; i < TC_NODES; i++) {
		served = tc_ports[i] == rrc_consumer_peer_port(c) ? i : served;
	}

	CHECK(served >= 0);
	tc_stop_node(served);

	/* The caller owns the backoff: the round returns at once while the group elects. */
	uint64_t end = now_ms() + 20000u;
	rrc_status_t rc = RRC_OK;

	do {
		CHECK(now_ms() < end);
		rc = rrc_consumer_next(c, 1000, &b);

		if (rc != RRC_OK) {
			CHECK(rrc_not_taken(rc, rrc_consumer_server_error(c)) || rc == RRC_ERR_IO ||
			      rc == RRC_ERR_TIMEOUT || rc == RRC_ERR_REDIRECTS);
			rr_clock_sleep_ms(50);
		}
	} while (rc != RRC_OK || b->count == 0);

	CHECK(b->first_sequence == 1 && is_message_n(rrc_batch_message(b, 0), 1, 0xD1));
	CHECK(rrc_consumer_reconnects(c) >= 1);
	CHECK(rrc_consumer_peer_port(c) != tc_ports[served]);

	if (b->last_sequence < 4) {
		CHECK(read_range(c, (uint32_t) b->last_sequence + 1u, 4, 0xD1) == 0);
	}

	rrc_consumer_close(c);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* The three nodes of the cluster, for copts->nodes. */
/* Every node of the cluster, NULL when the list does not build. */
static rrc_node_addrs_t *all_nodes(void)
{
	rrc_node_addrs_t *nodes = NULL;
	rrc_status_t st = rrc_node_addrs_new(&nodes);

	for (int i = 0; st == RRC_OK && i < TC_NODES; i++) {
		st = rrc_node_addrs_add(nodes, "127.0.0.1", tc_ports[i]);
	}

	if (st != RRC_OK) {
		rrc_node_addrs_free(nodes);
		return NULL;
	}

	return nodes;
}

/* The leader of the data group and the two other nodes. */
static int leader_and_followers(int *leader, int *f1, int *f2)
{
	uint64_t end = now_ms() + 20000u;

	while ((*leader = tc_leader()) < 0) {
		CHECK(now_ms() < end);
		rr_clock_sleep_ms(50);
	}

	*f1 = (*leader + 1) % TC_NODES;
	*f2 = (*leader + 2) % TC_NODES;
	return 0;
}

/* Open a consumer that the given node serves: a node that leads sends it elsewhere. */
static int open_served_by(int node, const char *topic, const char *name,
                          const rrc_consumer_options_t *copts, rrc_consumer_t **out)
{
	opt_t u = {0};
	int code = 0;

	cluster_opts(&u, tc_ports[node], "user");

	for (int attempt = 0; attempt < 100; attempt++) {
		CHECK(open_settled(u.o, topic, name, copts, out, &code) == RRC_OK);

		if (rrc_consumer_peer_port(*out) == tc_ports[node]) {
			opts_free(&u);
			return 0;
		}

		rrc_consumer_close(*out);
		*out = NULL;
		rr_clock_sleep_ms(100);
	}

	opts_free(&u);
	return 1;
}

/* Wait for the first batch of a standby that takes over. */
static int first_batch(rrc_consumer_t *c, uint32_t wait_ms, const rrc_batch_t **b)
{
	uint64_t end = now_ms() + wait_ms;

	do {
		CHECK(now_ms() < end);
		CHECK(rrc_consumer_next(c, 1000, b) == RRC_OK);
	} while ((*b)->count == 0);

	return 0;
}

/* A, the active consumer on f1, read 1 to 6 and just acked 4; B of one name stands by on f2. */
static int standby_setup(const char *topic, uint8_t tag, int *f1, int *f2, rrc_consumer_t **a,
                         rrc_consumer_t **b)
{
	rrc_node_addrs_t *nodes = NULL;
	rrc_consumer_options_t *copts = NULL;
	opt_t adm = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	uint64_t keep = 0;
	const rrc_batch_t *none = NULL;
	int leader = -1;

	cluster_opts(&adm, tc_ports[0], "admin");
	CHECK(rrc_connect(adm.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, topic) == 0);
	rrc_close(admin);
	cluster_opts(&u, tc_ports[0], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 6; n++) {
		CHECK(publish_n(pub, topic, n, tag) == 0);
	}

	rrc_close(pub);
	nodes = all_nodes();
	CHECK(nodes != NULL);
	copts = copts_make(2, RRC_START_RESUME, 0, nodes);
	rrc_node_addrs_free(nodes);
	CHECK(copts != NULL);
	CHECK(leader_and_followers(&leader, f1, f2) == 0);
	CHECK(open_served_by(*f1, topic, "app", copts, a) == 0);
	CHECK(read_keep(*a, 1, 4, tag, &keep) == 0);
	CHECK(open_served_by(*f2, topic, "app", copts, b) == 0);
	rrc_consumer_options_free(copts);

	/* The standby gets nothing while A holds the stream. */
	for (uint64_t end = now_ms() + 500u; now_ms() < end;) {
		CHECK(rrc_consumer_next(*b, 100, &none) == RRC_OK && none->count == 0);
	}

	/* The ack comes last, so that no periodic cursor flush has sent it before a close. */
	CHECK(read_range(*a, 5, 6, tag) == 0);
	CHECK(keep == 4 && rrc_consumer_ack(*a, keep) == RRC_OK);
	opts_free(&adm);
	opts_free(&u);
	return 0;
}

/* B continues where A stood: 5 and 6, which A had but did not ack, then new messages. */
static int standby_continues(rrc_consumer_t *b, const rrc_batch_t *first, const char *topic,
                             uint8_t tag)
{
	opt_t u = {0};
	rrc_conn_t *pub = NULL;
	int leader = -1;
	int f1 = -1;
	int f2 = -1;

	CHECK(first->first_sequence == 5 && is_message_n(rrc_batch_message(first, 0), 5, tag));

	for (size_t i = 0; i < first->count; i++) {
		CHECK(!rrc_batch_message(first, i)->redelivered);
	}

	if (first->last_sequence < 6) {
		CHECK(read_range(b, 6, 6, tag) == 0);
	}

	CHECK(leader_and_followers(&leader, &f1, &f2) == 0);
	cluster_opts(&u, tc_ports[leader], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 7; n <= 8; n++) {
		CHECK(publish_n(pub, topic, n, tag) == 0);
	}

	rrc_close(pub);
	CHECK(read_range(b, 7, 8, tag) == 0);
	CHECK(rrc_consumer_reconnects(b) == 0);
	opts_free(&u);
	return 0;
}

/* Two consumers of one name: the standby cannot seek, and takes over when the active one closes. */
static int test_cluster_standby_close(void)
{
	rrc_consumer_t *a = NULL;
	rrc_consumer_t *b = NULL;
	const rrc_batch_t *first = NULL;
	int f1 = -1;
	int f2 = -1;

	CHECK(start_cluster() == 0);
	CHECK(standby_setup("ct_standby", 0xE2, &f1, &f2, &a, &b) == 0);

	/* A seek from the standby is refused, moves nothing and keeps its connection. */
	CHECK(rrc_consumer_seek(b, RRC_SEEK_EARLIEST, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_consumer_server_error(b) == RRC_SRV_STANDBY);
	CHECK(!rrc_not_taken(RRC_ERR_SERVER, RRC_SRV_STANDBY));
	rrc_consumer_close(a);
	CHECK(first_batch(b, 15000u, &first) == 0);
	CHECK(standby_continues(b, first, "ct_standby", 0xE2) == 0);
	rrc_consumer_close(b);
	return 0;
}

#ifdef RR_TEST_HOOKS
/* The server defaults of [consume] owner_timeout and ack_flush_interval (conf/rr.conf). */
#define OWNER_TIMEOUT_MS 5000u
#define ACK_FLUSH_MS 200u

/* Wait until the leader of the data group stored a cursor at or past value. */
static int wait_cursor(uint64_t value)
{
	uint64_t end = now_ms() + 10000u;

	for (;;) {
		rr_server_test_group_t t;
		int leader = tc_leader();

		if (leader >= 0 &&
		    rr_server_test_probe(tc_srv[leader], RR_GROUP_DEFAULT_ID, &t, 1000) == RR_OK &&
		    t.leader && t.cursor_max >= value) {
			return 0;
		}

		CHECK(now_ms() < end);
		rr_clock_sleep_ms(20);
	}
}

/* Two consumers of one name: the standby takes over after owner_timeout when A's node is cut. */
static int test_cluster_standby_cut(void)
{
	rrc_consumer_t *a = NULL;
	rrc_consumer_t *b = NULL;
	const rrc_batch_t *first = NULL;
	const rrc_batch_t *late = NULL;
	int f1 = -1;
	int f2 = -1;

	CHECK(start_cluster() == 0);
	CHECK(standby_setup("ct_standby", 0xE3, &f1, &f2, &a, &b) == 0);
	CHECK(wait_cursor(4) == 0);
	CHECK(tc_leader() != f1);
	rr_server_test_cut_group(tc_srv[f1], RR_GROUP_DEFAULT_ID, true);

	uint64_t t0 = now_ms();
	int rc = first_batch(b, 30000u, &first);
	uint64_t took = now_ms() - t0;

	if (rc == 0 && took < OWNER_TIMEOUT_MS - ACK_FLUSH_MS) {
		fprintf(stderr, "standby cut: B took over %llu ms after the cut\n",
		        (unsigned long long) took);
		rc = 1;
	}

	rc = rc != 0 ? rc : standby_continues(b, first, "ct_standby", 0xE3);

	/* The cut node delivers nothing new to A. */
	if (rc == 0 && rrc_consumer_next(a, 500, &late) == RRC_OK && late->count > 0) {
		fprintf(stderr, "standby cut: A got %llu to %llu\n",
		        (unsigned long long) late->first_sequence,
		        (unsigned long long) late->last_sequence);
		rc = late->last_sequence >= 7 ? 1 : 0;
	}

	rr_server_test_cut_group(tc_srv[f1], RR_GROUP_DEFAULT_ID, false);
	rrc_consumer_close(a);
	rrc_consumer_close(b);
	return rc;
}

typedef struct transfer_read {
	uint64_t highest;      /* the last sequence read */
	uint64_t acked;        /* the last sequence acked */
	uint64_t stored;       /* the last sequence the leader is known to store */
	int reconnects_at_ack; /* rrc_consumer_reconnects when acked was sent */
} transfer_read_t;

/*
 * One next. Nothing read is skipped; nothing acked comes again, except, after a reconnect, what
 * the leader did not store yet. *got is 1 when b holds messages.
 */
static int transfer_next(rrc_consumer_t *c, transfer_read_t *r, uint8_t tag,
                         const rrc_batch_t **out, int *got)
{
	rrc_status_t rc = rrc_consumer_next(c, 500, out);
	const rrc_batch_t *b = *out;

	*got = 0;

	if (rc != RRC_OK) {
		CHECK(rrc_not_taken(rc, rrc_consumer_server_error(c)) || rc == RRC_ERR_IO ||
		      rc == RRC_ERR_TIMEOUT || rc == RRC_ERR_REDIRECTS);
		rr_clock_sleep_ms(50);
		return 0;
	}

	if (b->count == 0) {
		return 0;
	}

	uint64_t floor = rrc_consumer_reconnects(c) == r->reconnects_at_ack ? r->acked : r->stored;

	if (b->first_sequence > r->highest + 1u || b->first_sequence <= floor) {
		fprintf(stderr, "leader transfer: batch %llu to %llu after %llu read, %llu acked\n",
		        (unsigned long long) b->first_sequence, (unsigned long long) b->last_sequence,
		        (unsigned long long) r->highest, (unsigned long long) floor);
		return 1;
	}

	for (size_t i = 0; i < b->count; i++) {
		CHECK(is_message_n(rrc_batch_message(b, i), (uint32_t) (b->first_sequence + i), tag));
	}

	r->highest = b->last_sequence > r->highest ? b->last_sequence : r->highest;
	*got = 1;
	return 0;
}

/* Ack a batch read while the consumer had made reconnects reconnects. */
static int transfer_ack(rrc_consumer_t *c, transfer_read_t *r, const rrc_batch_t *b, int reconnects)
{
	rrc_status_t rc = rrc_consumer_ack(c, b->last_sequence);

	CHECK(rc == RRC_OK || rc == RRC_ERR_IO);

	/* After a reconnect an ack of a batch read before it may send nothing. */
	if (rc == RRC_OK && rrc_consumer_reconnects(c) == reconnects) {
		r->acked = b->last_sequence;
		r->reconnects_at_ack = reconnects;
	}

	return 0;
}

static int transfer_step(rrc_consumer_t *c, transfer_read_t *r, uint8_t tag)
{
	const rrc_batch_t *b = NULL;
	int got = 0;

	CHECK(transfer_next(c, r, tag, &b, &got) == 0);
	return got ? transfer_ack(c, r, b, rrc_consumer_reconnects(c)) : 0;
}

static int transfer_read_to(rrc_consumer_t *c, transfer_read_t *r, uint64_t last, uint8_t tag)
{
	uint64_t end = now_ms() + 20000u;

	while (r->highest < last) {
		CHECK(now_ms() < end);
		CHECK(transfer_step(c, r, tag) == 0);
	}

	return 0;
}

/*
 * Publish first to last, and move the data group leader to node to while the consumer reads them:
 * a batch read before the transfer starts is acked after it started, and the reads go on while
 * the group elects.
 */
static int transfer_under(rrc_conn_t *admin, rrc_conn_t *pub, int to, rrc_consumer_t *c,
                          transfer_read_t *r, uint32_t first, uint32_t last, uint8_t tag)
{
	uint64_t end = now_ms() + 20000u;
	const rrc_batch_t *held = NULL;
	int got = 0;
	rrc_status_t rc;

	for (uint32_t n = first; n <= last; n++) {
		CHECK(publish_n(pub, "ct_transfer", n, tag) == 0);
	}

	CHECK(wait_cursor(r->acked) == 0);
	r->stored = r->acked;

	while (!got) {
		CHECK(now_ms() < end);
		CHECK(transfer_next(c, r, tag, &held, &got) == 0);
	}

	int reconnects = rrc_consumer_reconnects(c);

	do {
		CHECK(now_ms() < end);
		rc = rrc_leader_transfer(admin, RRC_GROUP_DEFAULT_NAME, "127.0.0.1", tc_ports[to], NULL);

		if (rc != RRC_OK) {
			int code = rrc_last_server_error(admin);

			CHECK(rc == RRC_ERR_SERVER && (code == RRC_SRV_BUSY || code == RRC_SRV_NO_LEADER ||
			                               code == RRC_SRV_NOT_CAUGHT_UP));
			rr_clock_sleep_ms(50);
		}
	} while (rc != RRC_OK);

	CHECK(transfer_ack(c, r, held, reconnects) == 0);

	while (tc_leader() != to) {
		CHECK(now_ms() < end);
		CHECK(transfer_step(c, r, tag) == 0);
	}

	return transfer_read_to(c, r, last, tag);
}

/* The data group leader moves twice under a consumer: nothing is lost, nothing acked repeats. */
static int test_cluster_leader_transfer(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	rrc_node_addrs_t *nodes = NULL;
	rrc_consumer_options_t *copts = NULL;
	transfer_read_t r = {0};
	int leader = -1;
	int serve = -1;
	int third = -1;

	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_transfer") == 0);
	cluster_opts(&u, tc_ports[0], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	for (uint32_t n = 1; n <= 4; n++) {
		CHECK(publish_n(pub, "ct_transfer", n, 0xE4) == 0);
	}

	nodes = all_nodes();
	CHECK(nodes != NULL);
	copts = copts_make(2, RRC_START_RESUME, 0, nodes);
	rrc_node_addrs_free(nodes);
	CHECK(copts != NULL);
	CHECK(leader_and_followers(&leader, &serve, &third) == 0);
	CHECK(open_served_by(serve, "ct_transfer", "app", copts, &c) == 0);
	rrc_consumer_options_free(copts);
	CHECK(transfer_read_to(c, &r, 4, 0xE4) == 0);

	/* First to the other follower: the consumer's node stays a follower under a new leader. */
	CHECK(transfer_under(admin, pub, third, c, &r, 5, 14, 0xE4) == 0);

	/* Then to the consumer's own node: it leads under its consumer. */
	CHECK(transfer_under(admin, pub, serve, c, &r, 15, 24, 0xE4) == 0);

	/* The new leader takes publishes, and they come. */
	for (uint32_t n = 25; n <= 30; n++) {
		CHECK(publish_n(pub, "ct_transfer", n, 0xE4) == 0);
	}

	CHECK(transfer_read_to(c, &r, 30, 0xE4) == 0);
	fprintf(stderr, "leader transfer: %d reconnects\n", rrc_consumer_reconnects(c));
	rrc_consumer_close(c);
	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}
#endif

/* A caller that only pings keeps its link past the server's keepalive cut; one that is silent not.
 */
static int test_cluster_ping_keeps_link(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *pinging = NULL;
	rrc_consumer_t *silent = NULL;
	rrc_node_addrs_t *nodes = NULL;
	rrc_consumer_options_t *copts = NULL;
	uint64_t keep = 0;
	int leader = -1;
	int f1 = -1;
	int f2 = -1;

	/* The server pings a silent client after 1 s and cuts it after 3 s. */
	tc_set_client_keepalive(1000);
	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_ping") == 0);
	rrc_close(admin);
	nodes = all_nodes();
	CHECK(nodes != NULL);
	copts = copts_make(0, RRC_START_RESUME, 0, nodes);
	CHECK(copts != NULL);
	CHECK(leader_and_followers(&leader, &f1, &f2) == 0);
	cluster_opts(&u, tc_ports[leader], "user");
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);
	CHECK(publish_n(pub, "ct_ping", 1, 0xE5) == 0);
	rrc_close(pub);
	CHECK(open_served_by(f1, "ct_ping", "pinging", copts, &pinging) == 0);
	CHECK(open_served_by(f1, "ct_ping", "silent", copts, &silent) == 0);
	rrc_consumer_options_free(copts);
	rrc_node_addrs_free(nodes);
	CHECK(read_keep(pinging, 1, 1, 0xE5, &keep) == 0);
	CHECK(rrc_consumer_ack(pinging, keep) == RRC_OK);
	CHECK(read_keep(silent, 1, 1, 0xE5, &keep) == 0);
	CHECK(rrc_consumer_ack(silent, keep) == RRC_OK);

	for (uint64_t end = now_ms() + 4000u; now_ms() < end;) {
		CHECK(rrc_consumer_ping(pinging) == RRC_OK);
		rr_clock_sleep_ms(250);
	}

	CHECK(rrc_connect(u.o, &pub) == RRC_OK);
	CHECK(publish_n(pub, "ct_ping", 2, 0xE5) == 0);
	rrc_close(pub);
	CHECK(read_range(pinging, 2, 2, 0xE5) == 0);
	CHECK(rrc_consumer_reconnects(pinging) == 0);

	/* The silent one was cut: next reconnects in the same call and resumes after its ack. */
	CHECK(read_range(silent, 2, 2, 0xE5) == 0);
	CHECK(rrc_consumer_reconnects(silent) >= 1);
	rrc_consumer_close(pinging);
	rrc_consumer_close(silent);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

typedef struct hdr_set {
	rrc_header_t h[RRC_HEADERS_MAX + 1u];
	uint8_t big[RRC_HEADER_VALUE_MAX + 1u];
	uint8_t bytes[256];
} hdr_set_t;

/* Eight headers at the limits: a longest name, a longest value, an empty value, any byte. */
static void full_headers(hdr_set_t *s)
{
	static const char *const names[RRC_HEADERS_MAX] = {HDR_NAME_LONG, "big",     "empty",   "bytes",
	                                                   "trace-id",    "span-id", "A.b_c-9", "z"};

	memset(s->big, 'v', sizeof(s->big));

	for (size_t i = 0; i < sizeof(s->bytes); i++) {
		s->bytes[i] = (uint8_t) i;
	}

	for (size_t i = 0; i <= RRC_HEADERS_MAX; i++) {
		const char *name = i < RRC_HEADERS_MAX ? names[i] : "ninth";

		s->h[i] = (rrc_header_t) {name, strlen(name), (const uint8_t *) "x", 1};
	}

	s->h[1].value = s->big;
	s->h[1].value_len = RRC_HEADER_VALUE_MAX;
	s->h[2].value = NULL;
	s->h[2].value_len = 0;
	s->h[3].value = s->bytes;
	s->h[3].value_len = sizeof(s->bytes);
	s->h[5].value = (const uint8_t *) "second";
	s->h[5].value_len = 6;
}

static int is_full_headers(const rrc_message_t *m, const hdr_set_t *s)
{
	rrc_header_t h;

	CHECK(m->header_count == RRC_HEADERS_MAX);

	for (size_t i = 0; i < RRC_HEADERS_MAX; i++) {
		const char *name = s->h[i].name;

		CHECK(has_header(m, i, name, s->h[i].value, s->h[i].value_len));
	}

	CHECK(rrc_message_header(m, RRC_HEADERS_MAX, &h) == RRC_ERR_ARG);
	return 0;
}

static int publish_headers(rrc_conn_t *c, const char *topic, uint32_t n,
                           const rrc_header_t *headers, size_t count, int *result)
{
	uint8_t id[RRC_ID_BYTES];

	message_id(n, 0xD1, id);

	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = rrc_publish(c, topic, id, "k", 1, "v", 1, headers, count, result);

		if (rc == RRC_OK) {
			return 0;
		}

		if (!transient(rc, rrc_last_server_error(c))) {
			fprintf(stderr, "publish failed: %s (%d)\n", rrc_strerror(rc),
			        rrc_last_server_error(c));
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

/* Each header that the server would refuse is RRC_ERR_ARG, and nothing is stored. */
static int publish_refused(rrc_conn_t *c, hdr_set_t *s)
{
	uint8_t id[RRC_ID_BYTES];
	rrc_header_t bad = {"ok", 2, (const uint8_t *) "x", 1};
	static const char *const names[] = {"",         HDR_NAME_33, "a b", "a:b",
	                                    "RR.trace", "rr.x",      "Rr.", "rR.y"};

	message_id(4, 0xD1, id);
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, s->h, RRC_HEADERS_MAX + 1u, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, NULL, 1, NULL) == RRC_ERR_ARG);

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		bad.name = names[i];
		bad.name_len = strlen(names[i]);
		CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);
	}

	bad = (rrc_header_t) {NULL, 2, (const uint8_t *) "x", 1};
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);
	bad = (rrc_header_t) {"ok", 2, NULL, 1};
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);
	bad = (rrc_header_t) {"ok", 2, s->big, RRC_HEADER_VALUE_MAX + 1u};
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);

	/* A length that a 16-bit field would wrap to a valid one. */
	bad = (rrc_header_t) {"ok", 0x10002u, (const uint8_t *) "x", 1};
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);
	bad = (rrc_header_t) {"ok", 2, s->big, 0x10001u};
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, &bad, 1, NULL) == RRC_ERR_ARG);

	/* A name of the broker's in the last place is found too, and a repeat in another case. */
	s->h[RRC_HEADERS_MAX - 1u].name = "rr.last";
	s->h[RRC_HEADERS_MAX - 1u].name_len = 7;
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, s->h, RRC_HEADERS_MAX, NULL) ==
	      RRC_ERR_ARG);
	s->h[RRC_HEADERS_MAX - 1u].name = "Trace-Id";
	s->h[RRC_HEADERS_MAX - 1u].name_len = 8;
	CHECK(rrc_publish(c, "ct_headers", id, NULL, 0, "v", 1, s->h, RRC_HEADERS_MAX, NULL) ==
	      RRC_ERR_ARG);
	s->h[RRC_HEADERS_MAX - 1u].name = "z";
	s->h[RRC_HEADERS_MAX - 1u].name_len = 1;
	return 0;
}

/* Headers go through the cluster unchanged, in order, beside messages without any. */
static int test_cluster_headers(void)
{
	opt_t a = {0};
	opt_t u = {0};
	rrc_conn_t *admin = NULL;
	rrc_conn_t *pub = NULL;
	rrc_consumer_t *c = NULL;
	hdr_set_t s;
	rrc_header_t one = {"a", 1, (const uint8_t *) "b", 1};
	rrc_header_t h;
	int result = -1;
	int code = 0;
	uint32_t want = 1;
	uint64_t end = now_ms() + 20000u;

	full_headers(&s);
	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	cluster_opts(&u, tc_ports[2], "user");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_headers") == 0);
	CHECK(rrc_connect(u.o, &pub) == RRC_OK);

	CHECK(publish_headers(pub, "ct_headers", 1, s.h, RRC_HEADERS_MAX, &result) == 0);
	CHECK(result == RRC_PUBLISH_OK);
	CHECK(publish_headers(pub, "ct_headers", 2, NULL, 0, &result) == 0);
	CHECK(publish_headers(pub, "ct_headers", 3, &one, 1, &result) == 0);
	CHECK(publish_refused(pub, &s) == 0);

	/* The id of a refused publish was never stored. A repeat keeps the first headers. */
	CHECK(publish_headers(pub, "ct_headers", 4, &one, 1, &result) == 0);
	CHECK(result == RRC_PUBLISH_OK);
	CHECK(publish_headers(pub, "ct_headers", 1, &one, 1, &result) == 0);
	CHECK(result == RRC_PUBLISH_CONFLICT);

	CHECK(open_settled(u.o, "ct_headers", "app", NULL, &c, &code) == RRC_OK);

	while (want <= 4) {
		const rrc_batch_t *b = NULL;

		CHECK(now_ms() < end);
		CHECK(rrc_consumer_next(c, 1000, &b) == RRC_OK);

		for (size_t i = 0; i < b->count; i++, want++) {
			const rrc_message_t *m = rrc_batch_message(b, i);

			CHECK(m->sequence == want);

			if (want == 1) {
				CHECK(is_full_headers(m, &s) == 0);
			} else if (want == 2) {
				CHECK(m->header_count == 0 && rrc_message_header(m, 0, &h) == RRC_ERR_ARG);
			} else {
				CHECK(m->header_count == 1 && has_header(m, 0, "a", (const uint8_t *) "b", 1));
			}
		}
	}

	rrc_consumer_close(c);
	rrc_close(pub);
	rrc_close(admin);
	opts_free(&a);
	opts_free(&u);
	return 0;
}

/* Send message n of publish_n's form without waiting; its tag is n. */
static rrc_status_t send_n(rrc_conn_t *c, const char *topic, uint32_t n, uint8_t tag)
{
	uint8_t id[RRC_ID_BYTES];
	char key[16];
	char value[32];

	message_id(n, tag, id);
	snprintf(key, sizeof(key), "k%u", (unsigned) n);
	snprintf(value, sizeof(value), "value-%u", (unsigned) n);
	return rrc_publish_send(c, topic, id, key, strlen(key), value, strlen(value), NULL, 0, n);
}

/* Poll until want answers are copied into out, or 20 s pass. */
static int poll_answers(rrc_conn_t *c, rrc_publish_done_t *out, size_t want)
{
	size_t got = 0;
	uint64_t end = now_ms() + 20000u;

	while (got < want) {
		const rrc_publish_done_t *d = NULL;

		CHECK(now_ms() < end);
		CHECK(rrc_publish_poll(c, 1000, &d) == RRC_OK);

		if (d != NULL) {
			out[got++] = *d;
		}
	}

	return 0;
}

/*
 * Publish message 1 on the node at port without waiting: *leader gets the connection when the node
 * stored it, *redirected is set when the node named another one.
 */
static int probe_node(const rrc_options_t *o, uint16_t own_port, rrc_conn_t **leader,
                      int *redirected)
{
	rrc_conn_t *c = NULL;
	rrc_publish_done_t d;
	const char *host = NULL;
	uint16_t port = 0;

	for (int attempt = 0; attempt < 300; attempt++) {
		CHECK(rrc_connect(o, &c) == RRC_OK);
		CHECK(send_n(c, "ct_window", 1, 0x77) == RRC_OK);
		CHECK(poll_answers(c, &d, 1) == 0 && d.tag == 1);

		if (d.status == RRC_ERR_REDIRECT) {
			CHECK(rrc_redirect_target(c, &host, &port) == RRC_OK && port != own_port);
			*redirected = 1;
			rrc_close(c);
			return 0;
		}

		if (d.status == RRC_OK) {
			*leader = c;
			return 0;
		}

		CHECK(transient(d.status, d.server_error));
		rrc_close(c);
		rr_clock_sleep_ms(50);
	}

	return 1;
}

/*
 * A full window on the leader: every answer comes back in send order, a repeat of each id is a
 * conflict, and the messages are stored in send order. A follower answers with a redirect.
 */
static int test_cluster_publish_window(void)
{
	opt_t a = {0};
	opt_t u[TC_NODES];
	rrc_conn_t *admin = NULL;
	rrc_conn_t *leader = NULL;
	rrc_consumer_t *c = NULL;
	rrc_publish_done_t d[RR_NET_CLIENT_IN_FLIGHT_MAX];
	int redirected = 0;
	int code = 0;

	memset(u, 0, sizeof(u));
	CHECK(start_cluster() == 0);
	cluster_opts(&a, tc_ports[0], "admin");
	CHECK(rrc_connect(a.o, &admin) == RRC_OK);
	CHECK(create_topic(admin, "ct_window") == 0);

	for (size_t i = 0; i < TC_NODES; i++) {
		rrc_conn_t *found = NULL;

		cluster_opts(&u[i], tc_ports[i], "user");
		CHECK(probe_node(u[i].o, tc_ports[i], &found, &redirected) == 0);

		if (found != NULL && leader == NULL) {
			leader = found;
		} else {
			rrc_close(found);
		}
	}

	CHECK(leader != NULL && redirected);

	uint32_t window = rrc_server_info(leader)->max_in_flight;

	CHECK(window >= 2 && window <= RR_NET_CLIENT_IN_FLIGHT_MAX);

	for (int round = 0; round < 2; round++) {
		for (uint32_t n = 2; n < window + 2u; n++) {
			CHECK(send_n(leader, "ct_window", n, 0x77) == RRC_OK);
		}

		CHECK(send_n(leader, "ct_window", window + 2u, 0x77) == RRC_ERR_FULL);
		CHECK(poll_answers(leader, d, window) == 0 && rrc_publish_pending(leader) == 0);

		for (uint32_t i = 0; i < window; i++) {
			CHECK(d[i].tag == i + 2u && d[i].status == RRC_OK);
			CHECK(d[i].result == (round == 0 ? RRC_PUBLISH_OK : RRC_PUBLISH_CONFLICT));
		}
	}

	CHECK(open_settled(u[0].o, "ct_window", "app", NULL, &c, &code) == RRC_OK);
	CHECK(read_range(c, 1, window + 1u, 0x77) == 0);
	rrc_consumer_close(c);
	rrc_close(leader);
	rrc_close(admin);
	opts_free(&a);

	for (size_t i = 0; i < TC_NODES; i++) {
		opts_free(&u[i]);
	}

	return 0;
}

/* One ctest per entry: rr_add_case_tests reads the names, one entry on a line. */
/* clang-format off */
static const rrt_case_t cases[] = {
    RRT_CASE(args),
    RRT_CASE(refused),
    RRT_CASE(deliver),
    RRT_CASE(big_message),
    RRT_CASE(topic_drop),
    RRT_CASE(ack),
    RRT_CASE(window),
    RRT_CASE(seek),
    RRT_CASE(threads),
    RRT_CASE(fake_batches),
    RRT_CASE(fake_bad_frames),
    RRT_CASE(fake_ends),
    RRT_CASE(fake_open),
    RRT_CASE(fake_start),
    RRT_CASE(fake_timing),
    RRT_CASE(fake_waits),
    RRT_CASE(fake_ack),
    RRT_CASE(fake_batch_owned),
    RRT_CASE(fake_ack_seek_back),
    RRT_CASE(fake_seek),
    RRT_CASE(fake_seek_bad),
    RRT_CASE(fake_seek_waits),
    RRT_CASE(fake_close),
    RRT_CASE(fake_reconnect_next_node),
    RRT_CASE(fake_reconnect_range),
    RRT_CASE(fake_nodes_cleared),
    RRT_CASE(fake_reconnect_resume),
    RRT_CASE(fake_reconnect_skip_stopping),
    RRT_CASE(fake_reconnect_all_refuse),
    RRT_CASE(fake_reconnect_ended),
    RRT_CASE(fake_reconnect_bound),
    RRT_CASE(fake_reconnect_once_per_call),
    RRT_CASE(fake_reconnect_moves_on),
    RRT_CASE(fake_reconnect_passes_hung_node),
    RRT_CASE(fake_keepalive_ping),
    RRT_CASE(fake_keepalive_dead),
    RRT_CASE(fake_keepalive_late_pong),
    RRT_CASE(fake_keepalive_late_pong_ack),
    RRT_CASE(fake_keepalive_late_pong_wait),
    RRT_CASE(fake_keepalive_late_ping),
    RRT_CASE(fake_stale_error_reconnect),
    RRT_CASE(fake_stale_error_cut_frame),
    RRT_CASE(fake_ping),
    RRT_CASE(open_args),
    RRT_CASE(cluster_stop_serving_node),
    RRT_CASE(cluster_standby_close),
    RRT_HOOK_CASE(cluster_standby_cut),
    RRT_HOOK_CASE(cluster_leader_transfer),
    RRT_CASE(cluster_ping_keeps_link),
    RRT_CASE(cluster_headers),
    RRT_CASE(cluster_publish_window),
    RRT_CASE(fake_headers),
    RRT_CASE(fake_bad_headers),
};
/* clang-format on */

static int make_fake_pki(void)
{
	rrt_ca_t ca;
	int rc = 1;

	if (rr_dir_create_all(FAKE_ROOT) == RR_OK && rrt_ca_create(&ca, "rr consumer test ca") == 0) {
		rc = rrt_ca_write(&ca, FAKE_ROOT "/ca.crt");
		rc |= rrt_issue(&ca, TC_USER, FAKE_ROOT "/user.crt", FAKE_ROOT "/user.key");
		rc |=
		    rrt_issue(&ca, TC_NODE_PREFIX "fake", FAKE_ROOT "/server.crt", FAKE_ROOT "/server.key");
		rrt_ca_free(&ca);
	}

	return rc;
}

int main(int argc, char **argv)
{
	size_t count = sizeof(cases) / sizeof(cases[0]);
	size_t selected;
	int rc = rrt_cases_select(cases, count, argc, argv, &selected);

	if (rc >= 0) {
		return rc;
	}

	rr_log_set_level(RR_LOG_ERROR);
	rc = make_fake_pki();

#ifdef RR_TEST_HOOKS
	library_bytes = rrc_test_memory_in_use();
#endif

	if (rc == 0) {
		rc = rrt_cases_run(cases, count, selected, stop_cluster);
	}

	stop_cluster();

	if (rc == 0) {
		puts("consumer: ok");
	}

	return rc;
}
