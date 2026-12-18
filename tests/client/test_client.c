/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/platform/clock.h"
#include "testcluster.h"
#include "testport.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/client"

/* The last 8 objects stay alive: no test holds more at once. NULL when one does not set. */
static rrc_options_t *options(uint16_t port, const char *who)
{
	static rrc_options_t *made[8];
	static int slot;
	char cert[160];
	char key[160];
	char ca[160];
	int s = slot++ % 8;

	rrc_options_free(made[s]);
	made[s] = NULL;
	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));

	if (rrc_options_new(&made[s]) != RRC_OK ||
	    rrc_options_set_node(made[s], "127.0.0.1", port) != RRC_OK ||
	    rrc_options_set_tls(made[s], cert, key, ca) != RRC_OK ||
	    rrc_options_set_timeout_ms(made[s], 5000) != RRC_OK) {
		rrc_options_free(made[s]);
		made[s] = NULL;
	}

	return made[s];
}

static int test_library_basics(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_options_t *bad = options(tc_ports[0], "admin");
	char cert[160];
	char key[160];

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	CHECK(o != NULL && bad != NULL);
	CHECK(rrc_connect(NULL, &c) == RRC_ERR_ARG);
	CHECK(rrc_connect(o, NULL) == RRC_ERR_ARG);

	CHECK(rrc_options_set_tls(bad, cert, key, ROOT "/missing.crt") == RRC_OK);
	CHECK(rrc_connect(bad, &c) == RRC_ERR_TLS && c == NULL);

	bad = options(rrt_port_reserve(), "admin");
	CHECK(rrc_connect(bad, &c) == RRC_ERR_IO && c == NULL);

	bad = options(tc_ports[0], "admin");
	CHECK(rrc_options_set_server_id(bad, TC_NODE_PREFIX "2") == RRC_OK);
	CHECK(rrc_connect(bad, &c) == RRC_ERR_IDENTITY && c == NULL);
	CHECK(ERR_peek_error() == 0);

	CHECK(strcmp(rrc_strerror(RRC_ERR_IDENTITY), "unknown status") != 0);
	CHECK(strcmp(rrc_server_strerror(RRC_SRV_DENIED), "denied") == 0);

	for (int code = RRC_SRV_FORMING; code <= RRC_SRV_STANDBY; code++) {
		CHECK(strcmp(rrc_server_strerror(code), "unknown server error") != 0);
	}

	CHECK(strcmp(rrc_server_strerror(RRC_SRV_STANDBY + 1), "unknown server error") == 0);
	rrc_close(NULL);
	return 0;
}

/* A connect to o that works, closed again: 0 when it did. */
static int connects(const rrc_options_t *o)
{
	rrc_conn_t *c = NULL;
	rrc_status_t st = rrc_connect(o, &c);

	rrc_close(c);
	return st == RRC_OK ? 0 : 1;
}

/* Each setter refuses a bad value and keeps the old one; values are copied at once. */
static int test_options(void)
{
	char host[RRC_NODE_HOST_MAX + 2];
	char id[RRC_ACL_PRINCIPAL_MAX + 2];
	char cert[160];
	char key[160];
	char ca[160];
	rrc_options_t *o = NULL;
	rrc_conn_t *c = NULL;
	rrc_consumer_t *k = NULL;

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	rrc_options_free(NULL);
	CHECK(rrc_options_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_options_set_node(NULL, "127.0.0.1", 1) == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(NULL, cert, key, ca) == RRC_ERR_ARG);
	CHECK(rrc_options_set_server_id(NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_options_set_timeout_ms(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_options_set_max_redirects(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_options_new(&o) == RRC_OK && o != NULL);

	/* No node and no TLS files: nothing to connect to. */
	CHECK(rrc_connect(o, &c) == RRC_ERR_ARG && c == NULL);
	CHECK(rrc_consumer_open(o, "orders", "app", NULL, &k, NULL) == RRC_ERR_ARG && k == NULL);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[0]) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_ERR_ARG && c == NULL);
	rrc_options_free(o);
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_ERR_ARG && c == NULL);

	memset(host, 'a', sizeof(host));
	host[RRC_NODE_HOST_MAX + 1] = '\0';
	CHECK(rrc_options_set_node(o, NULL, tc_ports[0]) == RRC_ERR_ARG);
	CHECK(rrc_options_set_node(o, "", tc_ports[0]) == RRC_ERR_ARG);
	CHECK(rrc_options_set_node(o, host, tc_ports[0]) == RRC_ERR_ARG);
	CHECK(rrc_options_set_node(o, "127.0.0.1", 0) == RRC_ERR_ARG);
	CHECK(rrc_connect(o, &c) == RRC_ERR_ARG && c == NULL);
	host[RRC_NODE_HOST_MAX] = '\0';
	CHECK(rrc_options_set_node(o, host, tc_ports[0]) == RRC_OK);

	/* The caller's buffers may go at once. */
	snprintf(host, sizeof(host), "127.0.0.1");
	CHECK(rrc_options_set_node(o, host, tc_ports[0]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	memset(host, 'x', sizeof(host) - 1u);
	memset(cert, 'x', sizeof(cert) - 1u);
	memset(key, 'x', sizeof(key) - 1u);
	memset(ca, 'x', sizeof(ca) - 1u);
	CHECK(connects(o) == 0);
	CHECK(connects(o) == 0);

	/* A refused node keeps the old one: an applied name would not resolve. */
	CHECK(rrc_options_set_node(o, "no-such-node.invalid", 0) == RRC_ERR_ARG);
	CHECK(connects(o) == 0);

	tc_cert_path("admin", cert, sizeof(cert));
	tc_key_path("admin", key, sizeof(key));
	CHECK(rrc_options_set_tls(o, NULL, key, ROOT "/missing.crt") == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(o, "", key, ROOT "/missing.crt") == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(o, cert, NULL, ROOT "/missing.crt") == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(o, cert, "", ROOT "/missing.crt") == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(o, ROOT "/missing.crt", key, NULL) == RRC_ERR_ARG);
	CHECK(rrc_options_set_tls(o, ROOT "/missing.crt", key, "") == RRC_ERR_ARG);
	CHECK(connects(o) == 0);

	/* A refused server_id keeps the old one, which this node does not present. */
	memset(id, 's', sizeof(id));
	id[RRC_ACL_PRINCIPAL_MAX + 1] = '\0';
	CHECK(rrc_options_set_server_id(o, "spiffe://other.test/*") == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_ERR_IDENTITY && c == NULL);
	CHECK(rrc_options_set_server_id(o, "") == RRC_ERR_ARG);
	CHECK(rrc_options_set_server_id(o, id) == RRC_ERR_ARG);
	CHECK(rrc_connect(o, &c) == RRC_ERR_IDENTITY && c == NULL);
	id[RRC_ACL_PRINCIPAL_MAX] = '\0';
	CHECK(rrc_options_set_server_id(o, id) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_ERR_IDENTITY && c == NULL);
	CHECK(rrc_options_set_server_id(o, NULL) == RRC_OK);
	CHECK(connects(o) == 0);

	CHECK(rrc_options_set_timeout_ms(o, 0) == RRC_OK);
	CHECK(rrc_options_set_max_redirects(o, 0) == RRC_OK);
	CHECK(connects(o) == 0);
	rrc_options_free(o);
	return 0;
}

/* The group needs a moment to elect: the test retries what was not taken. */
static int create_until_ok(rrc_conn_t *c, const char *name, const rrc_topic_options_t *t,
                           rrc_topic_created_t *out)
{
	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = rrc_topic_create(c, name, t, out);

		if (rc == RRC_OK) {
			return 0;
		}

		int code = rc == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

		if (rc != RRC_ERR_REDIRECTS && code != RRC_SRV_BUSY && code != RRC_SRV_NO_LEADER) {
			fprintf(stderr, "create failed: %s (%d)\n", rrc_strerror(rc), rrc_last_server_error(c));
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int test_create_and_redirect(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_conn_t *f = NULL;
	rrc_topic_created_t made = {0};
	rrc_topic_options_t t = {0};
	int leader;
	int follower;

	t.partitions = 2;
	t.encryption = RRC_ENC_OFF;
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_server_info(c)->session_id != 0 && rrc_server_info(c)->max_message_bytes > 0);
	CHECK(create_until_ok(c, "orders", &t, &made) == 0);
	CHECK(made.topic_id == 1 && made.log_index > 0);

	leader = tc_cluster_leader();
	CHECK(leader >= 0);
	CHECK(rrc_peer_port(c) == tc_ports[leader]);

	/* A connection to a follower follows the redirect to the leader. */
	follower = (leader + 1) % TC_NODES;
	o = options(tc_ports[follower], "admin");
	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(rrc_peer_port(f) == tc_ports[follower]);
	CHECK(create_until_ok(f, "payments", NULL, &made) == 0);
	CHECK(made.topic_id == 2);
	CHECK(rrc_peer_port(f) == tc_ports[leader]);
	CHECK(strcmp(rrc_peer_host(f), "127.0.0.1") == 0);

	/* The name is taken: a server error with the code, and the connection stays usable. */
	CHECK(rrc_topic_create(f, "orders", &t, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_TOPIC_EXISTS);

	/* Bad names and options never reach the wire. */
	CHECK(rrc_topic_create(f, "", NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_create(f, "__cursors", NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_create(f, "ok", &(rrc_topic_options_t) {.encryption = 9}, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_create(NULL, "ok", NULL, NULL) == RRC_ERR_ARG);

	rrc_close(f);
	rrc_close(c);
	return 0;
}

/* A dry run reads, a drop deletes. Both follow a redirect from a follower to the leader. */
static int test_drop(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_drop_info_t dry = {0};
	rrc_topic_drop_info_t done = {0};
	rrc_topic_created_t made = {0};
	rrc_topic_info_t *list = NULL;
	size_t count = 0;

	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(rrc_topic_drop(f, "payments", 1, &dry) == RRC_OK);
	CHECK(dry.topic_id == 2 && dry.partitions > 0 && dry.messages == 0 && dry.bytes > 0);
	CHECK(dry.log_index == 0 && dry.consumers == 0 && dry.staged_txns == 0);
	CHECK(rrc_peer_port(f) == tc_ports[tc_leader()]);

	/* The dry run left the topic in place. */
	CHECK(rrc_topic_list(f, "payments", &list, &count) == RRC_OK && count == 1);
	rrc_topic_free(list);

	CHECK(rrc_topic_drop(f, "nothing", 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);
	CHECK(rrc_topic_drop(f, "", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(f, "__cursors", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(NULL, "payments", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(f, NULL, 0, NULL) == RRC_ERR_ARG);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_topic_drop(u, "payments", 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);

	CHECK(rrc_topic_drop(f, "payments", 0, &done) == RRC_OK);
	CHECK(done.topic_id == 2 && done.log_index > 0);
	CHECK(rrc_topic_list(f, "payments", &list, &count) == RRC_OK && count == 0);
	rrc_topic_free(list);
	CHECK(rrc_topic_drop(f, "payments", 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	/* The id is not used again. */
	CHECK(create_until_ok(f, "payments", NULL, &made) == 0 && made.topic_id == 3);
	rrc_close(f);
	return 0;
}

static int read_topic(rrc_conn_t *c, const char *name, rrc_topic_info_t *out)
{
	rrc_topic_info_t *list = NULL;
	size_t count = 0;

	CHECK(rrc_topic_list(c, name, &list, &count) == RRC_OK && count == 1);
	*out = list[0];
	rrc_topic_free(list);
	return 0;
}

/* A change needs the version it read, and a reduction needs the confirmation. */
static int test_alter(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_info_t t;
	rrc_topic_alter_info_t info = {0};
	rrc_topic_change_t ch = {
	    .mask = RRC_ALTER_RETENTION, .expected_version = 1, .retention_ms = 3600000};

	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(read_topic(f, "orders", &t) == 0 && t.settings_version == 1 && t.retention_ms == 0);

	/* A dry run, answered by the leader of the topic's group, reports the change and keeps it. */
	CHECK(rrc_topic_alter(f, "orders", &ch, 1, 0, &info) == RRC_OK);
	CHECK(info.topic_id == t.topic_id && info.settings_version == 1 && info.log_index == 0);
	CHECK(info.changed == RRC_ALTER_RETENTION && info.reductions == RRC_ALTER_RETENTION);
	CHECK(info.old_retention_ms == 0 && info.new_retention_ms == 3600000);
	CHECK(info.old_segment_bytes == t.segment_bytes && info.new_segment_bytes == t.segment_bytes);
	CHECK(rrc_peer_port(f) == tc_ports[tc_leader()]);
	CHECK(read_topic(f, "orders", &t) == 0 && t.settings_version == 1 && t.retention_ms == 0);

	/* A reduction without the confirmation is refused, with it the change is made. */
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_CONFIRM_REQUIRED);
	CHECK(read_topic(f, "orders", &t) == 0 && t.settings_version == 1);
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 1, &info) == RRC_OK);
	CHECK(info.log_index > 0 && info.settings_version == 2);
	CHECK(read_topic(f, "orders", &t) == 0 && t.settings_version == 2 && t.retention_ms == 3600000);

	/* The old version is stale now. */
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_TOPIC_VERSION);

	/* Raising a value needs no confirmation. The same values again change nothing. */
	ch.mask = RRC_ALTER_SEGMENT;
	ch.expected_version = 2;
	ch.segment_bytes = t.segment_bytes * 2u;
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, &info) == RRC_OK);
	CHECK(info.log_index > 0 && info.settings_version == 3 && info.reductions == 0);
	CHECK(read_topic(f, "orders", &t) == 0 && t.segment_bytes == ch.segment_bytes);
	ch.expected_version = 3;
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, &info) == RRC_OK);
	CHECK(info.log_index == 0 && info.changed == 0 && info.settings_version == 3);

	/* For ever is not a reduction. */
	ch.mask = RRC_ALTER_RETENTION;
	ch.retention_ms = 0;
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, &info) == RRC_OK && info.settings_version == 4);
	CHECK(read_topic(f, "orders", &t) == 0 && t.retention_ms == 0 && t.settings_version == 4);

	CHECK(rrc_topic_alter(f, "nothing", &ch, 1, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	ch.mask = 0;
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_alter(f, "orders", NULL, 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_alter(f, "__cursors", &ch, 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_alter(NULL, "orders", &ch, 0, 0, NULL) == RRC_ERR_ARG);

	/* Out of range values reach the server and are refused there. */
	ch.mask = RRC_ALTER_SEGMENT;
	ch.segment_bytes = 0;
	ch.expected_version = 4;
	CHECK(rrc_topic_alter(f, "orders", &ch, 0, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_BAD_REQUEST);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	ch.mask = RRC_ALTER_RETENTION;
	ch.retention_ms = 1000;
	ch.expected_version = 4;
	CHECK(rrc_topic_alter(u, "orders", &ch, 0, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_topic_alter(u, "nothing", &ch, 1, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);
	rrc_close(f);
	return 0;
}

/* No node has the extension, so a change is refused and a create leaves no topic. */
static int test_ext(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_info_t *list = NULL;
	size_t count = 0;
	const char *one[] = {"nothere"};
	const char *dup[] = {"nothere", "other"};
	const char *many[9] = {"a", "b", "c", "d", "e", "f", "g", "h", "i"};
	rrc_topic_ext_change_t ch = {.expected_version = 1, .enable = one, .enable_count = 1};
	rrc_topic_options_t opts = {.extensions = one, .extension_count = 1};

	CHECK(rrc_connect(o, &f) == RRC_OK);

	CHECK(rrc_topic_ext(f, "orders", &ch, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_peer_port(f) == tc_ports[tc_cluster_leader()]);

	CHECK(rrc_topic_ext(f, "nothing", &ch, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	CHECK(rrc_topic_create(f, "withext", &opts, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_topic_list(f, "withext", &list, &count) == RRC_OK && count == 0);
	rrc_topic_free(list);

	CHECK(rrc_topic_ext(f, "orders", NULL, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext(NULL, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext(f, "__cursors", &ch, 0, NULL) == RRC_ERR_ARG);
	ch.enable_count = 0;
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	ch.enable = many;
	ch.enable_count = 9;
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	ch.enable = dup;
	ch.enable_count = 2;
	ch.disable = one;
	ch.disable_count = 1;
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	ch.enable = NULL;
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	one[0] = "Bad Name";
	ch.enable = one;
	ch.enable_count = 1;
	ch.disable = NULL;
	ch.disable_count = 0;
	CHECK(rrc_topic_ext(f, "orders", &ch, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_create(f, "withext", &opts, NULL) == RRC_ERR_ARG);
	opts.extensions = NULL;
	CHECK(rrc_topic_create(f, "withext", &opts, NULL) == RRC_ERR_ARG);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	one[0] = "nothere";
	ch.enable = one;
	ch.enable_count = 1;
	CHECK(rrc_topic_ext(u, "orders", &ch, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_topic_ext(u, "nothing", &ch, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);
	rrc_close(f);
	return 0;
}

/* One message, committed. The checks come from the server. */
static int test_ext_call(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_topic_ext_change_t ch = {.expected_version = 1};
	const char *names[] = {"test_cmds"};
	rrc_ext_result_t res;
	uint8_t *reply = NULL;
	size_t reply_len = 0;
	uint64_t version = 0;
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	static uint8_t big[RRC_EXT_BODY_MAX + 1u];

	memset(big, 'z', sizeof(big));
	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "ec_orders", NULL, NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "ec_*");
	row.rule.actions = RRC_ACL_CONSUME;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "ec_x", RRC_ACL_CONSUME) == 0);
	ch.enable = names;
	ch.enable_count = 1;
	ch.force = 1;
	CHECK(rrc_topic_ext(a, "ec_orders", &ch, 0, NULL) == RRC_OK);

	/* Through a follower: the library follows the redirect to the leader. */
	o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", "hello", 5, &reply, &reply_len, &res) ==
	      RRC_OK);
	CHECK(rrc_peer_port(u) == tc_ports[tc_cluster_leader()]);
	CHECK(res.code == 0 && res.text[0] == '\0' && reply_len == 5 && memcmp(reply, "hello", 5) == 0);
	rrc_ext_free(reply);

	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", NULL, 0, &reply, &reply_len, NULL) ==
	      RRC_OK);
	CHECK(reply == NULL && reply_len == 0);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", big, RRC_EXT_BODY_MAX, &reply,
	                   &reply_len, &res) == RRC_OK);
	CHECK(reply_len == RRC_EXT_BODY_MAX && reply[0] == 'z' && reply[reply_len - 1] == 'z');
	rrc_ext_free(reply);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", "x", 1, NULL, NULL, NULL) == RRC_OK);

	/* A handler error is a result, not a failure of the call. */
	CHECK(rrc_ext_call(a, "test_cmds", "fail", NULL, NULL, 0, &reply, &reply_len, &res) == RRC_OK);
	CHECK(res.code == 7 && strncmp(res.text, "bad thing ", 10) == 0 && reply == NULL);

	/* The server refuses: no right, no such op, not enabled, no such topic. */
	CHECK(rrc_ext_call(u, "test_cmds", "fail", "", NULL, 0, NULL, NULL, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_ext_call(a, "test_cmds", "nope", NULL, NULL, 0, NULL, NULL, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(a) == RRC_SRV_EXT_UNKNOWN_OP);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "orders", "x", 1, NULL, NULL, NULL) ==
	      RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_ghost", "x", 1, NULL, NULL, NULL) ==
	      RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_UNKNOWN_TOPIC);

	/* Bad arguments send nothing. */
	CHECK(rrc_ext_call(NULL, "test_cmds", "echo", "ec_orders", NULL, 0, NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, NULL, "echo", "ec_orders", NULL, 0, NULL, NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "Bad Name", "echo", "ec_orders", NULL, 0, NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "Bad-Op", "ec_orders", NULL, 0, NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "__cursors", NULL, 0, NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", NULL, 1, NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", big, sizeof(big), NULL, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", NULL, 0, &reply, NULL, NULL) ==
	      RRC_ERR_ARG);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", "ok", 2, &reply, &reply_len, NULL) ==
	      RRC_OK);
	rrc_ext_free(reply);

	rrc_close(u);
	rrc_close(a);
	return 0;
}

/* A validate hook rejects: the status, the extension, the code and the text come back. */
static int test_reject(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_topic_ext_change_t ch = {.expected_version = 1, .force = 1};
	const char *names[] = {"test_valid"};
	const rrc_rejection_t *j = NULL;
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;
	uint8_t id1[RRC_ID_BYTES] = {5, 1};
	uint8_t id2[RRC_ID_BYTES] = {5, 2};
	uint8_t id3[RRC_ID_BYTES] = {5, 3};
	int result = -1;

	rrc_options_t *ao = options(tc_ports[0], "admin");

	CHECK(rrc_connect(ao, &a) == RRC_OK);
	CHECK(create_until_ok(a, "vr_orders", NULL, NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "vr_*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "vr_x", RRC_ACL_PUBLISH) == 0);
	ch.enable = names;
	ch.enable_count = 1;
	CHECK(rrc_topic_ext(a, "vr_orders", &ch, 0, NULL) == RRC_OK);

	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_last_rejection(u)->code == 0);
	CHECK(rrc_publish(u, "vr_orders", id1, NULL, 0, "bad", 3, NULL, 0, &result) ==
	      RRC_ERR_REJECTED);
	j = rrc_last_rejection(u);
	CHECK(j->code == 5 && strcmp(j->ext, "test_valid") == 0);
	CHECK(strcmp(j->text, "no way vr_orders") == 0);
	CHECK(rrc_last_server_error(u) == RRC_SRV_NONE);
	CHECK(strcmp(rrc_strerror(RRC_ERR_REJECTED), "an extension rejected the message") == 0);

	/* The connection stays usable, and the next request clears the rejection. */
	CHECK(rrc_publish(u, "vr_orders", id2, NULL, 0, "tag7", 4, NULL, 0, &result) == RRC_OK);
	CHECK(result == RRC_PUBLISH_OK && rrc_last_rejection(u)->code == 0);
	CHECK(rrc_publish(u, "vr_orders", id3, NULL, 0, "bad", 3, NULL, 0, &result) ==
	      RRC_ERR_REJECTED);
	CHECK(rrc_publish(u, "vr_missing", id3, NULL, 0, "bad", 3, NULL, 0, &result) == RRC_ERR_SERVER);
	CHECK(rrc_last_rejection(u)->code == 0);

	rrc_close(u);
	rrc_close(a);
	return 0;
}

/* Eight headers at the client limits: a longest name and value, an empty value. */
static size_t sample_headers(rrc_header_t *h, uint8_t *long_value)
{
	static const char *const names[RRC_HEADERS_MAX] = {
	    "trace-id",     "n_345678901234567890123456789012",
	    "empty",        "first",
	    "second",       "a.b_c-D9",
	    "content-type", "z"};
	static const char *const values[RRC_HEADERS_MAX] = {
	    "abc123", NULL, NULL, "1", "2", "x", "application/json", "last"};

	memset(long_value, 'v', RRC_HEADER_VALUE_MAX);

	for (size_t i = 0; i < RRC_HEADERS_MAX; i++) {
		h[i].name = names[i];
		h[i].name_len = strlen(names[i]);
		h[i].value = (const uint8_t *) values[i];
		h[i].value_len = values[i] != NULL ? strlen(values[i]) : 0;
	}

	h[1].value = long_value;
	h[1].value_len = RRC_HEADER_VALUE_MAX;
	return RRC_HEADERS_MAX;
}

static int check_sample_headers(const rrc_sample_t *s, const rrc_header_t *want, size_t count)
{
	CHECK(s->header_count == count);

	for (size_t i = 0; i < count; i++) {
		rrc_header_t h;

		CHECK(rrc_sample_header(s, i, &h) == RRC_OK);
		CHECK(h.name_len == want[i].name_len && memcmp(h.name, want[i].name, h.name_len) == 0);
		CHECK(h.value_len == want[i].value_len);
		CHECK(h.value_len == 0 ? h.value == NULL
		                       : memcmp(h.value, want[i].value, h.value_len) == 0);
	}

	return 0;
}

static int test_publish(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_options_t small = {.max_message_bytes = 16, .encryption = RRC_ENC_OFF};
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	uint8_t id[RRC_ID_BYTES] = {1, 2, 3};
	uint8_t other[RRC_ID_BYTES] = {9, 9, 9};
	uint8_t third[RRC_ID_BYTES] = {7, 7, 7};
	uint8_t zero[RRC_ID_BYTES] = {0};
	int result = -1;

	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "pt_orders", NULL, NULL) == 0);
	CHECK(create_until_ok(a, "pt_tiny", &small, NULL) == 0);
	CHECK(create_until_ok(a, "pt_headers", NULL, NULL) == 0);

	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pt_*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "pt_x", RRC_ACL_PUBLISH) == 0);

	/* Through a follower: the library follows the redirect to the leader. */
	o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_publish(u, "pt_orders", id, "k", 1, "hello", 5, NULL, 0, &result) == RRC_OK);
	CHECK(result == RRC_PUBLISH_OK);

	CHECK(rrc_publish(u, "pt_orders", third, NULL, 0, NULL, 0, NULL, 0, NULL) == RRC_OK);

	uint8_t long_value[RRC_HEADER_VALUE_MAX];
	rrc_header_t hdrs[RRC_HEADERS_MAX];
	size_t hdr_count = sample_headers(hdrs, long_value);

	CHECK(rrc_publish(u, "pt_headers", id, "k", 1, "hello", 5, hdrs, hdr_count, NULL) == RRC_OK);

	/* The same id again is a conflict, not an error: the first message stays. */
	CHECK(rrc_publish(u, "pt_orders", id, "k", 1, "other", 5, NULL, 0, &result) == RRC_OK);
	CHECK(result == RRC_PUBLISH_CONFLICT);
	CHECK(rrc_publish(u, "pt_orders", third, NULL, 0, NULL, 0, NULL, 0, &result) == RRC_OK);
	CHECK(result == RRC_PUBLISH_CONFLICT);

	/* The server refuses: no topic, a message above the topic limit. */
	CHECK(rrc_publish(u, "pt_missing", other, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_UNKNOWN_TOPIC);
	CHECK(rrc_publish(u, "pt_tiny", other, "k", 1, "0123456789abcdefghij", 20, NULL, 0, &result) ==
	      RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_MESSAGE_TOO_LARGE);

	/* The admin has no publish right: the bootstrap admin is not a publisher. */
	CHECK(rrc_publish(a, "pt_orders", other, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(a) == RRC_SRV_DENIED);

	/* Bad arguments never reach the wire. */
	CHECK(rrc_publish(u, "pt_orders", zero, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_ARG);
	CHECK(rrc_publish(u, "pt_orders", NULL, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_ARG);
	CHECK(rrc_publish(u, "", other, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_ARG);
	CHECK(rrc_publish(u, "pt_orders", other, NULL, 3, "x", 1, NULL, 0, &result) == RRC_ERR_ARG);
	CHECK(rrc_publish(u, "pt_orders", other, NULL, 0, NULL, 4, NULL, 0, &result) == RRC_ERR_ARG);
	CHECK(rrc_publish(NULL, "pt_orders", other, NULL, 0, "x", 1, NULL, 0, &result) == RRC_ERR_ARG);

	rrc_close(u);
	rrc_close(a);
	return 0;
}

static int test_sample(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_sample_t s;
	rrc_header_t h;
	uint8_t id[RRC_ID_BYTES] = {1, 2, 3};

	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "pt_empty", &(rrc_topic_options_t) {.encryption = RRC_ENC_OFF},
	                      NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pt_*");
	row.rule.actions = RRC_ACL_CONSUME;
	CHECK(rrc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "pt_x", RRC_ACL_CONSUME) == 0);

	/* Through a follower, and the same message on every call. */
	o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);

	/* A follower applies the new rule a little after the leader. */
	for (int t = 0; t < 50; t++) {
		rrc_status_t rc = rrc_sample(u, "pt_orders", 0, &s);

		if (rc != RRC_ERR_SERVER || rrc_last_server_error(u) != RRC_SRV_DENIED) {
			CHECK(rc == RRC_OK);
			rrc_sample_free(&s);
			break;
		}

		rr_clock_sleep_ms(100);
	}

	/* On the leader a sample is redirected to another node: the library follows it. */
	{
		rrc_options_t *lo = options(tc_ports[tc_leader()], "user");
		rrc_conn_t *l = NULL;

		uint16_t served = 0;

		/* The leader needs a health report of a peer before it names it: ask again. */
		for (int t = 0; t < 100 && served == 0; t++) {
			CHECK(rrc_connect(lo, &l) == RRC_OK);
			CHECK(rrc_sample(l, "pt_orders", 0, &s) == RRC_OK && s.found);
			served = rrc_peer_port(l) != tc_ports[tc_leader()] ? rrc_peer_port(l) : 0;
			rrc_sample_free(&s);
			rrc_close(l);

			if (served == 0) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(served != 0);
	}

	for (int i = 0; i < 2; i++) {
		CHECK(rrc_sample(u, "pt_orders", 0, &s) == RRC_OK);
		CHECK(s.found && s.sequence == 1 && s.commit_time_us != 0 && s.payload_tag == 0);
		CHECK(memcmp(s.message_id, id, sizeof(id)) == 0);
		CHECK(s.key_len == 1 && memcmp(s.key, "k", 1) == 0);
		CHECK(s.value_len == 5 && s.value_size == 5 && memcmp(s.value, "hello", 5) == 0);
		CHECK(!s.value_omitted);
		CHECK(s.header_count == 0 && rrc_sample_header(&s, 0, &h) == RRC_ERR_ARG);
		rrc_sample_free(&s);
	}

	/* Headers come back in the order of the publish; the budget counts them before the value. */
	uint8_t long_value[RRC_HEADER_VALUE_MAX];
	rrc_header_t want[RRC_HEADERS_MAX];
	size_t want_count = sample_headers(want, long_value);
	uint32_t held = 1u + 2u;

	for (size_t i = 0; i < want_count; i++) {
		held += (uint32_t) (4u + want[i].name_len + want[i].value_len);
	}

	CHECK(rrc_sample(u, "pt_headers", 0, &s) == RRC_OK);
	CHECK(s.found && !s.value_omitted && s.key_len == 1 && memcmp(s.key, "k", 1) == 0);
	CHECK(s.value_len == 5 && memcmp(s.value, "hello", 5) == 0);
	CHECK(check_sample_headers(&s, want, want_count) == 0);
	CHECK(rrc_sample_header(&s, want_count, &h) == RRC_ERR_ARG);
	CHECK(rrc_sample_header(NULL, 0, &h) == RRC_ERR_ARG);
	CHECK(rrc_sample_header(&s, 0, NULL) == RRC_ERR_ARG);
	rrc_sample_free(&s);
	CHECK(s.header_count == 0 && rrc_sample_header(&s, 0, &h) == RRC_ERR_ARG);

	CHECK(rrc_sample(u, "pt_headers", held + 4u, &s) == RRC_OK);
	CHECK(s.found && s.value_omitted && s.value == NULL && s.value_size == 5);
	CHECK(check_sample_headers(&s, want, want_count) == 0);
	rrc_sample_free(&s);

	CHECK(rrc_sample(u, "pt_headers", held - 1u, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_LIMIT);

	/* A message above the budget has no value, and says how large it is. */
	CHECK(rrc_sample(u, "pt_orders", 3, &s) == RRC_OK);
	CHECK(s.found && s.value_omitted && s.value == NULL && s.value_len == 0 && s.value_size == 5);
	CHECK(s.key_len == 1);
	rrc_sample_free(&s);

	/* No message is not an error. The follower answers BUSY until its data group has the topic. */
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int t = 0; t < 50; t++) {
		memset(&s, 0, sizeof(s));
		rc = rrc_sample(u, "pt_empty", 0, &s);

		if (rc != RRC_ERR_SERVER || rrc_last_server_error(u) != RRC_SRV_BUSY) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	if (rc != RRC_OK || s.found) {
		fprintf(stderr, "sample pt_empty: rc %d, server error %d, found %d\n", (int) rc,
		        (int) rrc_last_server_error(u), s.found);
	}

	CHECK(rc == RRC_OK && !s.found);
	rrc_sample_free(&s);

	CHECK(rrc_sample(u, "pt_missing", 0, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_UNKNOWN_TOPIC);
	CHECK(rrc_sample(a, "pt_orders", 0, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(a) == RRC_SRV_DENIED);

	CHECK(rrc_sample(u, "", 0, &s) == RRC_ERR_ARG);
	CHECK(rrc_sample(u, NULL, 0, &s) == RRC_ERR_ARG);
	CHECK(rrc_sample(u, "pt_orders", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_sample(NULL, "pt_orders", 0, &s) == RRC_ERR_ARG);
	rrc_sample_free(NULL);

	rrc_close(u);
	rrc_close(a);
	return 0;
}

static int test_denied_and_identity(void)
{
	rrc_options_t *o = options(tc_ports[0], "user");
	rrc_conn_t *c = NULL;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_topic_create(c, "audit", NULL, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED);
	rrc_close(c);

	o = options(tc_ports[0], "admin");
	char node_uri[160];

	tc_node_uri(0, node_uri, sizeof(node_uri));
	CHECK(rrc_options_set_server_id(o, node_uri) == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_close(c);

	CHECK(rrc_options_set_server_id(o, TC_NODE_PREFIX "*") == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_OK);
	rrc_close(c);

	CHECK(rrc_options_set_server_id(o, "spiffe://other.test/*") == RRC_OK);
	CHECK(rrc_connect(o, &c) == RRC_ERR_IDENTITY);
	return 0;
}

/* Connect tries times; print the statuses when any is not RRC_ERR_TLS. A race shows as a mix. */
static int always_tls(const rrc_options_t *o, int tries)
{
	int seen[16] = {0};
	int other = 0;

	for (int i = 0; i < tries; i++) {
		rrc_conn_t *c = NULL;
		rrc_status_t st = rrc_connect(o, &c);

		CHECK(c == NULL || st == RRC_OK);
		rrc_close(c);
		seen[(-(int) st) & 15]++;
		other += st != RRC_ERR_TLS;
	}

	if (other > 0) {
		fprintf(stderr, "refused certificate, %d tries:", tries);

		for (int i = 0; i < 16; i++) {
			if (seen[i] > 0) {
				fprintf(stderr, " %s x%d", rrc_strerror((rrc_status_t) -i), seen[i]);
			}
		}

		fprintf(stderr, "\n");
	}

	return other;
}

/* A node that does not trust the client certificate refuses it: a TLS error, never an I/O one. */
static int test_stranger_certificate(void)
{
	rrt_ca_t stranger;
	rrc_options_t *o = options(tc_ports[0], "user");
	rrc_consumer_options_t copts = {0};
	rrc_consumer_t *k = NULL;
	int server_error = -1;
	char ca[160];

	CHECK(rrt_ca_create(&stranger, "rr stranger test ca") == 0);

	int rc = rrt_issue(&stranger, TC_USER, ROOT "/stranger.crt", ROOT "/stranger.key");

	rrt_ca_free(&stranger);
	CHECK(rc == 0);
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_set_tls(o, ROOT "/stranger.crt", ROOT "/stranger.key", ca) == RRC_OK);
	CHECK(always_tls(o, 50) == 0);
	CHECK(rrc_consumer_open(o, "orders", "app", &copts, &k, &server_error) == RRC_ERR_TLS);
	CHECK(k == NULL);

	/* An SSL error that the caller left on this thread does not change the answer. */
	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);
	CHECK(always_tls(o, 1) == 0);
	return 0;
}

static int test_health(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	int state = -1;
	uint32_t reasons = 1;
	rrc_node_t *nodes = NULL;
	size_t count = 0;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_health(c, &state, &reasons) == RRC_OK);
	CHECK(state == RRC_HEALTH_OK && reasons == 0);
	CHECK(rrc_health(c, NULL, NULL) == RRC_OK);
	CHECK(rrc_health(NULL, &state, &reasons) == RRC_ERR_ARG);
	rrc_close(c);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_health(c, &state, &reasons) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED);
	CHECK(rrc_node_list(c, &nodes, &count) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED);
	rrc_close(c);

	/*
	 * Any node answers with every member, founded on its own row only. Peers show up once their
	 * reports arrive.
	 */
	for (int n = 0; n < TC_NODES; n++) {
		o = options(tc_ports[n], "admin");
		CHECK(rrc_connect(o, &c) == RRC_OK);

		for (int t = 0; t < 150; t++) {
			int ok = 0;
			int founded = 0;

			CHECK(rrc_node_list(c, &nodes, &count) == RRC_OK);

			for (size_t i = 0; i < count; i++) {
				ok += nodes[i].state == RRC_HEALTH_OK;
				founded += nodes[i].founded;
			}

			if (ok == TC_NODES && founded == 1) {
				break;
			}

			rrc_node_free(nodes);
			nodes = NULL;
			rr_clock_sleep_ms(100);
		}

		CHECK(nodes != NULL && count == TC_NODES);

		int leaders = 0;
		int selves = 0;

		for (size_t i = 0; i < count; i++) {
			leaders += nodes[i].leader;
			selves += nodes[i].self;
			CHECK(nodes[i].voting && nodes[i].state == RRC_HEALTH_OK && nodes[i].reasons == 0);
			CHECK(nodes[i].founded == nodes[i].self);
		}

		CHECK(leaders == 1 && selves == 1);
		rrc_node_free(nodes);
		nodes = NULL;
		rrc_close(c);
	}

	CHECK(rrc_node_list(NULL, &nodes, &count) == RRC_ERR_ARG);
	return 0;
}

/* Every node lists the same groups, each with one leader that is a voter of the group. */
static int check_groups(const rrc_group_t *g, size_t count)
{
	CHECK(count == 3);
	CHECK(strcmp(g[0].name, RRC_GROUP_CLUSTER_NAME) == 0 && g[0].is_cluster && !g[0].is_default);
	CHECK(strcmp(g[1].name, RRC_GROUP_DEFAULT_NAME) == 0 && g[1].is_default && !g[1].is_cluster);
	CHECK(strcmp(g[2].name, "billing") == 0 && !g[2].is_cluster && !g[2].is_default);
	CHECK(g[0].topic_count == 0 && g[2].topic_count == 1);

	for (size_t i = 0; i < count; i++) {
		int leaders = 0;
		int selves = 0;

		CHECK(g[i].hosted && !g[i].degraded && g[i].txlog_bytes > 0);
		CHECK(g[i].zone[0] == '\0' && g[i].tag_count == 0);
		CHECK(g[i].member_count == TC_NODES && g[i].members != NULL);
		CHECK(i == 0 || g[i].members == g[i - 1].members + g[i - 1].member_count);
		CHECK(i > 0 || (const void *) g[0].members == (const void *) (g + count));

		for (size_t k = 0; k < g[i].member_count; k++) {
			const rrc_node_t *m = &g[i].members[k];

			CHECK(m->voting && m->state == RRC_HEALTH_OK);
			leaders += m->leader;
			selves += m->self;

			if (m->leader) {
				CHECK(m->id == g[i].leader_id && m->port == g[i].leader_port);
				CHECK(strcmp(m->host, g[i].leader_host) == 0);
			}
		}

		CHECK(leaders == 1 && selves == 1);
	}

	return 0;
}

static int test_group_list(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_group_t *groups = NULL;
	size_t count = 0;
	rrc_topic_options_t topic = {.group = "billing", .create_group = 1};

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(create_until_ok(c, "invoices", &topic, NULL) == 0);
	CHECK(rrc_group_list(NULL, &groups, &count) == RRC_ERR_ARG);
	CHECK(rrc_group_list(c, NULL, &count) == RRC_ERR_ARG);
	CHECK(rrc_group_list(c, &groups, NULL) == RRC_ERR_ARG);
	rrc_group_free(NULL);
	rrc_close(c);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_group_list(c, &groups, &count) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED && groups == NULL);
	rrc_close(c);

	/* The new group elects and its members report: poll until every group is whole. */
	for (int n = 0; n < TC_NODES; n++) {
		int healthy = 0;

		o = options(tc_ports[n], "admin");
		CHECK(rrc_connect(o, &c) == RRC_OK);

		for (int t = 0; t < 150 && !healthy; t++) {
			CHECK(rrc_group_list(c, &groups, &count) == RRC_OK);
			healthy = 1;

			for (size_t i = 0; i < count; i++) {
				healthy &= !groups[i].degraded && groups[i].member_count == TC_NODES;
			}

			if (!healthy) {
				rrc_group_free(groups);
				groups = NULL;
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(groups != NULL && check_groups(groups, count) == 0);
		CHECK(groups[0].leader_port == tc_ports[tc_cluster_leader()]);
		rrc_group_free(groups);
		groups = NULL;
		rrc_close(c);
	}

	return 0;
}

#ifdef RR_TEST_HOOKS
/* The row of the node with this id in a group, or NULL. */
static const rrc_node_t *member_of(const rrc_group_t *g, int32_t id)
{
	for (size_t i = 0; i < g->member_count; i++) {
		if (g->members[i].id == id) {
			return &g->members[i];
		}
	}

	return NULL;
}

/* 1 when node 1 lists billing as degraded with node id marked, and the default group without. */
static int marked(rrc_conn_t *other, int32_t id, int want)
{
	rrc_group_t *groups = NULL;
	size_t count = 0;
	int ok = 0;

	if (rrc_group_list(other, &groups, &count) != RRC_OK) {
		return 0;
	}

	if (count == 3) {
		const rrc_node_t *in_default = member_of(&groups[1], id);
		const rrc_node_t *in_billing = member_of(&groups[2], id);
		uint32_t reasons = want ? RRC_HEALTH_GROUP_NOT_OPEN : 0u;

		ok = in_default != NULL && in_billing != NULL && !groups[1].degraded &&
		     groups[2].degraded == want && groups[2].hosted && in_billing->group_not_open == want &&
		     in_default->group_not_open == 0 && in_billing->reasons == reasons &&
		     in_default->reasons == reasons &&
		     in_billing->state == (want ? RRC_HEALTH_DEGRADED : RRC_HEALTH_OK);
	}

	rrc_group_free(groups);
	return ok;
}

/* Billing (group 2) closed on node 0: its health, its group list and the rows on node 1 say so. */
static int test_group_not_open(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *self = NULL;
	rrc_conn_t *other = NULL;
	rrc_node_t *nodes = NULL;
	rrc_group_t *groups = NULL;
	size_t count = 0;
	uint32_t reasons = 0;
	int32_t id = 0;
	int state = -1;
	int seen = 0;

	CHECK(rrc_connect(o, &self) == RRC_OK);
	o = options(tc_ports[1], "admin");
	CHECK(rrc_connect(o, &other) == RRC_OK);
	CHECK(rrc_node_list(self, &nodes, &count) == RRC_OK);

	for (size_t i = 0; i < count; i++) {
		id = nodes[i].self ? nodes[i].id : id;
	}

	rrc_node_free(nodes);
	CHECK(id != 0 && marked(other, id, 0));
	rr_server_test_hold_group(tc_srv[0], 2);
	rr_server_test_close_group(tc_srv[0], 2);

	for (int t = 0; t < 300 && !seen; t++) {
		CHECK(rrc_health(self, &state, &reasons) == RRC_OK);
		seen = state == RRC_HEALTH_DEGRADED && reasons == RRC_HEALTH_GROUP_NOT_OPEN &&
		       marked(other, id, 1);
		rr_clock_sleep_ms(seen ? 0 : 100);
	}

	CHECK(seen);
	CHECK(rrc_group_list(self, &groups, &count) == RRC_OK && count == 3);
	CHECK(groups[2].degraded && !groups[2].hosted && groups[2].member_count == 0);
	CHECK(!groups[1].degraded && groups[1].hosted);
	rrc_group_free(groups);
	CHECK(rrc_node_list(other, &nodes, &count) == RRC_OK);

	for (size_t i = 0; i < count; i++) {
		CHECK(nodes[i].group_not_open == 0);
		CHECK(nodes[i].reasons == (nodes[i].id == id ? RRC_HEALTH_GROUP_NOT_OPEN : 0u));
	}

	rrc_node_free(nodes);
	rr_server_test_hold_group(tc_srv[0], 0);
	seen = 0;

	for (int t = 0; t < 300 && !seen; t++) {
		CHECK(rrc_health(self, &state, &reasons) == RRC_OK);
		seen = state == RRC_HEALTH_OK && reasons == 0 && marked(other, id, 0);
		rr_clock_sleep_ms(seen ? 0 : 100);
	}

	CHECK(seen);

	/* After the reopen the wait can end on an old report of another leader: transfer again. */
	int32_t leader = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&now) == RR_OK);

	for (uint64_t end = now + rrt_ms(30000) * 1000u; leader != id && now < end;) {
		rrc_status_t rc = rrc_leader_transfer(other, "billing", "127.0.0.1", tc_ports[0], NULL);

		CHECK(rc == RRC_OK || rc == RRC_ERR_SERVER || rc == RRC_ERR_REDIRECTS);

		if (rc == RRC_OK) {
			rc = rrc_group_wait_leader(other, "billing", id, 5000, &leader);
			CHECK(rc == RRC_OK || rc == RRC_ERR_TIMEOUT);
		} else {
			int err = rrc_last_server_error(other);
			bool retry = rc != RRC_ERR_SERVER || err == RRC_SRV_NOT_CAUGHT_UP ||
			             err == RRC_SRV_BUSY || err == RRC_SRV_NO_LEADER;

			if (!retry) {
				fprintf(stderr, "billing transfer: %s, server error %d\n", rrc_strerror(rc), err);
			}

			CHECK(retry);
		}

		if (leader != id) {
			rr_clock_sleep_ms(100);
		}

		CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	}

	if (leader != id) {
		fprintf(stderr, "billing: node %d leads, wanted %d\n", (int) leader, (int) id);
	}

	CHECK(leader == id);
	rrc_close(other);
	rrc_close(self);
	return 0;
}
#endif

/* Start a transfer and wait for its end on the same connection. 0 when node leads. */
static int transfer_and_wait(rrc_conn_t *c, const char *group, const char *host, uint16_t port,
                             int32_t *node)
{
	rrc_leader_transfer_t t = {0};
	int32_t leader = 0;
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int attempt = 0; attempt < 100; attempt++) {
		rc = rrc_leader_transfer(c, group, host, port, &t);

		if (!(rc == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_BUSY)) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	CHECK(rc == RRC_OK && t.node_id > 0 && t.term > 0);
	CHECK(rrc_group_wait_leader(c, group, t.node_id, 5000, &leader) == RRC_OK);
	CHECK(leader == t.node_id);
	*node = leader;
	return 0;
}

static int index_of_id(int32_t id)
{
	for (int i = 0; i < TC_NODES; i++) {
		int32_t nid = 0;

		if (rr_crypto_node_id("127.0.0.1", tc_ports[i], &nid) == RR_OK && nid == id) {
			return i;
		}
	}

	return -1;
}

static int test_leader_transfer(void)
{
	rrc_options_t *o = options(tc_ports[0], "user");
	rrc_conn_t *c = NULL;
	rrc_leader_transfer_t t = {0};
	int32_t node = 0;
	int32_t leader = 0;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_leader_transfer(c, "default", NULL, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED);
	rrc_close(c);

	o = options(tc_ports[0], "admin");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_leader_transfer(NULL, "default", NULL, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_leader_transfer(c, NULL, NULL, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_leader_transfer(c, "", NULL, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_leader_transfer(c, "default", "127.0.0.1", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_leader_transfer(c, "default", NULL, 7, NULL) == RRC_ERR_ARG);
	CHECK(rrc_group_wait_leader(c, "default", 0, 10, &leader) == RRC_ERR_ARG);
	CHECK(rrc_leader_transfer(c, "nope", NULL, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_FOUND);
	CHECK(rrc_group_wait_leader(c, "nope", 5, 10, &leader) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_FOUND);
	CHECK(rrc_leader_transfer(c, "default", "127.0.0.1", 9, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_MEMBER);

	/* The leader picks the voter; then a named voter of the cluster group; then a data group. */
	CHECK(transfer_and_wait(c, "default", NULL, 0, &node) == 0);
	CHECK(index_of_id(node) == tc_leader());

	int from = tc_cluster_leader();
	int to = (from + 1) % TC_NODES;

	CHECK(from >= 0);
	CHECK(transfer_and_wait(c, RRC_GROUP_CLUSTER_NAME, "127.0.0.1", tc_ports[to], &node) == 0);
	CHECK(index_of_id(node) == to && tc_cluster_leader() == to);
	CHECK(transfer_and_wait(c, "billing", "127.0.0.1", tc_ports[from], &node) == 0);
	CHECK(index_of_id(node) == from);

	/* A voter that already leads is no error. */
	CHECK(rrc_leader_transfer(c, "billing", "127.0.0.1", tc_ports[from], &t) == RRC_OK);
	CHECK(t.node_id == node);

	/* A stopped voter misses the entries after it: it is refused, and the pick skips it. */
	int victim = (to + 1) % TC_NODES;
	rrc_topic_options_t topic = {0};

	rrc_close(c);
	tc_stop_node(victim);
	o = options(tc_ports[to], "admin");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(create_until_ok(c, "after-stop", &topic, NULL) == 0);
	CHECK(rrc_leader_transfer(c, RRC_GROUP_CLUSTER_NAME, "127.0.0.1", tc_ports[victim], NULL) ==
	      RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_CAUGHT_UP);
	CHECK(transfer_and_wait(c, RRC_GROUP_CLUSTER_NAME, NULL, 0, &node) == 0);
	CHECK(index_of_id(node) != victim && tc_cluster_leader() == index_of_id(node));
	rrc_close(c);
	return 0;
}

int main(void)
{
	int rc;
	rr_ext_manager_t *ext = NULL;
	rr_ext_spec_t specs[2] = {{.path = EXT_COMMANDS}, {.path = EXT_VALIDATE}};

	rr_log_set_level(RR_LOG_ERROR);

	if (rr_ext_load(specs, 2, NULL, &ext) != RR_OK) {
		fprintf(stderr, "FAIL load of the test extension\n");
		return 1;
	}

	rc = tc_setup(ROOT);

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_library_basics();
	}

	if (rc == 0) {
		rc = test_options();
	}

	if (rc == 0) {
		rc = test_create_and_redirect();
	}

	if (rc == 0) {
		rc = test_drop();
	}

	if (rc == 0) {
		rc = test_alter();
	}

	if (rc == 0) {
		rc = test_ext();
	}

	if (rc == 0) {
		rc = test_ext_call();
	}

	if (rc == 0) {
		rc = test_reject();
	}

	if (rc == 0) {
		rc = test_publish();
	}

	if (rc == 0) {
		rc = test_sample();
	}

	if (rc == 0) {
		rc = test_denied_and_identity();
	}

	if (rc == 0) {
		rc = test_stranger_certificate();
	}

	if (rc == 0) {
		rc = test_health();
	}

	if (rc == 0) {
		rc = test_group_list();
	}

#ifdef RR_TEST_HOOKS
	if (rc == 0) {
		rc = test_group_not_open();
	}
#endif

	if (rc == 0) {
		rc = test_leader_transfer();
	}

	tc_stop();
	rr_ext_unload(ext);
	printf(rc == 0 ? "client: all tests passed\n" : "client: FAILED\n");
	return rc;
}
