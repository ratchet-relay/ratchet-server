#include <stdio.h>
#include <string.h>

#include "client/rr_client.h"
#include "core/log.h"
#include "platform/clock.h"
#include "testcluster.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/client"

static rrc_options_t options(uint16_t port, const char *who)
{
	static char cert[8][160];
	static char key[8][160];
	static char ca[160];
	static int slot;
	rrc_options_t o = {0};
	int s = slot++ % 8;

	tc_cert_path(who, cert[s], sizeof(cert[s]));
	tc_key_path(who, key[s], sizeof(key[s]));
	tc_ca_path(ca, sizeof(ca));
	o.host = "127.0.0.1";
	o.port = port;
	o.cert_file = cert[s];
	o.key_file = key[s];
	o.ca_file = ca;
	o.timeout_ms = 5000;
	return o;
}

static int test_library_basics(void)
{
	rrc_options_t o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_options_t bad;

	CHECK(rrc_connect(NULL, &c) == RRC_ERR_ARG);
	CHECK(rrc_connect(&o, NULL) == RRC_ERR_ARG);

	bad = o;
	bad.ca_file = NULL;
	CHECK(rrc_connect(&bad, &c) == RRC_ERR_ARG);

	bad = o;
	bad.ca_file = ROOT "/missing.crt";
	CHECK(rrc_connect(&bad, &c) == RRC_ERR_TLS && c == NULL);

	bad = o;
	bad.port = tc_free_port();
	CHECK(rrc_connect(&bad, &c) == RRC_ERR_IO && c == NULL);

	bad = o;
	bad.server_id = TC_NODE_PREFIX "2";
	CHECK(rrc_connect(&bad, &c) == RRC_ERR_IDENTITY && c == NULL);

	CHECK(strcmp(rrc_strerror(RRC_ERR_IDENTITY), "unknown status") != 0);
	CHECK(strcmp(rrc_server_strerror(RRC_SRV_DENIED), "denied") == 0);
	rrc_close(NULL);
	return 0;
}

/* The group needs a moment to elect: the library retries NO_LEADER, the test retries the rest. */
static int create_until_ok(rrc_conn_t *c, const char *name, const rrc_topic_options_t *t,
                           rrc_topic_created_t *out)
{
	for (int attempt = 0; attempt < 300; attempt++) {
		rrc_status_t rc = rrc_topic_create(c, name, t, out);

		if (rc == RRC_OK) {
			return 0;
		}

		if (rc != RRC_ERR_REDIRECTS &&
		    !(rc == RRC_ERR_SERVER && rrc_last_server_error(c) == RRC_SRV_BUSY)) {
			fprintf(stderr, "create failed: %s (%d)\n", rrc_strerror(rc), rrc_last_server_error(c));
			return 1;
		}

		rr_clock_sleep_ms(50);
	}

	return 1;
}

static int test_create_and_redirect(void)
{
	rrc_options_t o = options(tc_ports[0], "admin");
	rrc_conn_t *c = NULL;
	rrc_conn_t *f = NULL;
	rrc_topic_created_t made = {0};
	rrc_topic_options_t t = {0};
	int leader;
	int follower;

	t.partitions = 2;
	t.encryption = RRC_ENC_OFF;
	CHECK(rrc_connect(&o, &c) == RRC_OK);
	CHECK(rrc_server_info(c)->session_id != 0 && rrc_server_info(c)->max_message_bytes > 0);
	CHECK(create_until_ok(c, "orders", &t, &made) == 0);
	CHECK(made.topic_id == 1 && made.log_index > 0);

	leader = tc_leader();
	CHECK(leader >= 0);
	CHECK(rrc_peer_port(c) == tc_ports[leader]);

	/* A connection to a follower follows the redirect to the leader. */
	follower = (leader + 1) % TC_NODES;
	o = options(tc_ports[follower], "admin");
	CHECK(rrc_connect(&o, &f) == RRC_OK);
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
	rrc_options_t o = options(tc_ports[(tc_leader() + 1) % TC_NODES], "admin");
	rrc_conn_t *f = NULL;
	rrc_conn_t *u = NULL;
	rrc_topic_drop_info_t dry = {0};
	rrc_topic_drop_info_t done = {0};
	rrc_topic_created_t made = {0};
	rrc_topic_info_t *list = NULL;
	size_t count = 0;

	CHECK(rrc_connect(&o, &f) == RRC_OK);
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
	CHECK(rrc_connect(&o, &u) == RRC_OK);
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

static int test_denied_and_identity(void)
{
	rrc_options_t o = options(tc_ports[0], "user");
	rrc_conn_t *c = NULL;

	CHECK(rrc_connect(&o, &c) == RRC_OK);
	CHECK(rrc_topic_create(c, "audit", NULL, NULL) == RRC_ERR_SERVER);
	CHECK(rrc_last_server_error(c) == RRC_SRV_DENIED);
	rrc_close(c);

	o = options(tc_ports[0], "admin");
	o.server_id = TC_NODE_PREFIX "1";
	CHECK(rrc_connect(&o, &c) == RRC_OK);
	rrc_close(c);

	o.server_id = TC_NODE_PREFIX "*";
	CHECK(rrc_connect(&o, &c) == RRC_OK);
	rrc_close(c);

	o.server_id = "spiffe://other.test/*";
	CHECK(rrc_connect(&o, &c) == RRC_ERR_IDENTITY);
	return 0;
}

int main(void)
{
	int rc;

	rr_log_set_level(RR_LOG_ERROR);
	rc = tc_setup(ROOT);

	if (rc == 0) {
		rc = tc_start();
	}

	if (rc == 0) {
		rc = test_library_basics();
	}

	if (rc == 0) {
		rc = test_create_and_redirect();
	}

	if (rc == 0) {
		rc = test_drop();
	}

	if (rc == 0) {
		rc = test_denied_and_identity();
	}

	tc_stop();
	printf(rc == 0 ? "client: all tests passed\n" : "client: FAILED\n");
	return rc;
}
