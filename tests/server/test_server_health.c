/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_health.d"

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

static void clean(void)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", ROOT);

	if (rr_dir_list(ROOT, rm_visit, base) == RR_OK) {
		rr_dir_remove(ROOT);
	}
}

static int start(rr_server_t **srv)
{
	static rr_config_t cfg;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	rr_config_defaults(&cfg);
	snprintf(cfg.global.datadir, sizeof(cfg.global.datadir), "%s", ROOT);
	snprintf(cfg.global.txlog_dir, sizeof(cfg.global.txlog_dir), "%s", ROOT "/txlog");
	snprintf(cfg.global.data_dir, sizeof(cfg.global.data_dir), "%s", ROOT "/topics");
	cfg.global.txlog_file_bytes = 4ull << 20;
	cfg.global.encryption_enabled = false;
	cfg.topic_defaults.encryption_enabled = false;
	rr_log_set_level(RR_LOG_ERROR);
	CHECK(rr_server_create(&cfg, srv) == RR_OK && *srv != NULL);
	return 0;
}

/* A report with led groups 2, 4, 6 and so on, each with term id + 100. */
static size_t make_body(uint8_t *out, uint16_t led_count, const char *zone)
{
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	rr_net_node_health_t m = {.state = 1, .reasons = 2, .hosted = 300 / 2, .tag_count = 2};
	size_t len = 0;

	m.led_count = led_count;
	snprintf(m.zone, sizeof(m.zone), "%s", zone);
	snprintf(m.tags[0], sizeof(m.tags[0]), "ssd");
	snprintf(m.tags[1], sizeof(m.tags[1]), "rack-%u", (unsigned) led_count);

	for (uint16_t i = 0; i < led_count; i++) {
		led[i].group_id = 2u * (i + 1u);
		led[i].term = led[i].group_id + 100u;
	}

	return rr_net_node_health_encode(&m, led, out, &len) == RR_OK ? len : 0;
}

static int same_report(const rr_server_test_report_t *r, uint16_t led_count, const char *zone)
{
	CHECK(r->health.state == 1 && r->health.reasons == 2 && r->health.hosted == 150);
	CHECK(r->health.led_count == led_count && r->health.tag_count == 2);
	CHECK(strcmp(r->health.zone, zone) == 0 && strcmp(r->health.tags[0], "ssd") == 0);

	char tag[RR_NET_TAG_MAX + 1];

	snprintf(tag, sizeof(tag), "rack-%u", (unsigned) led_count);
	CHECK(strcmp(r->health.tags[1], tag) == 0);

	for (uint16_t i = 0; i < led_count; i++) {
		CHECK(r->led[i].group_id == 2u * (i + 1u) && r->led[i].term == r->led[i].group_id + 100u);
	}

	return 0;
}

/* Stored as sent; the buffer grows to the largest led list and does not shrink. */
static int test_store_and_grow(rr_server_t *srv)
{
	static uint8_t body[RR_NET_NODE_HEALTH_MAX];
	static rr_server_test_report_t r;
	size_t len = make_body(body, 1, "eu-1");

	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_ERR_NOT_FOUND && r.stored == 0);
	CHECK(len != 0 && rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK && r.stored == 1);
	CHECK(same_report(&r, 1, "eu-1") == 0 && r.led_cap == 1);

	len = make_body(body, RR_NET_MAX_GROUPS_MAX, "");
	CHECK(len ==
	      RR_NET_NODE_HEALTH_FIXED + RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_LED_BYTES + 4 + 9);
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK);
	CHECK(same_report(&r, RR_NET_MAX_GROUPS_MAX, "") == 0 && r.led_cap == RR_NET_MAX_GROUPS_MAX);

	len = make_body(body, 2, "eu-2");
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK && r.stored == 1);
	CHECK(same_report(&r, 2, "eu-2") == 0 && r.led_cap == RR_NET_MAX_GROUPS_MAX);
	return 0;
}

/* The groups a peer reports as not open are stored, and dropped with its next report. */
static int test_not_open_stored(rr_server_t *srv)
{
	static uint8_t body[RR_NET_NODE_HEALTH_MAX];
	static rr_server_test_report_t r;
	static rr_net_node_health_t m;
	size_t len = 0;

	m.state = RR_NET_HEALTH_STATE_DEGRADED;
	m.reasons = RR_NET_HEALTH_GROUP_NOT_OPEN;
	m.affected_count = 2;
	m.affected[0] = 3;
	m.affected[1] = 8;
	CHECK(rr_net_node_health_encode(&m, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK && r.stored == 1);
	CHECK(r.health.state == RR_NET_HEALTH_STATE_DEGRADED && r.health.affected_count == 2);
	CHECK(r.health.affected[0] == 3 && r.health.affected[1] == 8);

	m.affected_count = RR_NET_MAX_GROUPS_MAX;

	for (uint32_t i = 0; i < RR_NET_MAX_GROUPS_MAX; i++) {
		m.affected[i] = i + 1u;
	}

	CHECK(rr_net_node_health_encode(&m, NULL, body, &len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK);
	CHECK(r.health.affected_count == RR_NET_MAX_GROUPS_MAX && r.health.affected[255] == 256);

	len = make_body(body, 2, "eu-2");
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 7, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 7, &r) == RR_OK && r.stored == 1);
	CHECK(same_report(&r, 2, "eu-2") == 0 && r.health.affected_count == 0);
	return 0;
}

/* Tick until this node reports that state with those reasons for itself. */
static int tick_until(rr_server_t *srv, uint8_t want, uint32_t why)
{
	for (int t = 0; t < 5000; t++) {
		uint8_t state = 9;
		uint32_t reasons = 9;

		CHECK(rr_server_tick(srv) == RR_OK);

		if (rr_server_node_health(srv, rr_server_node_id(srv), &state, &reasons) == 1 &&
		    state == want && reasons == why) {
			return 0;
		}

		rr_clock_sleep_ms(1);
	}

	return 1;
}

/* A node with no peer network works out its own closed groups too. */
static int test_own_group_closed(rr_server_t *srv)
{
	static rr_server_test_group_t t;
	rr_server_topic_spec_t spec = {
	    .name = "bills", .partition_count = 1, .group = "billing", .create_group = true};
	uint64_t index = 0;
	uint32_t id = 0;

	CHECK(rr_server_topic_create(srv, &spec, &id, &index) == RR_OK);

	for (int n = 0; n < 5000 && rr_server_test_group(srv, 2, &t) != RR_OK; n++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_test_group(srv, 2, &t) == RR_OK);
	CHECK(tick_until(srv, RR_NET_HEALTH_STATE_OK, 0) == 0);
	rr_server_test_hold_group(srv, 2);
	rr_server_test_close_group(srv, 2);
	CHECK(tick_until(srv, RR_NET_HEALTH_STATE_DEGRADED, RR_NET_HEALTH_GROUP_NOT_OPEN) == 0);
	rr_server_test_hold_group(srv, 0);
	CHECK(tick_until(srv, RR_NET_HEALTH_STATE_OK, 0) == 0);
	return 0;
}

/* A bad body or a data group id is dropped without closing the link; the last good report stays. */
static int test_bad_keeps_last(rr_server_t *srv)
{
	static uint8_t body[RR_NET_NODE_HEALTH_MAX];
	static rr_server_test_report_t r;
	size_t len = make_body(body, 3, "eu-3");

	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 8, body, len) == RR_OK);
	body[14] = 1;
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 8, body, len) == RR_OK);
	body[14] = 0;
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 8, body, 8) == RR_OK);
	CHECK(rr_server_test_health_frame(srv, 1, 8, body, len) == RR_OK);
	CHECK(rr_server_test_health_frame(srv, 1, 10, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 10, &r) == RR_ERR_NOT_FOUND);
	CHECK(rr_server_test_peer_report(srv, 8, &r) == RR_OK);
	CHECK(same_report(&r, 3, "eu-3") == 0);
	return 0;
}

/* A report that cannot get memory is dropped; the last one stays and the next one is stored. */
static int test_nomem_keeps_last(rr_server_t *srv)
{
	static uint8_t body[RR_NET_NODE_HEALTH_MAX];
	static rr_server_test_report_t r;
	rr_mem_stats_t ms;
	size_t len = make_body(body, 1, "eu-4");

	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 9, body, len) == RR_OK);
	rr_mem_get_stats(RR_MEM_NET, &ms);
	rr_mem_set_tag_limit(RR_MEM_NET, ms.used_bytes + 64u);

	len = make_body(body, 200, "eu-5");
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 9, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 9, &r) == RR_OK);
	CHECK(same_report(&r, 1, "eu-4") == 0 && r.led_cap == 1);

	rr_mem_set_tag_limit(RR_MEM_NET, 0);
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 9, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 9, &r) == RR_OK);
	CHECK(same_report(&r, 200, "eu-5") == 0);
	return 0;
}

/* The table holds one report per possible member; a further node is dropped. */
static int test_table_full(rr_server_t *srv)
{
	static uint8_t body[RR_NET_NODE_HEALTH_MAX];
	static rr_server_test_report_t r;
	size_t len = make_body(body, 0, "");

	for (int32_t id = 100; id < 100 + (int32_t) RR_NET_NODES_MAX; id++) {
		CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, id, body, len) == RR_OK);
	}

	CHECK(rr_server_test_peer_report(srv, 100, &r) == RR_OK && r.stored == RR_NET_NODES_MAX);
	CHECK(rr_server_test_health_frame(srv, RR_GROUP_CLUSTER_ID, 200, body, len) == RR_OK);
	CHECK(rr_server_test_peer_report(srv, 200, &r) == RR_ERR_NOT_FOUND);
	CHECK(r.stored == RR_NET_NODES_MAX);
	return 0;
}

int main(void)
{
	rr_server_t *srv = NULL;
	int rc = start(&srv);

	if (rc == 0) {
		rc = test_store_and_grow(srv);
	}

	if (rc == 0) {
		rc = test_not_open_stored(srv);
	}

	if (rc == 0) {
		rc = test_bad_keeps_last(srv);
	}

	if (rc == 0) {
		rc = test_nomem_keeps_last(srv);
	}

	if (rc == 0) {
		rc = test_table_full(srv);
	}

	if (rc == 0) {
		rc = test_own_group_closed(srv);
	}

	rr_server_destroy(srv);

	if (rc == 0 && getenv("RR_TEST_KEEP") == NULL) {
		clean();
	}

	printf("server_health: %s\n", rc == 0 ? "ok" : "FAILED");
	return rc;
}
