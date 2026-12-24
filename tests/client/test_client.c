/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/net/protocol.h"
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

/* Each new object: NULL refused, a bad value refused, the limit of each list held. */
static int test_admin_objects(void)
{
	char name[RRC_EXT_NAME_MAX + 2];
	char principal[RRC_ACL_PRINCIPAL_MAX + 2];
	char topic[RRC_ACL_TOPIC_MAX + 2];
	char host[RRC_NODE_HOST_MAX + 2];
	rrc_topic_options_t *t = NULL;
	rrc_topic_change_t *ch = NULL;
	rrc_topic_ext_change_t *ex = NULL;
	rrc_acl_batch_t *b = NULL;
	rrc_node_addrs_t *a = NULL;
	rrc_found_settings_t *fs = NULL;

	rrc_topic_options_free(NULL);
	rrc_topic_change_free(NULL);
	rrc_topic_ext_change_free(NULL);
	rrc_acl_batch_free(NULL);
	rrc_node_addrs_free(NULL);
	rrc_found_settings_free(NULL);
	rrc_found_wait_free(NULL);
	CHECK(rrc_topic_options_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_new(NULL) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_new(NULL) == RRC_ERR_ARG);

	CHECK(rrc_topic_options_set_partitions(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_max_message_bytes(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_segment_bytes(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_retention_ms(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_encryption(NULL, RRC_ENC_ON) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_add_extension(NULL, "x") == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_force(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(NULL, "g", 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_new(&t) == RRC_OK && t != NULL);
	CHECK(rrc_topic_options_set_encryption(t, RRC_ENC_OFF) == RRC_OK);
	CHECK(rrc_topic_options_set_encryption(t, RRC_ENC_OFF + 1u) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(t, NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(t, "Bad Name", 0) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(t, "", 0) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(t, NULL, 0) == RRC_OK);
	CHECK(rrc_topic_options_set_group(t, "g1", 1) == RRC_OK);
	memset(name, 'e', sizeof(name));
	name[RRC_EXT_NAME_MAX + 1] = '\0';
	CHECK(rrc_topic_options_add_extension(t, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_add_extension(t, "") == RRC_ERR_ARG);
	CHECK(rrc_topic_options_add_extension(t, name) == RRC_ERR_ARG);
	name[RRC_EXT_NAME_MAX] = '\0';

	for (size_t i = 0; i < RRC_EXTS_MAX; i++) {
		CHECK(rrc_topic_options_add_extension(t, name) == RRC_OK);
	}

	CHECK(rrc_topic_options_add_extension(t, "ninth") == RRC_ERR_ARG);
	rrc_topic_options_free(t);

	CHECK(rrc_topic_change_set_expected_version(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_set_retention_ms(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_set_max_message_bytes(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_set_segment_bytes(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_new(&ch) == RRC_OK && ch != NULL);
	CHECK(rrc_topic_change_set_expected_version(ch, 0) == RRC_ERR_ARG);
	CHECK(rrc_topic_change_set_expected_version(ch, 1) == RRC_OK);
	rrc_topic_change_free(ch);

	CHECK(rrc_topic_ext_change_set_expected_version(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_enable(NULL, "x") == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_disable(NULL, "x") == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_set_force(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_new(&ex) == RRC_OK && ex != NULL);
	CHECK(rrc_topic_ext_change_set_expected_version(ex, 0) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_enable(ex, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_enable(ex, "") == RRC_ERR_ARG);
	name[RRC_EXT_NAME_MAX] = 'e';
	CHECK(rrc_topic_ext_change_disable(ex, name) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_enable(ex, "on") == RRC_OK);
	CHECK(rrc_topic_ext_change_enable(ex, "on") == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_disable(ex, "on") == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_disable(ex, "off") == RRC_OK);
	CHECK(rrc_topic_ext_change_enable(ex, "off") == RRC_ERR_ARG);

	for (size_t i = 1; i < RRC_EXTS_MAX; i++) {
		snprintf(name, sizeof(name), "on%zu", i);
		CHECK(rrc_topic_ext_change_enable(ex, name) == RRC_OK);
	}

	CHECK(rrc_topic_ext_change_enable(ex, "ninth") == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_disable(ex, "more") == RRC_OK);
	rrc_topic_ext_change_free(ex);

	/* An ACL row passes the check of the server or stays out of the batch. */
	memset(principal, 'p', sizeof(principal));
	principal[RRC_ACL_PRINCIPAL_MAX + 1] = '\0';
	memset(topic, 't', sizeof(topic));
	topic[RRC_ACL_TOPIC_MAX + 1] = '\0';
	CHECK(rrc_acl_batch_add(NULL, RRC_ACL_ADD, "p", "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_new(&b) == RRC_OK && b != NULL);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, NULL, "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "", "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "p", NULL, RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "p", "t", 0) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "p", "t", 16) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, 9, "p", "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE_PRINCIPAL, "p", "t", 0) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE_PRINCIPAL, "p", NULL, RRC_ACL_CONSUME) ==
	      RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, principal, "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "p", topic, RRC_ACL_CONSUME) == RRC_ERR_ARG);
	principal[RRC_ACL_PRINCIPAL_MAX] = '\0';
	topic[RRC_ACL_TOPIC_MAX] = '\0';
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, principal, topic, RRC_ACL_CONSUME) == RRC_OK);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE_PRINCIPAL, "p", NULL, 0) == RRC_OK);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE_PRINCIPAL, "p", "", 0) == RRC_OK);

	for (size_t i = 3; i < RRC_ACL_BATCH_MAX; i++) {
		CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE, "p", "t", RRC_ACL_ADMIN) == RRC_OK);
	}

	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, "p", "t", RRC_ACL_CONSUME) == RRC_ERR_ARG);
	rrc_acl_batch_free(b);

	/* An address is checked when it is added: a bad one, a repeat and the 17th stay out. */
	memset(host, 'h', sizeof(host));
	host[RRC_NODE_HOST_MAX + 1] = '\0';
	CHECK(rrc_node_addrs_add(NULL, "127.0.0.1", 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_new(&a) == RRC_OK && a != NULL);
	CHECK(rrc_node_addrs_add(a, NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_add(a, "", 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_add(a, host, 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_add(a, "bad host", 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_add(a, "127.0.0.1", 0) == RRC_ERR_ARG);
	host[RRC_NODE_HOST_MAX] = '\0';
	CHECK(rrc_node_addrs_add(a, host, 1) == RRC_OK);
	CHECK(rrc_node_addrs_add(a, host, 1) == RRC_ERR_ARG);
	CHECK(rrc_node_addrs_add(a, host, 2) == RRC_OK);

	for (uint16_t i = 2; i < RRC_NODE_ADDRS_MAX; i++) {
		CHECK(rrc_node_addrs_add(a, "127.0.0.1", (uint16_t) (1000u + i)) == RRC_OK);
	}

	CHECK(rrc_node_addrs_add(a, "127.0.0.1", 999) == RRC_ERR_ARG);
	rrc_node_addrs_free(a);

	/* Founding settings take the range of the wire table; the defaults are what new() holds. */
	const rrc_cluster_settings_t *d = rrc_cluster_settings_defaults();

	CHECK(d != NULL && d == rrc_cluster_settings_defaults());
	CHECK(d->max_frame_bytes == RR_NET_MAX_FRAME_BYTES_DEFAULT);
	CHECK(d->max_inflight_appends == RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT);
	CHECK(d->min_voters == RR_NET_MIN_VOTERS_DEFAULT && d->max_groups == RR_NET_MAX_GROUPS_DEFAULT);
	CHECK(rrc_found_settings_set_max_frame_bytes(NULL, d->max_frame_bytes) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_inflight_appends(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_min_voters(NULL, 3) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_groups(NULL, 1) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_new(&fs) == RRC_OK && fs != NULL);
	CHECK(rrc_found_settings_set_max_frame_bytes(fs, RRC_MAX_FRAME_BYTES_MIN - 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_frame_bytes(fs, RRC_MAX_FRAME_BYTES_MAX + 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_frame_bytes(fs, RRC_MAX_FRAME_BYTES_MIN) == RRC_OK);
	CHECK(rrc_found_settings_set_max_frame_bytes(fs, RRC_MAX_FRAME_BYTES_MAX) == RRC_OK);
	CHECK(rrc_found_settings_set_max_inflight_appends(fs, RRC_MAX_INFLIGHT_APPENDS_MIN - 1u) ==
	      RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_inflight_appends(fs, RRC_MAX_INFLIGHT_APPENDS_MAX + 1u) ==
	      RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_inflight_appends(fs, RRC_MAX_INFLIGHT_APPENDS_MAX) == RRC_OK);
	CHECK(rrc_found_settings_set_min_voters(fs, RRC_MIN_VOTERS_MIN - 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_min_voters(fs, RRC_MIN_VOTERS_MAX + 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_min_voters(fs, RRC_MIN_VOTERS_MAX) == RRC_OK);
	CHECK(rrc_found_settings_set_max_groups(fs, RRC_MAX_GROUPS_MIN - 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_groups(fs, RRC_MAX_GROUPS_MAX + 1u) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_max_groups(fs, RRC_MAX_GROUPS_MIN) == RRC_OK);
	rrc_found_settings_free(fs);
	return 0;
}

/* 1 when a create was not taken and is tried again after a pause, else 0 after a report. */
static int create_again(rrc_conn_t *c, rrc_status_t rc)
{
	int code = rc == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (rc != RRC_ERR_REDIRECTS && code != RRC_SRV_BUSY && code != RRC_SRV_NO_LEADER) {
		fprintf(stderr, "create failed: %s (%d)\n", rrc_strerror(rc), rrc_last_server_error(c));
		return 0;
	}

	rr_clock_sleep_ms(50);
	return 1;
}

/* The group needs a moment to elect: the test retries what was not taken. */
static int create_until_ok(rrc_conn_t *c, const char *name, const tc_topic_t *t,
                           const rrc_topic_created_t **out)
{
	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = tc_topic_create(c, name, t, out);

		if (rc == RRC_OK) {
			return 0;
		}

		if (!create_again(c, rc)) {
			return 1;
		}
	}

	return 1;
}

/* create_until_ok with an options object of the library. */
static int create_opts_until_ok(rrc_conn_t *c, const char *name, const rrc_topic_options_t *t,
                                const rrc_topic_created_t **out)
{
	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = rrc_topic_create(c, name, t, out);

		if (rc == RRC_OK) {
			return 0;
		}

		if (!create_again(c, rc)) {
			return 1;
		}
	}

	return 1;
}

static int test_create_and_redirect(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_conn_t *f = NULL;
	const rrc_topic_created_t *made = NULL;
	tc_topic_t t = {0};
	int leader;
	int follower;

	t.partitions = 2;
	t.encryption = RRC_ENC_OFF;
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_server_info(c)->session_id != 0 && rrc_server_info(c)->max_message_bytes > 0);
	CHECK(create_until_ok(c, "orders", &t, &made) == 0);
	CHECK(made->topic_id == 1 && made->log_index > 0);

	leader = tc_cluster_leader();
	CHECK(leader >= 0);
	CHECK(rrc_peer_port(c) == tc_ports[leader]);

	/* A connection to a follower follows the redirect to the leader. */
	follower = (leader + 1) % TC_NODES;
	o = options(tc_ports[follower], "admin");
	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(rrc_peer_port(f) == tc_ports[follower]);
	CHECK(create_until_ok(f, "payments", NULL, &made) == 0);
	CHECK(made->topic_id == 2);
	CHECK(rrc_peer_port(f) == tc_ports[leader]);
	CHECK(strcmp(rrc_peer_host(f), "127.0.0.1") == 0);

	/* The name is taken: a server error with the code, and the connection stays usable. */
	CHECK(tc_topic_create(f, "orders", &t, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_TOPIC_EXISTS);

	/* Bad names and options never reach the wire. */
	CHECK(tc_topic_create(f, "", NULL, NULL) == RRC_ERR_ARG);
	CHECK(tc_topic_create(f, "__cursors", NULL, NULL) == RRC_ERR_ARG);
	CHECK(tc_topic_create(f, "ok", &(tc_topic_t) {.encryption = 9}, NULL) == RRC_ERR_ARG);
	CHECK(tc_topic_create(NULL, "ok", NULL, NULL) == RRC_ERR_ARG);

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
	const rrc_topic_drop_info_t *dry = NULL;
	const rrc_topic_drop_info_t *done = NULL;
	const rrc_topic_created_t *made = NULL;
	rrc_topic_list_t *list = NULL;

	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(rrc_topic_drop(f, "payments", 1, 0, &dry) == RRC_OK);
	CHECK(dry->topic_id == 2 && dry->partitions > 0 && dry->messages == 0 && dry->bytes > 0);
	CHECK(dry->log_index == 0 && dry->consumers == 0 && dry->staged_txns == 0);
	CHECK(rrc_peer_port(f) == tc_ports[tc_leader()]);

	/* The dry run left the topic in place. */
	CHECK(rrc_topic_list(f, "payments", &list) == RRC_OK && rrc_topic_list_count(list) == 1);
	rrc_topic_list_free(list);

	CHECK(rrc_topic_drop(f, "nothing", 1, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);
	CHECK(rrc_topic_drop(f, "", 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(f, "__cursors", 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(NULL, "payments", 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_drop(f, NULL, 0, 0, NULL) == RRC_ERR_ARG);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_topic_drop(u, "payments", 0, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);

	CHECK(rrc_topic_drop(f, "payments", 0, 0, &done) == RRC_OK);
	CHECK(done->topic_id == 2 && done->log_index > 0);
	CHECK(rrc_topic_list(f, "payments", &list) == RRC_OK && rrc_topic_list_count(list) == 0);
	rrc_topic_list_free(list);
	CHECK(rrc_topic_drop(f, "payments", 0, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	/* The id is not used again. */
	CHECK(create_until_ok(f, "payments", NULL, &made) == 0 && made->topic_id == 3);
	rrc_close(f);
	return 0;
}

/* The numbers of the topic, and its group when group (RRC_TOPIC_NAME_MAX + 1 bytes) is not NULL. */
static int read_topic(rrc_conn_t *c, const char *name, rrc_topic_info_t *out, char *group)
{
	rrc_topic_list_t *list = NULL;

	CHECK(rrc_topic_list(c, name, &list) == RRC_OK && rrc_topic_list_count(list) == 1);
	*out = *rrc_topic_list_at(list, 0);

	if (group != NULL) {
		snprintf(group, RRC_TOPIC_NAME_MAX + 1u, "%s", out->group);
	}

	out->name = NULL;
	out->group = NULL;
	out->extensions = NULL;
	rrc_topic_list_free(list);
	return 0;
}

/* A change of one setting (an RRC_ALTER_* bit) at a version, built for one call. */
static rrc_status_t alter_one(rrc_conn_t *c, const char *name, uint32_t version, uint32_t bit,
                              uint64_t value, int dry_run, int confirm,
                              const rrc_topic_alter_info_t **out)
{
	rrc_topic_change_t *ch = NULL;
	rrc_status_t st = rrc_topic_change_new(&ch);

	if (st == RRC_OK) {
		st = rrc_topic_change_set_expected_version(ch, version);
	}

	if (st == RRC_OK && bit == RRC_ALTER_RETENTION) {
		st = rrc_topic_change_set_retention_ms(ch, value);
	} else if (st == RRC_OK && bit == RRC_ALTER_MAX_MESSAGE) {
		st = rrc_topic_change_set_max_message_bytes(ch, (uint32_t) value);
	} else if (st == RRC_OK && bit == RRC_ALTER_SEGMENT) {
		st = rrc_topic_change_set_segment_bytes(ch, value);
	}

	if (st == RRC_OK) {
		st = rrc_topic_alter(c, name, ch, dry_run, confirm, out);
	}

	rrc_topic_change_free(ch);
	return st;
}

/* A change needs the version it read, and a reduction needs the confirmation. */
static int test_alter(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_info_t t;
	const rrc_topic_alter_info_t *info = NULL;
	rrc_topic_change_t *empty = NULL;
	const uint32_t ret = RRC_ALTER_RETENTION;
	const uint32_t seg = RRC_ALTER_SEGMENT;

	CHECK(rrc_connect(o, &f) == RRC_OK);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.settings_version == 1 && t.retention_ms == 0);

	/* A dry run, answered by the leader of the topic's group, reports the change and keeps it. */
	CHECK(alter_one(f, "orders", 1, ret, 3600000, 1, 0, &info) == RRC_OK);
	CHECK(info->topic_id == t.topic_id && info->settings_version == 1 && info->log_index == 0);
	CHECK(info->changed == RRC_ALTER_RETENTION && info->reductions == RRC_ALTER_RETENTION);
	CHECK(info->old_retention_ms == 0 && info->new_retention_ms == 3600000);
	CHECK(info->old_segment_bytes == t.segment_bytes && info->new_segment_bytes == t.segment_bytes);
	CHECK(rrc_peer_port(f) == tc_ports[tc_leader()]);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.settings_version == 1 && t.retention_ms == 0);

	/* A reduction without the confirmation is refused, with it the change is made. */
	CHECK(alter_one(f, "orders", 1, ret, 3600000, 0, 0, &info) == RRC_ERR_SERVER && info == NULL);
	CHECK(rrc_last_server_error(f) == RRC_SRV_CONFIRM_REQUIRED);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.settings_version == 1);
	CHECK(alter_one(f, "orders", 1, ret, 3600000, 0, 1, &info) == RRC_OK);
	CHECK(info->log_index > 0 && info->settings_version == 2);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.settings_version == 2 &&
	      t.retention_ms == 3600000);

	/* The old version is stale now. */
	CHECK(alter_one(f, "orders", 1, ret, 3600000, 0, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_TOPIC_VERSION);

	/* Raising a value needs no confirmation. The same values again change nothing. */
	uint64_t twice = t.segment_bytes * 2u;

	CHECK(alter_one(f, "orders", 2, seg, twice, 0, 0, &info) == RRC_OK);
	CHECK(info->log_index > 0 && info->settings_version == 3 && info->reductions == 0);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.segment_bytes == twice);
	CHECK(alter_one(f, "orders", 3, seg, twice, 0, 0, &info) == RRC_OK);
	CHECK(info->log_index == 0 && info->changed == 0 && info->settings_version == 3);

	/* For ever is not a reduction. */
	CHECK(alter_one(f, "orders", 3, ret, 0, 0, 0, &info) == RRC_OK && info->settings_version == 4);
	CHECK(read_topic(f, "orders", &t, NULL) == 0 && t.retention_ms == 0 && t.settings_version == 4);

	CHECK(alter_one(f, "nothing", 4, ret, 0, 1, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	/* A change with no setting, or no version, never reaches the wire. */
	CHECK(rrc_topic_change_new(&empty) == RRC_OK);
	CHECK(rrc_topic_alter(f, "orders", empty, 0, 0, &info) == RRC_ERR_ARG && info == NULL);
	CHECK(rrc_topic_change_set_expected_version(empty, 4) == RRC_OK);
	CHECK(rrc_topic_alter(f, "orders", empty, 0, 0, NULL) == RRC_ERR_ARG);
	rrc_topic_change_free(empty);
	empty = NULL;
	CHECK(rrc_topic_change_new(&empty) == RRC_OK);
	CHECK(rrc_topic_change_set_segment_bytes(empty, twice) == RRC_OK);
	CHECK(rrc_topic_alter(f, "orders", empty, 0, 0, NULL) == RRC_ERR_ARG);
	rrc_topic_change_free(empty);
	CHECK(rrc_topic_alter(f, "orders", NULL, 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(alter_one(f, "__cursors", 4, ret, 0, 0, 0, NULL) == RRC_ERR_ARG);
	CHECK(alter_one(NULL, "orders", 4, ret, 0, 0, 0, NULL) == RRC_ERR_ARG);

	/* Out of range values reach the server and are refused there. */
	CHECK(alter_one(f, "orders", 4, seg, 0, 0, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_BAD_REQUEST);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(alter_one(u, "orders", 4, ret, 1000, 0, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(alter_one(u, "nothing", 4, ret, 1000, 1, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);
	rrc_close(f);
	return 0;
}

/* An extension change at version 1 that enables name, built for one call. */
static rrc_topic_ext_change_t *enable_one(const char *name)
{
	rrc_topic_ext_change_t *ch = NULL;

	if (rrc_topic_ext_change_new(&ch) != RRC_OK ||
	    rrc_topic_ext_change_set_expected_version(ch, 1) != RRC_OK ||
	    rrc_topic_ext_change_enable(ch, name) != RRC_OK) {
		rrc_topic_ext_change_free(ch);
		return NULL;
	}

	return ch;
}

/* A new cluster leader answers BUSY until it applied an entry of its term: wait that out. */
static rrc_status_t ext_settled(rrc_conn_t *c, const char *name, const rrc_topic_ext_change_t *ch,
                                int dry_run, const rrc_topic_ext_info_t **out)
{
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int attempt = 0; attempt < 100; attempt++) {
		rc = rrc_topic_ext(c, name, ch, dry_run, out);

		if (!(rc == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_BUSY)) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	if (rc == RRC_ERR_SERVER && rrc_last_server_error(c) != RRC_SRV_EXT_MISSING) {
		fprintf(stderr, "extension change refused with server code %d\n", rrc_last_server_error(c));
	}

	return rc;
}

/* No node has the extension, so a change is refused and a create leaves no topic. */
static int test_ext(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_list_t *list = NULL;
	const char *one[] = {"nothere"};
	rrc_topic_ext_change_t *ch = enable_one("nothere");
	rrc_topic_ext_change_t *bad = enable_one("Bad Name");
	rrc_topic_ext_change_t *empty = NULL;
	const rrc_topic_ext_info_t *info = NULL;
	tc_topic_t opts = {.extensions = one, .extension_count = 1};

	CHECK(ch != NULL && bad != NULL);
	CHECK(rrc_connect(o, &f) == RRC_OK);

	CHECK(ext_settled(f, "orders", ch, 1, &info) == RRC_ERR_SERVER && info == NULL);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_topic_ext(f, "orders", ch, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_peer_port(f) == tc_ports[tc_cluster_leader()]);

	CHECK(rrc_topic_ext(f, "nothing", ch, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_UNKNOWN_TOPIC);

	CHECK(tc_topic_create(f, "withext", &opts, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(f) == RRC_SRV_EXT_MISSING);
	CHECK(rrc_topic_list(f, "withext", &list) == RRC_OK && rrc_topic_list_count(list) == 0);
	rrc_topic_list_free(list);

	/* Bad arguments, no name or no version, and a name the wire refuses never reach it. */
	CHECK(rrc_topic_ext(f, "orders", NULL, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext(NULL, "orders", ch, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext(f, "__cursors", ch, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_new(&empty) == RRC_OK);
	CHECK(rrc_topic_ext(f, "orders", empty, 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_topic_ext_change_set_expected_version(empty, 1) == RRC_OK);
	CHECK(rrc_topic_ext(f, "orders", empty, 0, NULL) == RRC_ERR_ARG);
	rrc_topic_ext_change_free(empty);
	empty = NULL;
	CHECK(rrc_topic_ext_change_new(&empty) == RRC_OK);
	CHECK(rrc_topic_ext_change_disable(empty, "nothere") == RRC_OK);
	CHECK(rrc_topic_ext(f, "orders", empty, 0, NULL) == RRC_ERR_ARG);
	rrc_topic_ext_change_free(empty);
	CHECK(rrc_topic_ext(f, "orders", bad, 0, NULL) == RRC_ERR_ARG);
	one[0] = "Bad Name";
	CHECK(tc_topic_create(f, "withext", &opts, NULL) == RRC_ERR_ARG);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_topic_ext(u, "orders", ch, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_topic_ext(u, "nothing", ch, 1, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(u);
	rrc_close(f);
	rrc_topic_ext_change_free(bad);
	rrc_topic_ext_change_free(ch);
	return 0;
}

/* One message, committed. The checks come from the server. */
static int test_ext_call(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	tc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_topic_ext_change_t *ch = enable_one("test_cmds");
	const rrc_ext_result_t *res = NULL;
	uint8_t *reply = NULL;
	size_t reply_len = 0;
	uint64_t version = 0;
	rrc_acl_list_t *rules = NULL;
	static uint8_t big[RRC_EXT_BODY_MAX + 1u];

	memset(big, 'z', sizeof(big));
	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "ec_orders", NULL, NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "ec_*");
	row.rule.actions = RRC_ACL_CONSUME;
	CHECK(tc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "ec_x", RRC_ACL_CONSUME) == 0);
	CHECK(ch != NULL && rrc_topic_ext_change_set_force(ch, 1) == RRC_OK);
	CHECK(rrc_topic_ext(a, "ec_orders", ch, 0, NULL) == RRC_OK);
	rrc_topic_ext_change_free(ch);

	/* Through a follower: the library follows the redirect to the leader. */
	o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_ext_call(u, "test_cmds", "echo", "ec_orders", "hello", 5, &reply, &reply_len, &res) ==
	      RRC_OK);
	CHECK(rrc_peer_port(u) == tc_ports[tc_cluster_leader()]);
	CHECK(res->code == 0 && res->text[0] == '\0' && reply_len == 5 &&
	      memcmp(reply, "hello", 5) == 0);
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
	CHECK(res->code == 7 && strncmp(res->text, "bad thing ", 10) == 0 && reply == NULL);

	/* The server refuses: no right, no such op, not enabled, no such topic. */
	CHECK(rrc_ext_call(u, "test_cmds", "fail", "", NULL, 0, NULL, NULL, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(rrc_ext_call(a, "test_cmds", "nope", NULL, NULL, 0, NULL, NULL, &res) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(a) == RRC_SRV_EXT_UNKNOWN_OP && res == NULL);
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

/* A refused setting keeps the value set before it, and a string is copied when it is set. */
static int kept_and_copied(rrc_conn_t *c)
{
	char group[16];
	char principal[64];
	rrc_topic_options_t *t = NULL;
	rrc_acl_batch_t *b = NULL;
	char topic_group[RRC_TOPIC_NAME_MAX + 1];
	rrc_topic_info_t info;
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	const rrc_topic_created_t *made = NULL;
	const rrc_acl_changed_t *changed = NULL;
	const rrc_topic_drop_info_t *dry = NULL;

	snprintf(group, sizeof(group), "kept_group");
	CHECK(rrc_topic_options_new(&t) == RRC_OK);
	CHECK(rrc_topic_options_set_partitions(t, 2) == RRC_OK);
	CHECK(rrc_topic_options_set_retention_ms(t, 5000) == RRC_OK);
	CHECK(rrc_topic_options_set_encryption(t, RRC_ENC_OFF) == RRC_OK);
	CHECK(rrc_topic_options_set_encryption(t, RRC_ENC_OFF + 1u) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_set_group(t, group, 1) == RRC_OK);
	CHECK(rrc_topic_options_set_group(t, "Bad Name", 0) == RRC_ERR_ARG);
	CHECK(rrc_topic_options_add_extension(t, "") == RRC_ERR_ARG);
	memset(group, 'x', sizeof(group) - 1u);
	CHECK(create_opts_until_ok(c, "kept_one", t, &made) == 0 && made->topic_id > 0);
	CHECK(read_topic(c, "kept_one", &info, topic_group) == 0);
	CHECK(info.partitions == 2 && info.retention_ms == 5000 && info.encrypted == 0);
	CHECK(strcmp(topic_group, "kept_group") == 0 && info.extension_count == 0);
	CHECK(rrc_topic_drop(c, "kept_one", 1, 0, &dry) == RRC_OK);
	CHECK(strcmp(dry->group, "kept_group") == 0);

	/* One object serves a second call: the group now exists, so the topic joins it. */
	CHECK(rrc_topic_options_set_group(t, "kept_group", 0) == RRC_OK);
	CHECK(create_opts_until_ok(c, "kept_two", t, &made) == 0);
	CHECK(read_topic(c, "kept_two", &info, topic_group) == 0 &&
	      strcmp(topic_group, "kept_group") == 0);
	rrc_topic_options_free(t);
	CHECK(rrc_topic_drop(c, "kept_one", 0, 0, &dry) == RRC_OK && dry->group[0] == '\0');
	CHECK(rrc_topic_drop(c, "kept_two", 0, 0, &dry) == RRC_OK);
	CHECK(strcmp(dry->group, "kept_group") == 0);

	snprintf(principal, sizeof(principal), "spiffe://rr.test/kept");
	CHECK(rrc_acl_list(c, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	CHECK(rrc_acl_batch_new(&b) == RRC_OK);
	CHECK(rrc_acl_change(c, version, b, &changed) == RRC_ERR_ARG && changed == NULL);
	CHECK(rrc_acl_change(c, version, NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, principal, "kept_*", RRC_ACL_CONSUME) == RRC_OK);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, principal, "kept_*", 0) == RRC_ERR_ARG);
	memset(principal, 'x', sizeof(principal) - 1u);
	CHECK(rrc_acl_change(c, version, b, &changed) == RRC_OK);
	CHECK(changed->version > version && changed->log_index > 0);
	version = changed->version;
	rrc_acl_batch_free(b);
	CHECK(rrc_acl_list(c, "spiffe://rr.test/kept", &rules, &version) == RRC_OK &&
	      rrc_acl_list_count(rules) == 1);
	CHECK(strcmp(rrc_acl_list_at(rules, 0)->topic, "kept_*") == 0 &&
	      rrc_acl_list_at(rules, 0)->actions == RRC_ACL_CONSUME);
	rrc_acl_list_free(rules);

	b = NULL;
	CHECK(rrc_acl_batch_new(&b) == RRC_OK);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_REMOVE_PRINCIPAL, "spiffe://rr.test/kept", NULL, 0) ==
	      RRC_OK);
	CHECK(rrc_acl_change(c, version, b, NULL) == RRC_OK);
	rrc_acl_batch_free(b);
	return 0;
}

/* The joiner, a founding prepare and a wait, against a cluster that is founded already. */
static int found_calls(rrc_conn_t *c, const rrc_options_t *o)
{
	const rrc_found_joiner_t *j = NULL;
	const rrc_cluster_settings_t *now = NULL;
	rrc_found_settings_t *fs = NULL;
	rrc_node_addrs_t *list = NULL;
	rrc_node_addrs_t *dead = NULL;
	rrc_found_wait_t *w = NULL;
	uint32_t digest = 0;
	uint16_t gone = rrt_port_reserve();

	CHECK(rrc_cluster_settings(c, &now) == RRC_OK && now->min_voters >= RRC_MIN_VOTERS_MIN);
	CHECK(rrc_cluster_settings(NULL, &now) == RRC_ERR_ARG && now == NULL);

	/* A listed node changes nothing; a node that is not there still gives the result. */
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", tc_ports[1], &j) == RRC_OK);
	CHECK(j != NULL && j->prepared == 0 && j->server_error == RRC_SRV_NONE);
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", gone, &j) == RRC_ERR_IO);
	CHECK(j != NULL && j->prepared == 0 && j->voters == TC_NODES);
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", gone, NULL) == RRC_ERR_IO);
	CHECK(rrc_found_joiner(c, o, "127.0.0.1", 0, &j) == RRC_ERR_ARG && j == NULL);

	/* A prepare needs min_voters within the voters; a member refuses the rest. */
	CHECK(rrc_found_settings_new(&fs) == RRC_OK && rrc_node_addrs_new(&list) == RRC_OK);

	for (int i = 0; i < TC_NODES; i++) {
		CHECK(rrc_node_addrs_add(list, "127.0.0.1", tc_ports[i]) == RRC_OK);
	}

	CHECK(rrc_found_settings_set_min_voters(fs, TC_NODES + 1u) == RRC_OK);
	CHECK(rrc_found_prepare(c, TC_NODES, fs, list, &digest) == RRC_ERR_ARG);
	CHECK(rrc_found_settings_set_min_voters(fs, TC_NODES) == RRC_OK);
	CHECK(rrc_found_prepare(c, TC_NODES, fs, list, &digest) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_NOT_FORMING);
	rrc_found_settings_free(fs);

	/* The founded cluster passes the wait; a node that is not there times out with a result. */
	CHECK(rrc_found_wait(o, list, 10000, &w) == RRC_OK && w != NULL);
	CHECK(w->leader_view && w->founded && w->answered == (1u << TC_NODES) - 1u);
	rrc_found_wait_free(w);
	w = NULL;
	CHECK(rrc_node_addrs_new(&dead) == RRC_OK);
	CHECK(rrc_node_addrs_add(dead, "127.0.0.1", tc_ports[0]) == RRC_OK);
	CHECK(rrc_node_addrs_add(dead, "127.0.0.1", tc_ports[1]) == RRC_OK);
	CHECK(rrc_node_addrs_add(dead, "127.0.0.1", gone) == RRC_OK);
	CHECK(rrc_found_wait(o, dead, 0, &w) == RRC_ERR_TIMEOUT && w != NULL);
	CHECK(w->answered == 3u && w->leader_known && (w->listed & 4u) == 0);
	rrc_found_wait_free(w);
	CHECK(rrc_found_wait(o, dead, 0, NULL) == RRC_ERR_ARG);
	rrc_node_addrs_free(dead);
	rrc_node_addrs_free(list);
	return 0;
}

/* NULL lists, an index past the end and a NULL free are safe for each kind. */
static int list_edges(void)
{
	char marker = 0;
	rrc_topic_list_t *t = NULL;
	rrc_node_list_t *n = NULL;
	rrc_group_list_t *g = NULL;
	rrc_acl_list_t *a = NULL;

	CHECK(rrc_topic_list_count(t) == 0 && rrc_topic_list_at(t, 0) == NULL);
	CHECK(rrc_node_list_count(n) == 0 && rrc_node_list_at(n, 0) == NULL);
	CHECK(rrc_group_list_count(g) == 0 && rrc_group_list_at(g, 0) == NULL);
	CHECK(rrc_acl_list_count(a) == 0 && rrc_acl_list_at(a, 0) == NULL);
	CHECK(rrc_group_member(NULL, 0) == NULL);
	rrc_topic_list_sort_by_name(NULL);
	rrc_topic_list_free(NULL);
	rrc_node_list_free(NULL);
	rrc_group_list_free(NULL);
	rrc_acl_list_free(NULL);

	/* A failed call clears *out: each starts from a pointer that is not NULL. */
	t = (rrc_topic_list_t *) (void *) &marker;
	n = (rrc_node_list_t *) (void *) &marker;
	g = (rrc_group_list_t *) (void *) &marker;
	a = (rrc_acl_list_t *) (void *) &marker;
	CHECK(rrc_topic_list(NULL, NULL, &t) == RRC_ERR_ARG && t == NULL);
	CHECK(rrc_node_list(NULL, &n) == RRC_ERR_ARG && n == NULL);
	CHECK(rrc_group_list(NULL, &g) == RRC_ERR_ARG && g == NULL);
	CHECK(rrc_acl_list(NULL, NULL, &a, NULL) == RRC_ERR_ARG && a == NULL);
	return 0;
}

/* Every member of every group is a row of the node list, by id. */
static int members_listed(const rrc_group_list_t *groups, const rrc_node_list_t *nodes)
{
	for (size_t i = 0; i < rrc_group_list_count(groups); i++) {
		const rrc_group_t *g = rrc_group_list_at(groups, i);

		CHECK(rrc_group_member(g, g->member_count) == NULL);

		for (size_t k = 0; k < g->member_count; k++) {
			const rrc_node_t *m = rrc_group_member(g, k);
			int found = 0;

			CHECK(m != NULL && m->host != NULL && (m->port != 0 || m->host[0] == '\0'));

			for (size_t j = 0; j < rrc_node_list_count(nodes); j++) {
				found += rrc_node_list_at(nodes, j)->id == m->id;
			}

			CHECK(found == 1);
		}
	}

	return 0;
}

/* Lists belong to the caller: they outlive the next request and the connection. */
static int test_list_objects(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_topic_list_t *topics = NULL;
	rrc_topic_list_t *none = NULL;
	rrc_node_list_t *nodes = NULL;
	rrc_group_list_t *groups = NULL;
	rrc_acl_list_t *rules = NULL;
	rrc_acl_list_t *empty = NULL;
	rrc_acl_batch_t *b = NULL;
	rrc_topic_ext_change_t *ch = enable_one("test_valid");
	char name[RRC_TOPIC_NAME_MAX + 1];
	char group[RRC_TOPIC_NAME_MAX + 1];
	char principal[RRC_ACL_PRINCIPAL_MAX + 1];
	uint64_t version = 0;
	tc_topic_t opts = {.group = group, .create_group = 1};

	CHECK(list_edges() == 0 && ch != NULL);
	memset(name, 'n', sizeof(name) - 1u);
	name[sizeof(name) - 1u] = '\0';
	memset(group, 'g', sizeof(group) - 1u);
	group[sizeof(group) - 1u] = '\0';
	snprintf(principal, sizeof(principal), "spiffe://rr.test/");
	memset(principal + strlen(principal), 'p', sizeof(principal) - 1u - strlen(principal));
	principal[sizeof(principal) - 1u] = '\0';

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_topic_list(c, NULL, NULL) == RRC_ERR_ARG);
	CHECK(rrc_node_list(c, NULL) == RRC_ERR_ARG);
	CHECK(rrc_group_list(c, NULL) == RRC_ERR_ARG);
	CHECK(rrc_acl_list(c, NULL, NULL, &version) == RRC_ERR_ARG);

	/* Ids in the order lo_b, lo_a, then the long name: the sort puts them by name. */
	CHECK(create_until_ok(c, "lo_b", NULL, NULL) == 0);
	CHECK(create_until_ok(c, "lo_a", NULL, NULL) == 0);
	CHECK(create_until_ok(c, name, &opts, NULL) == 0);
	CHECK(rrc_topic_ext_change_set_force(ch, 1) == RRC_OK);
	CHECK(rrc_topic_ext(c, "lo_a", ch, 0, NULL) == RRC_OK);
	rrc_topic_ext_change_free(ch);
	CHECK(rrc_acl_list(c, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	rules = NULL;
	CHECK(rrc_acl_batch_new(&b) == RRC_OK);
	CHECK(rrc_acl_batch_add(b, RRC_ACL_ADD, principal, "lo_*", RRC_ACL_CONSUME) == RRC_OK);
	CHECK(rrc_acl_change(c, version, b, NULL) == RRC_OK);
	rrc_acl_batch_free(b);

	/* An empty answer is a list, not NULL; a refused pattern leaves *out NULL. */
	CHECK(rrc_topic_list(c, "lo_none*", &none) == RRC_OK && none != NULL);
	CHECK(rrc_topic_list_count(none) == 0 && rrc_topic_list_at(none, 0) == NULL);
	rrc_topic_list_sort_by_name(none);
	topics = none;
	CHECK(rrc_topic_list(c, "a b", &topics) == RRC_ERR_ARG && topics == NULL);
	CHECK(rrc_acl_list(c, "spiffe://rr.test/nobody", &empty, NULL) == RRC_OK && empty != NULL);
	CHECK(rrc_acl_list_count(empty) == 0 && rrc_acl_list_at(empty, 0) == NULL);

	/* Four lists alive at once on one connection, read after more requests and the close. */
	CHECK(rrc_topic_list(c, "*", &topics) == RRC_OK);
	CHECK(rrc_acl_list(c, principal, &rules, &version) == RRC_OK && version > 0);
	CHECK(rrc_node_list(c, &nodes) == RRC_OK);
	CHECK(rrc_group_list(c, &groups) == RRC_OK);
	CHECK(rrc_health(c, NULL, NULL) == RRC_OK);
	rrc_close(c);

	size_t count = rrc_topic_list_count(topics);
	const rrc_topic_info_t *last = rrc_topic_list_at(topics, count - 1u);

	CHECK(count >= 3 && rrc_topic_list_at(topics, count) == NULL);
	CHECK(strcmp(last->name, name) == 0 && strcmp(last->group, group) == 0);
	CHECK(last->extension_count == 0 && last->extensions == NULL);
	CHECK(strcmp(rrc_topic_list_at(topics, count - 3u)->name, "lo_b") == 0);
	rrc_topic_list_sort_by_name(topics);

	for (size_t i = 1; i < count; i++) {
		CHECK(strcmp(rrc_topic_list_at(topics, i - 1u)->name, rrc_topic_list_at(topics, i)->name) <
		      0);
	}

	for (size_t i = 0; i < count; i++) {
		const rrc_topic_info_t *t = rrc_topic_list_at(topics, i);

		CHECK(t->name != NULL && t->group != NULL);

		if (strcmp(t->name, "lo_a") == 0) {
			CHECK(t->extension_count == 1 && strcmp(t->extensions[0], "test_valid") == 0);
			CHECK(strcmp(t->group, RRC_GROUP_DEFAULT_NAME) == 0);
		}
	}

	CHECK(rrc_acl_list_count(rules) == 1 && rrc_acl_list_at(rules, 1) == NULL);
	CHECK(strcmp(rrc_acl_list_at(rules, 0)->principal, principal) == 0);
	CHECK(strcmp(rrc_acl_list_at(rules, 0)->topic, "lo_*") == 0);
	CHECK(rrc_acl_list_at(rules, 0)->actions == RRC_ACL_CONSUME);

	CHECK(rrc_node_list_count(nodes) == TC_NODES && rrc_node_list_at(nodes, TC_NODES) == NULL);
	CHECK(rrc_group_list_count(groups) == 4 && rrc_group_list_at(groups, 4) == NULL);
	CHECK(strcmp(rrc_group_list_at(groups, 3)->name, group) == 0);
	CHECK(members_listed(groups, nodes) == 0);

	rrc_topic_list_free(none);
	rrc_topic_list_free(topics);
	rrc_acl_list_free(empty);
	rrc_acl_list_free(rules);
	rrc_node_list_free(nodes);
	rrc_group_list_free(groups);
	return 0;
}

/* A result is read through its pointer until the next request; a failure leaves it NULL. */
static int test_admin_results(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	const rrc_topic_created_t *made = NULL;
	const rrc_topic_drop_info_t *dry = NULL;
	const rrc_ext_result_t *res = NULL;
	uint32_t first = 0;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(create_until_ok(c, "ptr_one", NULL, &made) == 0);
	first = made->topic_id;
	CHECK(create_until_ok(c, "ptr_two", NULL, &made) == 0 && made->topic_id == first + 1u);
	CHECK(tc_topic_create(c, "ptr_two", NULL, &made) == RRC_ERR_SERVER && made == NULL);
	CHECK(tc_topic_create(c, "", NULL, &made) == RRC_ERR_ARG && made == NULL);

	/* The group of a drop is a string of the result: "" when the group stays. */
	CHECK(rrc_topic_drop(c, "ptr_two", 1, 0, &dry) == RRC_OK && dry->topic_id == first + 1u);
	CHECK(dry->group != NULL && dry->group[0] == '\0');
	CHECK(rrc_topic_drop(c, "nothing", 1, 0, &dry) == RRC_ERR_SERVER && dry == NULL);

	/* The text of a handler error is a string of the result, gone on a failure. */
	CHECK(rrc_ext_call(c, "test_cmds", "fail", NULL, NULL, 0, NULL, NULL, &res) == RRC_OK);
	CHECK(res->code == 7 && strncmp(res->text, "bad thing ", 10) == 0);
	CHECK(rrc_ext_call(c, "test_cmds", "nope", NULL, NULL, 0, NULL, NULL, &res) == RRC_ERR_SERVER &&
	      res == NULL);

	CHECK(kept_and_copied(c) == 0);
	CHECK(found_calls(c, o) == 0);
	rrc_close(c);
	return 0;
}

/* A validate hook rejects: the status, the extension, the code and the text come back. */
static int test_reject(void)
{
	rrc_options_t *o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	tc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_topic_ext_change_t *ch = enable_one("test_valid");
	const rrc_rejection_t *j = NULL;
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	uint8_t id1[RRC_ID_BYTES] = {5, 1};
	uint8_t id2[RRC_ID_BYTES] = {5, 2};
	uint8_t id3[RRC_ID_BYTES] = {5, 3};
	int result = -1;

	rrc_options_t *ao = options(tc_ports[0], "admin");

	CHECK(rrc_connect(ao, &a) == RRC_OK);
	CHECK(create_until_ok(a, "vr_orders", NULL, NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "vr_*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(tc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "vr_x", RRC_ACL_PUBLISH) == 0);
	CHECK(ch != NULL && rrc_topic_ext_change_set_force(ch, 1) == RRC_OK);
	CHECK(rrc_topic_ext(a, "vr_orders", ch, 0, NULL) == RRC_OK);
	rrc_topic_ext_change_free(ch);

	CHECK(rrc_connect(o, &u) == RRC_OK);
	CHECK(rrc_last_rejection(u)->code == 0 && strcmp(rrc_last_rejection(u)->ext, "") == 0);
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
	j = rrc_last_rejection(u);
	CHECK(j->code == 0 && strcmp(j->ext, "") == 0 && strcmp(j->text, "") == 0);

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
	tc_topic_t small = {.max_message_bytes = 16, .encryption = RRC_ENC_OFF};
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	tc_acl_row_t row = {.op = RRC_ACL_ADD};
	uint8_t id[RRC_ID_BYTES] = {1, 2, 3};
	uint8_t other[RRC_ID_BYTES] = {9, 9, 9};
	uint8_t third[RRC_ID_BYTES] = {7, 7, 7};
	uint8_t zero[RRC_ID_BYTES] = {0};
	int result = -1;

	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "pt_orders", NULL, NULL) == 0);
	CHECK(create_until_ok(a, "pt_tiny", &small, NULL) == 0);
	CHECK(create_until_ok(a, "pt_headers", NULL, NULL) == 0);

	CHECK(rrc_acl_list(a, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pt_*");
	row.rule.actions = RRC_ACL_PUBLISH;
	CHECK(tc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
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
	rrc_acl_list_t *rules = NULL;
	uint64_t version = 0;
	tc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_sample_t *s = NULL;
	rrc_header_t h;
	uint8_t id[RRC_ID_BYTES] = {1, 2, 3};

	CHECK(rrc_connect(o, &a) == RRC_OK);
	CHECK(create_until_ok(a, "pt_empty", &(tc_topic_t) {.encryption = RRC_ENC_OFF}, NULL) == 0);
	CHECK(rrc_acl_list(a, NULL, &rules, &version) == RRC_OK);
	rrc_acl_list_free(rules);
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "pt_*");
	row.rule.actions = RRC_ACL_CONSUME;
	CHECK(tc_acl_change(a, version, &row, 1, NULL) == RRC_OK);
	CHECK(tc_wait_allowed(TC_USER, "pt_x", RRC_ACL_CONSUME) == 0);

	/* Through a follower, and the same message on every call. */
	o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "user");
	CHECK(rrc_connect(o, &u) == RRC_OK);

	/* A follower applies the new rule a little after the leader. */
	for (int t = 0; t < 50; t++) {
		rrc_status_t rc = rrc_sample(u, "pt_orders", 0, &s);

		if (rc != RRC_ERR_SERVER || rrc_last_server_error(u) != RRC_SRV_DENIED) {
			CHECK(rc == RRC_OK);
			rrc_sample_free(s);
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
			CHECK(rrc_sample(l, "pt_orders", 0, &s) == RRC_OK && s != NULL);
			served = rrc_peer_port(l) != tc_ports[tc_leader()] ? rrc_peer_port(l) : 0;
			rrc_sample_free(s);
			rrc_close(l);

			if (served == 0) {
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(served != 0);
	}

	for (int i = 0; i < 2; i++) {
		CHECK(rrc_sample(u, "pt_orders", 0, &s) == RRC_OK);
		CHECK(s != NULL && s->sequence == 1 && s->commit_time_us != 0 && s->payload_tag == 0);
		CHECK(memcmp(s->message_id, id, sizeof(id)) == 0);
		CHECK(s->key_len == 1 && memcmp(s->key, "k", 1) == 0);
		CHECK(s->value_len == 5 && s->value_size == 5 && memcmp(s->value, "hello", 5) == 0);
		CHECK(!s->value_omitted);
		CHECK(s->header_count == 0 && rrc_sample_header(s, 0, &h) == RRC_ERR_ARG);
		rrc_sample_free(s);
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
	CHECK(s != NULL && !s->value_omitted && s->key_len == 1 && memcmp(s->key, "k", 1) == 0);
	CHECK(s->value_len == 5 && memcmp(s->value, "hello", 5) == 0);
	CHECK(check_sample_headers(s, want, want_count) == 0);
	CHECK(rrc_sample_header(s, want_count, &h) == RRC_ERR_ARG);
	CHECK(rrc_sample_header(NULL, 0, &h) == RRC_ERR_ARG);
	CHECK(rrc_sample_header(s, 0, NULL) == RRC_ERR_ARG);
	rrc_sample_free(s);

	CHECK(rrc_sample(u, "pt_headers", held + 4u, &s) == RRC_OK);
	CHECK(s != NULL && s->value_omitted && s->value == NULL && s->value_size == 5);
	CHECK(check_sample_headers(s, want, want_count) == 0);
	rrc_sample_free(s);

	CHECK(rrc_sample(u, "pt_headers", held - 1u, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_LIMIT);

	/* A message above the budget has no value, and says how large it is. */
	CHECK(rrc_sample(u, "pt_orders", 3, &s) == RRC_OK);
	CHECK(s != NULL && s->value_omitted && s->value == NULL && s->value_len == 0 &&
	      s->value_size == 5);
	CHECK(s->key_len == 1);
	rrc_sample_free(s);

	/* No message is not an error. The follower answers BUSY until its data group has the topic. */
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int t = 0; t < 50; t++) {
		rc = rrc_sample(u, "pt_empty", 0, &s);

		if (rc != RRC_ERR_SERVER || rrc_last_server_error(u) != RRC_SRV_BUSY) {
			break;
		}

		rr_clock_sleep_ms(100);
	}

	if (rc != RRC_OK || s != NULL) {
		fprintf(stderr, "sample pt_empty: rc %d, server error %d, found %d\n", (int) rc,
		        (int) rrc_last_server_error(u), s != NULL);
	}

	CHECK(rc == RRC_OK && s == NULL);
	rrc_sample_free(s);

	CHECK(rrc_sample(u, "pt_missing", 0, &s) == RRC_ERR_SERVER && s == NULL);
	CHECK(rrc_last_server_error(u) == RRC_SRV_UNKNOWN_TOPIC);
	CHECK(rrc_sample(a, "pt_orders", 0, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(a) == RRC_SRV_DENIED);

	CHECK(rrc_sample(u, "", 0, &s) == RRC_ERR_ARG && s == NULL);
	CHECK(rrc_sample(u, NULL, 0, &s) == RRC_ERR_ARG);
	CHECK(rrc_sample(u, "pt_orders", 0, NULL) == RRC_ERR_ARG);
	CHECK(rrc_sample(NULL, "pt_orders", 0, &s) == RRC_ERR_ARG);
	rrc_sample_free(NULL);

	/* A sample is the caller's: it outlives the next request and the connection. */
	CHECK(rrc_sample(u, "pt_orders", 0, &s) == RRC_OK && s != NULL);
	CHECK(rrc_sample(u, "pt_missing", 0, NULL) == RRC_ERR_ARG);

	rrc_sample_t *other = s;

	CHECK(rrc_sample(u, "pt_missing", 0, &other) == RRC_ERR_SERVER && other == NULL);
	rrc_close(u);
	u = NULL;
	CHECK(s->value_len == 5 && memcmp(s->value, "hello", 5) == 0);
	rrc_sample_free(s);

	rrc_close(u);
	rrc_close(a);
	return 0;
}

static int test_denied_and_identity(void)
{
	rrc_options_t *o = options(tc_ports[0], "user");
	rrc_conn_t *c = NULL;

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(tc_topic_create(c, "audit", NULL, NULL) == RRC_ERR_SERVER);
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
	rrc_consumer_options_t *copts = NULL;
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
	CHECK(rrc_consumer_options_new(&copts) == RRC_OK);
	CHECK(rrc_consumer_open(o, "orders", "app", copts, &k, &server_error) == RRC_ERR_TLS);
	rrc_consumer_options_free(copts);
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
	rrc_node_list_t *nodes = NULL;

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
	CHECK(rrc_node_list(c, &nodes) == RRC_ERR_SERVER && nodes == NULL);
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

			CHECK(rrc_node_list(c, &nodes) == RRC_OK);

			for (size_t i = 0; i < rrc_node_list_count(nodes); i++) {
				ok += rrc_node_list_at(nodes, i)->state == RRC_HEALTH_OK;
				founded += rrc_node_list_at(nodes, i)->founded;
			}

			if (ok == TC_NODES && founded == 1) {
				break;
			}

			rrc_node_list_free(nodes);
			nodes = NULL;
			rr_clock_sleep_ms(100);
		}

		CHECK(nodes != NULL && rrc_node_list_count(nodes) == TC_NODES);

		int leaders = 0;
		int selves = 0;

		for (size_t i = 0; i < rrc_node_list_count(nodes); i++) {
			const rrc_node_t *nd = rrc_node_list_at(nodes, i);

			leaders += nd->leader;
			selves += nd->self;
			CHECK(nd->voting && nd->state == RRC_HEALTH_OK && nd->reasons == 0);
			CHECK(nd->founded == nd->self);
		}

		CHECK(leaders == 1 && selves == 1);
		rrc_node_list_free(nodes);
		nodes = NULL;
		rrc_close(c);
	}

	CHECK(rrc_node_list(NULL, &nodes) == RRC_ERR_ARG);
	return 0;
}

/* Every node lists the same groups, each with one leader that is a voter of the group. */
static int check_groups(const rrc_group_list_t *list)
{
	CHECK(rrc_group_list_count(list) == 3);

	const rrc_group_t *g0 = rrc_group_list_at(list, 0);
	const rrc_group_t *g1 = rrc_group_list_at(list, 1);
	const rrc_group_t *g2 = rrc_group_list_at(list, 2);

	CHECK(strcmp(g0->name, RRC_GROUP_CLUSTER_NAME) == 0 && g0->is_cluster && !g0->is_default);
	CHECK(strcmp(g1->name, RRC_GROUP_DEFAULT_NAME) == 0 && g1->is_default && !g1->is_cluster);
	CHECK(strcmp(g2->name, "billing") == 0 && !g2->is_cluster && !g2->is_default);
	CHECK(g0->topic_count == 0 && g2->topic_count == 1);

	for (size_t i = 0; i < rrc_group_list_count(list); i++) {
		const rrc_group_t *g = rrc_group_list_at(list, i);
		int leaders = 0;
		int selves = 0;

		CHECK(g->hosted && !g->degraded && g->txlog_bytes > 0);
		CHECK(g->zone[0] == '\0' && g->tag_count == 0 && g->tags == NULL);
		CHECK(g->member_count == TC_NODES && rrc_group_member(g, g->member_count) == NULL);

		for (size_t k = 0; k < g->member_count; k++) {
			const rrc_node_t *m = rrc_group_member(g, k);

			CHECK(m != NULL && m->voting && m->state == RRC_HEALTH_OK);
			leaders += m->leader;
			selves += m->self;

			if (m->leader) {
				CHECK(m->id == g->leader_id && m->port == g->leader_port);
				CHECK(strcmp(m->host, g->leader_host) == 0);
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
	rrc_group_list_t *groups = NULL;
	tc_topic_t topic = {.group = "billing", .create_group = 1};

	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(create_until_ok(c, "invoices", &topic, NULL) == 0);
	CHECK(rrc_group_list(NULL, &groups) == RRC_ERR_ARG);
	CHECK(rrc_group_list(c, NULL) == RRC_ERR_ARG);
	rrc_group_list_free(NULL);
	rrc_close(c);

	o = options(tc_ports[0], "user");
	CHECK(rrc_connect(o, &c) == RRC_OK);
	CHECK(rrc_group_list(c, &groups) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED && groups == NULL);
	rrc_close(c);

	/* The new group elects and its members report: poll until every group is whole. */
	for (int n = 0; n < TC_NODES; n++) {
		int healthy = 0;

		o = options(tc_ports[n], "admin");
		CHECK(rrc_connect(o, &c) == RRC_OK);

		for (int t = 0; t < 150 && !healthy; t++) {
			CHECK(rrc_group_list(c, &groups) == RRC_OK);
			healthy = 1;

			for (size_t i = 0; i < rrc_group_list_count(groups); i++) {
				const rrc_group_t *g = rrc_group_list_at(groups, i);

				healthy &= !g->degraded && g->member_count == TC_NODES;
			}

			if (!healthy) {
				rrc_group_list_free(groups);
				groups = NULL;
				rr_clock_sleep_ms(100);
			}
		}

		CHECK(groups != NULL && check_groups(groups) == 0);
		CHECK(rrc_group_list_at(groups, 0)->leader_port == tc_ports[tc_cluster_leader()]);
		rrc_group_list_free(groups);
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
		if (rrc_group_member(g, i)->id == id) {
			return rrc_group_member(g, i);
		}
	}

	return NULL;
}

/* 1 when node 1 lists billing as degraded with node id marked, and the default group without. */
static int marked(rrc_conn_t *other, int32_t id, int want)
{
	rrc_group_list_t *groups = NULL;
	int ok = 0;

	if (rrc_group_list(other, &groups) != RRC_OK) {
		return 0;
	}

	if (rrc_group_list_count(groups) == 3) {
		const rrc_group_t *def = rrc_group_list_at(groups, 1);
		const rrc_group_t *billing = rrc_group_list_at(groups, 2);
		const rrc_node_t *in_default = member_of(def, id);
		const rrc_node_t *in_billing = member_of(billing, id);
		uint32_t reasons = want ? RRC_HEALTH_GROUP_NOT_OPEN : 0u;

		ok = in_default != NULL && in_billing != NULL && !def->degraded &&
		     billing->degraded == want && billing->hosted && in_billing->group_not_open == want &&
		     in_default->group_not_open == 0 && in_billing->reasons == reasons &&
		     in_default->reasons == reasons &&
		     in_billing->state == (want ? RRC_HEALTH_DEGRADED : RRC_HEALTH_OK);
	}

	rrc_group_list_free(groups);
	return ok;
}

/* Billing (group 2) closed on node 0: its health, its group list and the rows on node 1 say so. */
static int test_group_not_open(void)
{
	rrc_options_t *o = options(tc_ports[0], "admin");
	rrc_conn_t *self = NULL;
	rrc_conn_t *other = NULL;
	rrc_node_list_t *nodes = NULL;
	rrc_group_list_t *groups = NULL;
	uint32_t reasons = 0;
	int32_t id = 0;
	int state = -1;
	int seen = 0;

	CHECK(rrc_connect(o, &self) == RRC_OK);
	o = options(tc_ports[1], "admin");
	CHECK(rrc_connect(o, &other) == RRC_OK);
	CHECK(rrc_node_list(self, &nodes) == RRC_OK);

	for (size_t i = 0; i < rrc_node_list_count(nodes); i++) {
		id = rrc_node_list_at(nodes, i)->self ? rrc_node_list_at(nodes, i)->id : id;
	}

	rrc_node_list_free(nodes);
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
	CHECK(rrc_group_list(self, &groups) == RRC_OK && rrc_group_list_count(groups) == 3);

	const rrc_group_t *billing = rrc_group_list_at(groups, 2);

	CHECK(billing->degraded && !billing->hosted && billing->member_count == 0);
	CHECK(rrc_group_member(billing, 0) == NULL);
	CHECK(!rrc_group_list_at(groups, 1)->degraded && rrc_group_list_at(groups, 1)->hosted);
	rrc_group_list_free(groups);
	CHECK(rrc_node_list(other, &nodes) == RRC_OK);

	for (size_t i = 0; i < rrc_node_list_count(nodes); i++) {
		const rrc_node_t *nd = rrc_node_list_at(nodes, i);

		CHECK(nd->group_not_open == 0);
		CHECK(nd->reasons == (nd->id == id ? RRC_HEALTH_GROUP_NOT_OPEN : 0u));
	}

	rrc_node_list_free(nodes);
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
	const rrc_leader_transfer_t *t = NULL;
	int32_t leader = 0;
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int attempt = 0; attempt < 100; attempt++) {
		rc = rrc_leader_transfer(c, group, host, port, &t);

		if (!(rc == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_BUSY)) {
			break;
		}

		rr_clock_sleep_ms(50);
	}

	CHECK(rc == RRC_OK && t->node_id > 0 && t->term > 0);

	int32_t target = t->node_id;

	CHECK(rrc_group_wait_leader(c, group, target, 5000, &leader) == RRC_OK);
	CHECK(leader == target);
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
	const rrc_leader_transfer_t *t = NULL;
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
	CHECK(t->node_id == node);

	/* A stopped voter misses the entries after it: it is refused, and the pick skips it. */
	int victim = (to + 1) % TC_NODES;
	tc_topic_t topic = {0};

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
		rc = test_admin_objects();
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
		rc = test_list_objects();
	}

	if (rc == 0) {
		rc = test_admin_results();
	}

	if (rc == 0) {
		rc = test_leader_transfer();
	}

	tc_stop();
	rr_ext_unload(ext);
	printf(rc == 0 ? "client: all tests passed\n" : "client: FAILED\n");
	return rc;
}
