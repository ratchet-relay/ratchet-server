/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "testcluster.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/acl_groups"
#define DATA 1u
#define CLUSTER 0u

static int connect_as(const char *who, int node, rrc_conn_t **c)
{
	static char cert[160];
	static char key[160];
	static char ca[160];
	rrc_options_t *o = NULL;

	tc_cert_path(who, cert, sizeof(cert));
	tc_key_path(who, key, sizeof(key));
	tc_ca_path(ca, sizeof(ca));
	CHECK(rrc_options_new(&o) == RRC_OK);
	CHECK(rrc_options_set_node(o, "127.0.0.1", tc_ports[node]) == RRC_OK);
	CHECK(rrc_options_set_tls(o, cert, key, ca) == RRC_OK);
	CHECK(rrc_options_set_timeout_ms(o, 5000) == RRC_OK);

	rrc_status_t st = rrc_connect(o, c);

	rrc_options_free(o);
	return st == RRC_OK ? 0 : 1;
}

/* Cut the leader off from its group until another node leads it, then let it back. */
static int move_leader(uint32_t group, int from)
{
	int next = -1;

	rr_server_test_cut_group(tc_srv[from], group, true);

	for (int t = 0; t < 1200 && next < 0; t++) {
		for (int i = 0; i < TC_NODES; i++) {
			next = i != from && tc_leads(i, group) ? i : next;
		}

		rr_clock_sleep_ms(25);
	}

	rr_server_test_cut_group(tc_srv[from], group, false);

	for (int t = 0; t < 1200 && tc_leads(from, group); t++) {
		rr_clock_sleep_ms(25);
	}

	return next >= 0 && !tc_leads(from, group) ? 0 : 1;
}

static int make_data_leader(int node)
{
	for (int round = 0; round < 30 && !tc_leads(node, DATA); round++) {
		int from = tc_leader();

		if (from >= 0 && from != node) {
			CHECK(move_leader(DATA, from) == 0);
		}
	}

	return tc_leads(node, DATA) ? 0 : 1;
}

static int split_leaders(int *data, int *cluster)
{
	for (int t = 0; t < 1200 && (tc_leader() < 0 || tc_cluster_leader() < 0); t++) {
		rr_clock_sleep_ms(25);
	}

	if (tc_leader() == tc_cluster_leader()) {
		CHECK(move_leader(CLUSTER, tc_cluster_leader()) == 0);
	}

	*data = tc_leader();
	*cluster = tc_cluster_leader();
	return *data >= 0 && *cluster >= 0 && *data != *cluster ? 0 : 1;
}

/* Retries what a new leader answers while it catches up. */
static int create(rrc_conn_t *c, const char *name)
{
	rrc_topic_options_t t = {.encryption = RRC_ENC_OFF};
	rrc_status_t rc = RRC_ERR_SERVER;

	for (int i = 0; i < 600 && rc != RRC_OK; i++) {
		rc = rrc_topic_create(c, name, &t, NULL);
		rr_clock_sleep_ms(rc == RRC_OK ? 0 : 50);
	}

	return rc == RRC_OK ? 0 : 1;
}

static int grant(rrc_conn_t *c, const char *topic)
{
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;

	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "%s", topic);
	row.rule.actions = RRC_ACL_PUBLISH | RRC_ACL_CONSUME;
	CHECK(rrc_acl_list(c, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	CHECK(rrc_acl_change(c, version, &row, 1, NULL) == RRC_OK);
	return tc_wait_allowed(TC_USER, topic, RRC_ACL_PUBLISH);
}

/* The rule commits on one leader, and the publish is checked on the other. */
static int test_split_leaders(void)
{
	uint8_t id[RRC_ID_BYTES] = {1};
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	int data = -1;
	int cluster = -1;

	CHECK(split_leaders(&data, &cluster) == 0);
	CHECK(connect_as("admin", data, &a) == 0 && connect_as("user", data, &u) == 0);
	CHECK(create(a, "split") == 0);
	CHECK(rrc_publish(u, "split", id, NULL, 0, "x", 1, NULL, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_DENIED);
	CHECK(grant(a, "split") == 0);
	CHECK(rrc_publish(u, "split", id, NULL, 0, "x", 1, NULL, 0, NULL) == RRC_OK);
	rrc_close(a);
	rrc_close(u);
	return 0;
}

/*
 * A topic is dropped and made again while one node hears only the data group. That node still has
 * the rule of the old topic, and must not use it for the new one.
 */
static int test_stale_rules(void)
{
	uint8_t id[RRC_ID_BYTES] = {2};
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;
	rrc_conn_t *l = NULL;
	rrc_topic_info_t *topics = NULL;
	rrc_sample_t s;
	size_t count = 0;
	int data = -1;
	int cluster = -1;
	uint32_t old = 0;
	uint32_t now = 0;

	CHECK(split_leaders(&data, &cluster) == 0);

	int cut = TC_NODES - data - cluster;

	CHECK(connect_as("admin", cluster, &a) == 0);
	CHECK(create(a, "reuse") == 0 && grant(a, "reuse") == 0);

	for (int t = 0; t < 1200 && tc_topic_find(cut, "reuse", &old) != RR_OK; t++) {
		rr_clock_sleep_ms(25);
	}

	CHECK(old != 0);
	rr_server_test_cut_group(tc_srv[cut], CLUSTER, true);
	CHECK(rrc_topic_drop(a, "reuse", 0, NULL) == RRC_OK);
	CHECK(create(a, "reuse") == 0);

	for (int t = 0; t < 1200 && (now == 0 || now == old); t++) {
		rr_status_t st = tc_topic_find(cut, "reuse", &now);

		now = st == RR_OK ? now : 0;
		rr_clock_sleep_ms(25);
	}

	CHECK(now > old);
	CHECK(tc_authorize(cut, TC_USER, "reuse", RRC_ACL_PUBLISH));
	CHECK(!tc_authorize(cluster, TC_USER, "reuse", RRC_ACL_PUBLISH));

	CHECK(connect_as("user", cut, &u) == 0);
	CHECK(rrc_sample(u, "reuse", 0, &s) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_BUSY);
	CHECK(connect_as("admin", cut, &l) == 0);
	CHECK(rrc_topic_list(l, NULL, &topics, &count) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(l) == RRC_SRV_BUSY);

	CHECK(make_data_leader(cut) == 0);
	CHECK(rrc_publish(u, "reuse", id, NULL, 0, "x", 1, NULL, 0, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(u) == RRC_SRV_BUSY);

	/* The node hears from the cluster group again: the rule is gone. */
	rr_server_test_cut_group(tc_srv[cut], CLUSTER, false);

	for (int t = 0; t < 1200 && tc_authorize(cut, TC_USER, "reuse", RRC_ACL_PUBLISH); t++) {
		rr_clock_sleep_ms(25);
	}

	rrc_status_t rc = rrc_publish(u, "reuse", id, NULL, 0, "x", 1, NULL, 0, NULL);

	for (int t = 0; t < 600 && rrc_last_server_error(u) == RRC_SRV_BUSY; t++) {
		rr_clock_sleep_ms(50);
		rc = rrc_publish(u, "reuse", id, NULL, 0, "x", 1, NULL, 0, NULL);
	}

	CHECK(rc == RRC_ERR_SERVER && rrc_last_server_error(u) == RRC_SRV_DENIED);
	rrc_close(a);
	rrc_close(u);
	rrc_close(l);
	return 0;
}

static int acl_add(rrc_conn_t *c, rrc_conn_t *lister, const char *topic, uint8_t actions)
{
	rrc_acl_row_t row = {.op = RRC_ACL_ADD};
	rrc_acl_rule_t *rules = NULL;
	size_t count = 0;
	uint64_t version = 0;

	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", TC_USER);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "%s", topic);
	row.rule.actions = actions;
	CHECK(rrc_acl_list(lister, NULL, &rules, &count, &version) == RRC_OK);
	rrc_acl_free(rules);
	return rrc_acl_change(c, version, &row, 1, NULL) == RRC_OK ? 0 : 1;
}

/*
 * A topic admin's change reaches a node that does not hear the cluster group and lacks the rule
 * that makes it a topic admin. The node sends it to the leader instead of denying it.
 */
static int test_scoped_change_on_lagging_follower(void)
{
	rrc_conn_t *a = NULL;
	rrc_conn_t *u = NULL;

	for (int t = 0; t < 1200 && tc_cluster_leader() < 0; t++) {
		rr_clock_sleep_ms(25);
	}

	int cluster = tc_cluster_leader();

	CHECK(cluster >= 0);

	int lag = (cluster + 1) % TC_NODES;

	CHECK(connect_as("admin", cluster, &a) == 0);
	rr_server_test_cut_group(tc_srv[lag], CLUSTER, true);
	CHECK(acl_add(a, a, "orders.*", RRC_ACL_ADMIN) == 0);

	for (int t = 0; t < 1200 && !tc_authorize(cluster, TC_USER, "orders.eu", RRC_ACL_ADMIN); t++) {
		rr_clock_sleep_ms(25);
	}

	CHECK(tc_authorize(cluster, TC_USER, "orders.eu", RRC_ACL_ADMIN));
	CHECK(!tc_authorize(lag, TC_USER, "orders.eu", RRC_ACL_ADMIN));

	CHECK(connect_as("user", lag, &u) == 0);
	CHECK(acl_add(u, a, "orders.eu", RRC_ACL_PUBLISH) == 0);
	CHECK(rrc_peer_port(u) == tc_ports[tc_cluster_leader()]);
	CHECK(!tc_authorize(lag, TC_USER, "orders.eu", RRC_ACL_ADMIN));

	rr_server_test_cut_group(tc_srv[lag], CLUSTER, false);
	CHECK(tc_wait_allowed(TC_USER, "orders.eu", RRC_ACL_PUBLISH) == 0);
	rrc_close(a);
	rrc_close(u);
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);

	int rc = tc_setup(ROOT) != 0 || tc_start() != 0;

	rc = rc || test_split_leaders() != 0 || test_stale_rules() != 0 ||
	     test_scoped_change_on_lagging_follower() != 0;
	tc_stop();
	printf(rc == 0 ? "acl_groups: all tests passed\n" : "acl_groups: FAILED\n");
	return rc;
}
