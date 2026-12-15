/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/peers.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/proc_stats.h"
#include "ratchet/platform/socket.h"
#include "testclient.h"
#include "testpki.h"
#include "testport.h"
#include "testtime.h"

#define RR_PEERS_MAX_TEST 16u

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "testdata"
#define GROUP 1u
#define AUX_GROUP 4000000000u
#define NODES 3

typedef struct node {
	rr_net_peers_t *p;
	int32_t id;
	uint16_t port;
	uint64_t got;
	uint64_t last_term;
	uint64_t last_msg_id;
	uint64_t out_of_order;
	uint32_t last_entry_len;
	int big_ok;
	uint64_t refuse_term; /* a message with this term is refused as invalid */
	uint64_t aux_got;     /* auxiliary frames received */
	uint64_t aux_last;    /* sequence of the last one */
	uint64_t aux_bad;     /* frames out of order or of the wrong size */
	uint32_t aux_group;   /* group id of the last auxiliary frame */
	uint64_t bad_group;   /* consensus messages that did not carry GROUP */
	uint64_t newest_tag;  /* newest deliver() tag received */
	uint64_t dups;        /* resent copies of a tag already received, dropped */
} node_t;

static rrt_ca_t ca;
static rrt_ca_t other_ca;
static uint64_t last_tag;       /* the tag of the last deliver() call */
static bool start_fresh;        /* the nodes that start next say they are fresh in the HELLO */
static uint64_t queue_override; /* queue_bytes of the nodes that start next, 0 for the default */
static uint32_t handshake_override; /* handshake limit of the nodes that start next, 0: default */
static uint32_t threads_override;   /* loop threads of the nodes that start next, 0: default */

static uint64_t now_ms(void)
{
	uint64_t us = 0;

	rr_clock_monotonic_us(&us);
	return us / 1000;
}

static void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

/* deliver() stamps a field that only this test reads; 0 is an untagged message. */
static uint64_t msg_tag(const rr_consensus_msg_t *m)
{
	if (m->type == RR_CONSENSUS_VOTE_REQ) {
		return m->last_log_idx;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ) {
		return m->msg_id;
	}

	return 0;
}

static rr_status_t on_recv(void *ctx, uint32_t group_id, int32_t from, const rr_consensus_msg_t *m)
{
	node_t *n = ctx;

	(void) from;

	if (group_id != GROUP) {
		n->bad_group++;
	}

	if (m->term == n->refuse_term && n->refuse_term != 0) {
		return RR_ERR_INVALID;
	}

	uint64_t tag = msg_tag(m);

	if (tag != 0 && tag <= n->newest_tag) {
		n->dups++;
		return RR_OK;
	}

	if (tag != 0) {
		n->newest_tag = tag;
	}

	if (m->type == RR_CONSENSUS_APPEND_RESP) {
		if (m->msg_id != n->last_msg_id + 1 && n->last_msg_id != 0 && m->msg_id != 1) {
			n->out_of_order++;
		}

		n->last_msg_id = m->msg_id;
	}

	if (m->type == RR_CONSENSUS_APPEND_REQ && m->entry_count == 1) {
		n->last_entry_len = m->entries[0].payload_len;
		n->big_ok = 1;

		for (uint32_t i = 0; i < m->entries[0].payload_len; i++) {
			if (m->entries[0].payload[i] != (uint8_t) (i * 31u + 7u)) {
				n->big_ok = 0;
				break;
			}
		}
	}

	n->last_term = m->term;
	n->got++;
	return RR_OK;
}

static void pump(node_t *nodes, size_t count, long ms)
{
	uint64_t end = now_ms() + (uint64_t) ms;

	do {
		for (size_t i = 0; i < count; i++) {
			if (nodes[i].p != NULL) {
				rr_net_peers_drain(nodes[i].p, 64, on_recv, &nodes[i]);
			}
		}

		sleep_ms(2);
	} while (now_ms() < end);
}

static int start_node(node_t *n, int32_t id, uint16_t port, const int32_t *peer_ids,
                      const uint16_t *peer_ports, size_t peer_count, const char *cert_name,
                      const char *ca_file)
{
	rr_net_peer_t peers[RR_NET_LINKS_MAX];
	char cert[128];
	char key[128];
	rr_net_peers_config_t cfg;

	for (size_t i = 0; i < peer_count; i++) {
		peers[i].id = peer_ids[i];
		peers[i].host = "127.0.0.1";
		peers[i].port = peer_ports[i];
	}

	snprintf(cert, sizeof(cert), DIR_NAME "/%s.crt", cert_name);
	snprintf(key, sizeof(key), DIR_NAME "/%s.key", cert_name);

	/* The certificate names this node address. A rogue one names another address or has another CA.
	 */
	const rrt_ca_t *issuer = strcmp(cert_name, "rogue-ca") == 0 ? &other_ca : &ca;
	uint16_t cert_port = strcmp(cert_name, "rogue-name") == 0 ? 1 : port;

	if (rrt_issue_node(issuer, "127.0.0.1", cert_port, cert, key) != 0) {
		return 1;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = id;
	cfg.peers = peers;
	cfg.peer_count = peer_count;
	cfg.listen_addr = "127.0.0.1";
	cfg.listen_port = port;
	cfg.cert_path = cert;
	cfg.key_path = key;
	cfg.ca_path = ca_file;
	cfg.frame_bytes = 64u * 1024u;
	cfg.queue_bytes = queue_override;
	cfg.handshake_timeout_ms = handshake_override;
	cfg.threads = threads_override;
	cfg.fresh = start_fresh;
	n->id = id;
	n->port = port;
	return rr_net_peers_start(&cfg, &n->p) == RR_OK ? 0 : 1;
}

static int make_pki(void)
{
	rr_dir_create(DIR_NAME);
	CHECK(rrt_ca_create(&ca, "rr test ca") == 0);
	CHECK(rrt_ca_create(&other_ca, "other ca") == 0);
	CHECK(rrt_ca_write(&ca, DIR_NAME "/ca.crt") == 0);
	CHECK(rrt_ca_write(&other_ca, DIR_NAME "/other-ca.crt") == 0);

	/* A certificate of the right CA that names another address, kept for the reload test. */
	CHECK(rrt_issue_node(&ca, "127.0.0.1", 1, DIR_NAME "/rogue-name.crt",
	                     DIR_NAME "/rogue-name.key") == 0);
	return 0;
}

static rr_consensus_msg_t vote(uint64_t term)
{
	rr_consensus_msg_t m;

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_VOTE_REQ;
	m.term = term;
	m.candidate_id = 1;
	return m;
}

/* Send once per 50 ms until the receiver has this message's tag. 0 on success. */
static int deliver(node_t *all, size_t count, node_t *from, node_t *to, rr_consensus_msg_t m,
                   long timeout_ms)
{
	uint64_t tag = ++last_tag;
	uint64_t end = now_ms() + rrt_ms((uint64_t) timeout_ms);

	if (m.type == RR_CONSENSUS_VOTE_REQ) {
		m.last_log_idx = tag;
	} else if (m.type == RR_CONSENSUS_APPEND_REQ) {
		m.msg_id = tag;
	} else {
		fprintf(stderr, "deliver: message type %u carries no tag\n", (unsigned) m.type);
		return 1;
	}

	while (now_ms() < end) {
		if (rr_net_peers_send(from->p, GROUP, to->id, &m) != RR_OK) {
			return 1;
		}

		pump(all, count, 50);

		if (to->newest_tag >= tag) {
			return 0;
		}
	}

	return 1;
}

static int test_cluster(node_t *n)
{
	int32_t ids[NODES] = {1, 2, 3};
	uint16_t ports[NODES];

	for (int i = 0; i < NODES; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	for (int i = 0; i < NODES; i++) {
		int32_t pid[2];
		uint16_t pport[2];
		size_t k = 0;

		for (int j = 0; j < NODES; j++) {
			if (j != i) {
				pid[k] = ids[j];
				pport[k++] = ports[j];
			}
		}

		CHECK(start_node(&n[i], ids[i], ports[i], pid, pport, 2,
		                 i == 0 ? "node1" : (i == 1 ? "node2" : "node3"), DIR_NAME "/ca.crt") == 0);
	}

	/* Every direction: the dialing side and the accepting side both send. */
	for (int a = 0; a < NODES; a++) {
		for (int b = 0; b < NODES; b++) {
			if (a != b) {
				rr_consensus_msg_t m = vote((uint64_t) (10 * (a + 1) + b));

				CHECK(deliver(n, NODES, &n[a], &n[b], m, 10000) == 0);
				CHECK(n[b].last_term == m.term);
			}
		}
	}

	return 0;
}

static int test_order_and_size(node_t *n)
{
	rr_consensus_msg_t m;
	uint64_t base = n[1].got;
	static uint8_t big[3u * 1024 * 1024];
	rr_consensus_entry_t e;

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_RESP;
	m.success = 1;
	n[1].last_msg_id = 0;

	for (uint64_t i = 1; i <= 300; i++) {
		m.msg_id = i;
		CHECK(rr_net_peers_send(n[0].p, GROUP, 2, &m) == RR_OK);
	}

	pump(n, NODES, 500);
	CHECK(n[1].got == base + 300 && n[1].last_msg_id == 300 && n[1].out_of_order == 0);

	for (size_t i = 0; i < sizeof(big); i++) {
		big[i] = (uint8_t) (i * 31u + 7u);
	}

	memset(&e, 0, sizeof(e));
	e.term = 3;
	e.kind = 4;
	e.payload = big;
	e.payload_len = sizeof(big);
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = 3;
	m.leader_id = 3;
	m.entries = &e;
	m.entry_count = 1;
	uint64_t frags = rr_net_peers_progress(n[0].p, 3);

	CHECK(deliver(n, NODES, &n[2], &n[0], m, 10000) == 0);

	if (n[0].last_entry_len != sizeof(big) || n[0].big_ok != 1) {
		fprintf(stderr, "big entry: expected length %zu, received %u, big_ok %d\n", sizeof(big),
		        n[0].last_entry_len, n[0].big_ok);
	}

	CHECK(n[0].last_entry_len == sizeof(big) && n[0].big_ok == 1);
	CHECK(rr_net_peers_progress(n[0].p, 3) >= frags + sizeof(big) / (64u * 1024u));

	/* Sizes around the frame size and a multiple of it: one frame, two frames, a short last. */
	static const size_t sizes[] = {1000, 65000, 65536, 65600, 131072, 131073, 200000};

	for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
		e.payload_len = (uint32_t) sizes[k];
		CHECK(deliver(n, NODES, &n[2], &n[0], m, 10000) == 0);

		if (n[0].last_entry_len != sizes[k] || n[0].big_ok != 1) {
			fprintf(stderr, "size %zu: expected length %zu, received %u, big_ok %d\n", k, sizes[k],
			        n[0].last_entry_len, n[0].big_ok);
		}

		CHECK(n[0].last_entry_len == sizes[k] && n[0].big_ok == 1);
	}

	return 0;
}

/* A link is removed at run time and added again. Other links are not touched. */
static int test_remove_and_add(node_t *n)
{
	rr_consensus_msg_t m = vote(777);
	rr_net_peer_t peer = {.id = 2, .host = "127.0.0.1", .port = n[1].port};

	CHECK(rr_net_peers_remove(n[0].p, 2) == RR_OK);
	CHECK(rr_net_peers_send(n[0].p, GROUP, 2, &m) == RR_ERR_INVALID);
	CHECK(rr_net_peers_remove(n[0].p, 2) == RR_OK);
	CHECK(rr_net_peers_remove(n[0].p, 99) == RR_OK);
	CHECK(deliver(n, NODES, &n[2], &n[0], vote(778), 10000) == 0);

	rr_net_peer_t bad[4] = {{.id = 0, .host = "h", .port = 1},
	                        {.id = 1, .host = "h", .port = 1},
	                        {.id = 5, .host = "", .port = 1},
	                        {.id = 5, .host = "h", .port = 0}};

	for (size_t i = 0; i < 4; i++) {
		CHECK(rr_net_peers_add(n[0].p, &bad[i]) == RR_ERR_INVALID);
	}

	char longest[RR_NODE_HOST_MAX + 2];
	rr_net_peer_t far = {.id = 5, .host = longest, .port = 1};

	memset(longest, 'h', sizeof(longest) - 1u);
	longest[sizeof(longest) - 1u] = '\0';
	CHECK(rr_net_peers_add(n[0].p, &far) == RR_ERR_INVALID);
	longest[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_net_peers_add(n[0].p, &far) == RR_OK);
	CHECK(rr_net_peers_remove(n[0].p, 5) == RR_OK);

	CHECK(rr_net_peers_add(n[0].p, &peer) == RR_OK);
	CHECK(rr_net_peers_add(n[0].p, &peer) == RR_OK);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(779), 15000) == 0);
	CHECK(n[1].last_term == 779);

	int32_t ids[RR_PEERS_MAX_TEST];

	CHECK(rr_net_peers_take_progress(n[0].p, ids, RR_PEERS_MAX_TEST) <= RR_PEERS_MAX_TEST);
	return 0;
}

static int test_refused_message_closes_link(node_t *n)
{
	rr_consensus_msg_t bad = vote(999);

	n[1].refuse_term = 999;
	CHECK(rr_net_peers_send(n[0].p, GROUP, 2, &bad) == RR_OK);
	pump(n, NODES, 300);
	n[1].refuse_term = 0;

	/* The link is closed and node 1 dials again. */
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(5), 15000) == 0);
	return 0;
}

static int test_restart(node_t *n)
{
	int32_t pid[2] = {1, 3};
	uint16_t pport[2] = {n[0].port, n[2].port};
	uint16_t port = n[1].port;

	rr_net_peers_stop(n[1].p);
	n[1].p = NULL;
	CHECK(start_node(&n[1], 2, port, pid, pport, 2, "node2", DIR_NAME "/ca.crt") == 0);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(6), 15000) == 0);
	CHECK(deliver(n, NODES, &n[1], &n[0], vote(7), 15000) == 0);
	return 0;
}

/* New connections use the reloaded files. An open connection keeps its own, and a bad set of
 * files changes nothing. */
static int test_tls_reload(node_t *n)
{
	int32_t pid[2] = {1, 3};
	uint16_t pport[2] = {n[0].port, n[2].port};
	uint16_t port = n[1].port;

	CHECK(rr_net_peers_tls_loads(n[0].p) == 1);

	/* A set of files that does not load is refused, and the old set stays. */
	CHECK(rr_net_peers_reload_tls(n[0].p, DIR_NAME "/missing.crt", DIR_NAME "/node1.key",
	                              DIR_NAME "/ca.crt", "") == RR_ERR_CRYPTO);
	CHECK(rr_net_peers_reload_tls(n[0].p, DIR_NAME "/node1.crt", DIR_NAME "/node2.key",
	                              DIR_NAME "/ca.crt", "") == RR_ERR_CRYPTO);
	CHECK(rr_net_peers_tls_loads(n[0].p) == 1);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(30), 15000) == 0);

	/* A certificate with another node address is refused: the node id is a hash of the address. */
	CHECK(rr_net_peers_reload_tls(n[0].p, DIR_NAME "/rogue-name.crt", DIR_NAME "/rogue-name.key",
	                              DIR_NAME "/ca.crt", "") == RR_ERR_INVALID);
	CHECK(rr_net_peers_reload_tls(n[0].p, DIR_NAME "/node2.crt", DIR_NAME "/node2.key",
	                              DIR_NAME "/ca.crt", "") == RR_ERR_INVALID);
	CHECK(rr_net_peers_tls_loads(n[0].p) == 1);

	/* Node 2 restarts, so node 1 must connect again, with the old certificate that stayed. */
	rr_net_peers_stop(n[1].p);
	n[1].p = NULL;
	CHECK(start_node(&n[1], 2, port, pid, pport, 2, "node2", DIR_NAME "/ca.crt") == 0);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(32), 15000) == 0);

	/* The same address again is taken. */
	CHECK(rr_net_peers_reload_tls(n[0].p, DIR_NAME "/node1.crt", DIR_NAME "/node1.key",
	                              DIR_NAME "/ca.crt", "") == RR_OK);
	CHECK(rr_net_peers_tls_loads(n[0].p) == 2);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(33), 15000) == 0);
	return 0;
}

#define AUX_FRAMES 300u
#define AUX_BYTES RR_NET_AUX_BODY_MAX

static rr_status_t on_aux(void *ctx, uint32_t group_id, int32_t from, uint8_t type,
                          const uint8_t *body, size_t len)
{
	node_t *n = ctx;

	(void) from;
	n->aux_group = group_id;

	if (type != RR_NET_FRAME_CURSOR_UPDATE || len != AUX_BYTES ||
	    (n->aux_got > 0 && rr_get_le64(body) <= n->aux_last)) {
		n->aux_bad++;
	}

	n->aux_last = rr_get_le64(body);
	n->aux_got++;
	return RR_OK;
}

/* Wait until node n has drained at least want auxiliary frames in total. */
static int wait_aux(node_t *nodes, node_t *n, uint64_t want, long ms)
{
	uint64_t end = now_ms() + rrt_ms((uint64_t) ms);

	while (now_ms() < end) {
		pump(nodes, NODES, 20);

		if (n->aux_got >= want) {
			return 0;
		}
	}

	return 1;
}

/*
 * A peer that does not read lets its queue fill. The surplus frames are dropped, the sender is
 * never told, the frames that arrive keep their order, and the link stays up for the next frame.
 */
static int test_aux_queue_full(node_t *n)
{
	int32_t pid0[2] = {2, 3};
	uint16_t pport0[2] = {n[1].port, n[2].port};
	int32_t pid1[2] = {1, 3};
	uint16_t pport1[2] = {n[0].port, n[2].port};
	uint16_t port0 = n[0].port;
	uint16_t port1 = n[1].port;
	static uint8_t body[AUX_BYTES];
	uint64_t sent_before = 0;

	rr_net_peers_stop(n[0].p);
	rr_net_peers_stop(n[1].p);
	n[0].p = NULL;
	n[1].p = NULL;
	queue_override = 1u << 20;
	CHECK(start_node(&n[0], 1, port0, pid0, pport0, 2, "node1", DIR_NAME "/ca.crt") == 0);
	CHECK(start_node(&n[1], 2, port1, pid1, pport1, 2, "node2", DIR_NAME "/ca.crt") == 0);
	queue_override = 0;
	rr_net_peers_set_aux(n[1].p, on_aux, &n[1]);
	CHECK(deliver(n, NODES, &n[0], &n[1], vote(20), 15000) == 0);

	/* Node 2 does not drain: its link thread stops reading when its own queue is full. */
	memset(body, 0xab, sizeof(body));

	for (uint64_t i = 1; i <= AUX_FRAMES; i++) {
		rr_put_le64(body, i);
		CHECK(rr_net_peers_send_aux(n[0].p, GROUP, 2, RR_NET_FRAME_CURSOR_UPDATE, body,
		                            sizeof(body)) == RR_OK);
	}

	sent_before = n[1].aux_got;
	CHECK(sent_before == 0);

	/* Drain: some frames arrived, not all, in order. The first frame is never the one dropped. */
	pump(n, NODES, 1500);
	CHECK(n[1].aux_got > 0 && n[1].aux_got < AUX_FRAMES);
	CHECK(n[1].aux_bad == 0);

	/* The link is still up: a frame sent now arrives. */
	rr_put_le64(body, AUX_FRAMES + 1u);
	CHECK(rr_net_peers_send_aux(n[0].p, AUX_GROUP, 2, RR_NET_FRAME_CURSOR_UPDATE, body,
	                            sizeof(body)) == RR_OK);
	CHECK(wait_aux(n, &n[1], n[1].aux_got + 1u, 15000) == 0);
	CHECK(n[1].aux_last == AUX_FRAMES + 1u && n[1].aux_bad == 0);
	CHECK(n[1].aux_group == AUX_GROUP && n[1].bad_group == 0);
	return 0;
}

static int test_unknown_peer_and_bad_message(node_t *n)
{
	rr_consensus_msg_t m = vote(1);

	CHECK(rr_net_peers_send(n[0].p, GROUP, 77, &m) == RR_ERR_INVALID);
	CHECK(rr_net_peers_send(n[0].p, GROUP, 1, &m) == RR_ERR_INVALID);
	m.type = 0;
	CHECK(rr_net_peers_send(n[0].p, GROUP, 2, &m) == RR_ERR_INVALID);
	return 0;
}

/* Node 3 accepts only a node 2 with the right certificate address from the right CA. */
static int test_impostors(void)
{
	node_t real3;
	node_t rogue;
	int32_t pid3[1] = {2};
	int32_t pid2[1] = {3};
	uint16_t p3 = rrt_port_reserve();
	uint16_t p2 = rrt_port_reserve();
	uint16_t pport3[1];
	uint16_t pport2[1];

	memset(&real3, 0, sizeof(real3));
	memset(&rogue, 0, sizeof(rogue));
	pport3[0] = p2;
	pport2[0] = p3;
	CHECK(start_node(&real3, 3, p3, pid3, pport3, 1, "node3", DIR_NAME "/ca.crt") == 0);

	/* A certificate of the right CA with the wrong node name. */
	CHECK(start_node(&rogue, 2, p2, pid2, pport2, 1, "rogue-name", DIR_NAME "/ca.crt") == 0);

	for (int i = 0; i < 20; i++) {
		rr_consensus_msg_t m = vote(50);

		CHECK(rr_net_peers_send(rogue.p, GROUP, 3, &m) == RR_OK);
		pump(&real3, 1, 75);
	}

	CHECK(real3.got == 0);
	rr_net_peers_stop(rogue.p);

	/* A certificate from another CA. */
	memset(&rogue, 0, sizeof(rogue));
	CHECK(start_node(&rogue, 2, p2, pid2, pport2, 1, "rogue-ca", DIR_NAME "/ca.crt") == 0);

	for (int i = 0; i < 20; i++) {
		rr_consensus_msg_t m = vote(51);

		CHECK(rr_net_peers_send(rogue.p, GROUP, 3, &m) == RR_OK);
		pump(&real3, 1, 75);
	}

	CHECK(real3.got == 0);
	rr_net_peers_stop(rogue.p);

	/* The real node 2 gets through, so node 3 was working all along. */
	memset(&rogue, 0, sizeof(rogue));
	CHECK(start_node(&rogue, 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	{
		node_t pair[2];

		pair[0] = real3;
		pair[1] = rogue;
		CHECK(deliver(pair, 2, &pair[1], &pair[0], vote(52), 15000) == 0);
		real3 = pair[0];
		rogue = pair[1];
	}

	rr_net_peers_stop(rogue.p);
	rr_net_peers_stop(real3.p);
	return 0;
}

/* Wait up to 15 s for take_fresh on a node to report the id. 0 when it did. */
static int wait_fresh(node_t *all, size_t count, node_t *on, int32_t want)
{
	uint64_t end = now_ms() + rrt_ms(15000u);

	while (now_ms() < end) {
		int32_t ids[RR_PEERS_MAX_TEST];
		size_t got = rr_net_peers_take_fresh(on->p, ids, RR_PEERS_MAX_TEST);

		for (size_t i = 0; i < got; i++) {
			if (ids[i] == want) {
				return 0;
			}
		}

		pump(all, count, 50);
	}

	return 1;
}

/* No fresh report in the next ms milliseconds. 0 when there is none. */
static int no_fresh(node_t *all, size_t count, node_t *on, long ms)
{
	uint64_t end = now_ms() + (uint64_t) ms;

	while (now_ms() < end) {
		int32_t ids[RR_PEERS_MAX_TEST];

		if (rr_net_peers_take_fresh(on->p, ids, RR_PEERS_MAX_TEST) != 0) {
			return 1;
		}

		pump(all, count, 50);
	}

	return 0;
}

/*
 * A node that says "fresh" in its HELLO is reported to its peer, whether it dials or accepts. The
 * report comes again when the link comes up again, and not once the node says it is not fresh.
 */
static int test_fresh(void)
{
	node_t n[2];
	int32_t pid1[1] = {2};
	int32_t pid2[1] = {1};
	uint16_t p1 = rrt_port_reserve();
	uint16_t p2 = rrt_port_reserve();
	uint16_t pport1[1] = {p2};
	uint16_t pport2[1] = {p1};

	CHECK(p1 != 0 && p2 != 0);
	memset(n, 0, sizeof(n));

	/* Node 2 is fresh and is dialed by node 1: node 1 learns it from the HELLO that node 2 answers.
	 */
	start_fresh = true;
	CHECK(start_node(&n[1], 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	start_fresh = false;
	CHECK(start_node(&n[0], 1, p1, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);
	CHECK(wait_fresh(n, 2, &n[0], 2) == 0);
	CHECK(no_fresh(n, 2, &n[0], 500) == 0);
	CHECK(no_fresh(n, 2, &n[1], 200) == 0);

	/* A link that comes up again is reported again. */
	rr_net_peers_close_link(n[0].p, 2);
	CHECK(wait_fresh(n, 2, &n[0], 2) == 0);

	/* Once node 2 says it is not fresh, the next link is not reported. */
	rr_net_peers_set_fresh(n[1].p, false);
	rr_net_peers_close_link(n[0].p, 2);
	CHECK(deliver(n, 2, &n[0], &n[1], vote(70), 15000) == 0);
	CHECK(no_fresh(n, 2, &n[0], 500) == 0);
	rr_net_peers_stop(n[0].p);
	rr_net_peers_stop(n[1].p);

	/* Node 1 is fresh and dials node 2: node 2 learns it from the HELLO that it accepts. */
	memset(n, 0, sizeof(n));
	start_fresh = true;
	CHECK(start_node(&n[0], 1, p1, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);
	start_fresh = false;
	CHECK(start_node(&n[1], 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	CHECK(wait_fresh(n, 2, &n[1], 1) == 0);
	rr_net_peers_stop(n[0].p);
	rr_net_peers_stop(n[1].p);
	return 0;
}

/* A node that dials takes the peer only when its certificate names the address that was dialed. */
static int test_dial_address(void)
{
	node_t n2;
	node_t n3;
	int32_t pid2[1] = {3};
	int32_t pid3[1] = {2};
	uint16_t p2 = rrt_port_reserve();
	uint16_t p3 = rrt_port_reserve();
	uint16_t pport2[1] = {p3};
	uint16_t pport3[1] = {p2};

	memset(&n2, 0, sizeof(n2));
	memset(&n3, 0, sizeof(n3));
	CHECK(p2 != 0 && p3 != 0);

	/* Node 3 listens on p3 with a certificate that names another port. */
	CHECK(start_node(&n3, 3, p3, pid3, pport3, 1, "rogue-name", DIR_NAME "/ca.crt") == 0);
	CHECK(start_node(&n2, 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);

	for (int i = 0; i < 20; i++) {
		rr_consensus_msg_t m = vote(60);

		CHECK(rr_net_peers_send(n2.p, GROUP, 3, &m) == RR_OK);
		pump(&n3, 1, 75);
	}

	CHECK(n3.got == 0);
	rr_net_peers_stop(n2.p);
	rr_net_peers_stop(n3.p);
	return 0;
}

/* A dialed node must answer with the HELLO of the node that was dialed, whatever its certificate.
 */
static int test_wrong_hello_id(void)
{
	node_t pair[2];
	node_t n4;
	uint16_t p2 = rrt_port_reserve();
	uint16_t px = rrt_port_reserve();
	int32_t pid2[1] = {3};
	uint16_t pport2[1] = {px};
	int32_t pid_back[1] = {2};
	uint16_t pport_back[1] = {p2};

	memset(pair, 0, sizeof(pair));
	memset(&n4, 0, sizeof(n4));
	CHECK(p2 != 0 && px != 0);

	/* Node 4 listens where node 2 expects node 3, with a certificate that names that address. */
	CHECK(start_node(&n4, 4, px, pid_back, pport_back, 1, "node4", DIR_NAME "/ca.crt") == 0);
	CHECK(start_node(&pair[0], 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);

	for (int i = 0; i < 20; i++) {
		rr_consensus_msg_t m = vote(80);

		CHECK(rr_net_peers_send(pair[0].p, GROUP, 3, &m) == RR_OK);
		pump(&n4, 1, 75);
	}

	CHECK(n4.got == 0);
	rr_net_peers_stop(n4.p);

	/* The real node 3 at that address gets through. */
	CHECK(start_node(&pair[1], 3, px, pid_back, pport_back, 1, "node3", DIR_NAME "/ca.crt") == 0);
	CHECK(deliver(pair, 2, &pair[0], &pair[1], vote(81), 15000) == 0);
	rr_net_peers_stop(pair[0].p);
	rr_net_peers_stop(pair[1].p);
	return 0;
}

/* A dial gives up on a peer that does not finish the handshake within handshake_timeout. */
static int test_dial_deadline(void)
{
	node_t n2;
	rr_socket_t lst;
	uint16_t p2 = rrt_port_reserve();
	uint16_t px = rrt_port_reserve();
	int32_t pid2[1] = {3};
	uint16_t pport2[1] = {px};

	memset(&n2, 0, sizeof(n2));
	CHECK(p2 != 0 && px != 0);
	CHECK(rr_socket_listen("127.0.0.1", px, &lst) == RR_OK);
	handshake_override = 2000;
	CHECK(start_node(&n2, 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	handshake_override = 0;

	/* A silent peer, then one that sends a byte every 200 ms: the limit counts the whole time. */
	for (int i = 0; i < 2; i++) {
		rr_socket_t a;

		CHECK(rr_socket_accept(&lst, (uint32_t) rrt_ms(5000u), &a) == RR_OK);

		long ms = rrt_raw_hold(a.fd, i == 1, (long) rrt_ms(8000u));

		rr_socket_close(&a);
		CHECK(ms >= 1500 && ms < (long) rrt_ms(5000u));
	}

	rr_net_peers_stop(n2.p);
	rr_socket_close(&lst);
	return 0;
}

/* The lowest handshake limit still lets two nodes on one host connect. */
static int test_short_handshake(void)
{
	node_t pair[2];
	uint16_t p1 = rrt_port_reserve();
	uint16_t p2 = rrt_port_reserve();
	int32_t pid1[1] = {2};
	uint16_t pport1[1] = {p2};
	int32_t pid2[1] = {1};
	uint16_t pport2[1] = {p1};

	memset(pair, 0, sizeof(pair));
	CHECK(p1 != 0 && p2 != 0);
	handshake_override = 100;
	CHECK(start_node(&pair[0], 1, p1, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);
	CHECK(start_node(&pair[1], 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	handshake_override = 0;
	CHECK(deliver(pair, 2, &pair[0], &pair[1], vote(90), 15000) == 0);
	rr_net_peers_stop(pair[0].p);
	rr_net_peers_stop(pair[1].p);
	return 0;
}

/* Stop does not wait out a handshake in progress, on the dial side or the accept side. */
static int test_stop_mid_handshake(void)
{
	node_t n2;
	rr_socket_t lst;
	rr_socket_t dialed;
	rr_socket_t raw;
	uint16_t p2 = rrt_port_reserve();
	uint16_t px = rrt_port_reserve();
	int32_t pid2[1] = {3};
	uint16_t pport2[1] = {px};

	memset(&n2, 0, sizeof(n2));
	CHECK(p2 != 0 && px != 0);
	CHECK(rr_socket_listen("127.0.0.1", px, &lst) == RR_OK);
	handshake_override = 60000;
	CHECK(start_node(&n2, 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	handshake_override = 0;
	CHECK(rr_socket_accept(&lst, (uint32_t) rrt_ms(5000u), &dialed) == RR_OK);
	CHECK(rr_socket_connect("127.0.0.1", p2, 2000, &raw) == RR_OK);
	sleep_ms(300);

	uint64_t t0 = now_ms();

	rr_net_peers_stop(n2.p);
	CHECK(now_ms() - t0 < rrt_ms(2000u));
	rr_socket_close(&raw);
	rr_socket_close(&dialed);
	rr_socket_close(&lst);
	return 0;
}

#define REFUSALS_MAX 16

static _Atomic int refusals;
static _Atomic uint64_t refused_at[REFUSALS_MAX];

static void refusal_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "it is not a peer that dials this node") != NULL) {
		int i = atomic_fetch_add(&refusals, 1);

		if (i < REFUSALS_MAX) {
			atomic_store(&refused_at[i], now_ms());
		}
	} else if (level >= RR_LOG_ERROR) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

static int wait_refusals(node_t *pair, int want)
{
	for (uint64_t end = now_ms() + rrt_ms(20000); atomic_load(&refusals) < want;) {
		CHECK(now_ms() < end);
		pump(pair, 2, 10);
	}

	return 0;
}

/* The pause before a redial doubles while node 2 refuses each link, and data received resets it. */
static int test_redial_backoff(void)
{
	node_t pair[2];
	int32_t pid1[1] = {2};
	uint16_t p1 = rrt_port_reserve();
	uint16_t p2 = rrt_port_reserve();
	uint16_t pport1[1] = {p2};

	memset(pair, 0, sizeof(pair));
	CHECK(p1 != 0 && p2 != 0);
	atomic_store(&refusals, 0);
	rr_log_set_sink(refusal_sink, NULL);
	rr_log_set_level(RR_LOG_WARN);

	/* Node 2 has no peer: it refuses each link of node 1. */
	CHECK(start_node(&pair[1], 2, p2, NULL, NULL, 0, "node2", DIR_NAME "/ca.crt") == 0);
	CHECK(start_node(&pair[0], 1, p1, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);

	/* Pauses of 500 and 1,000 ms lie between the first three links: a flat 500 ms gives 1,000. */
	CHECK(wait_refusals(pair, 3) == 0);
	CHECK(atomic_load(&refused_at[2]) - atomic_load(&refused_at[0]) >= 1400);

	/* Node 1 is in a pause of 2,000 ms, and the next would be 4,000 ms. It hears node 2 first. */
	rr_net_peer_t peer = {.id = 1, .host = "127.0.0.1", .port = p1};

	CHECK(rr_net_peers_add(pair[1].p, &peer) == RR_OK);
	CHECK(deliver(pair, 2, &pair[1], &pair[0], vote(40), 10000) == 0);

	int before = atomic_load(&refusals);

	CHECK(before + 2 <= REFUSALS_MAX);
	CHECK(rr_net_peers_remove(pair[1].p, 1) == RR_OK);

	/* Refused again, node 1 starts over at 500 ms. */
	CHECK(wait_refusals(pair, before + 2) == 0);
	CHECK(atomic_load(&refused_at[before + 1]) - atomic_load(&refused_at[before]) < 2500);

	rr_net_peers_stop(pair[0].p);
	rr_net_peers_stop(pair[1].p);
	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	return 0;
}

static uint64_t cpu_us(void)
{
	uint64_t user = 0;
	uint64_t sys = 0;

	rr_clock_cpu_us(&user, &sys);
	return user + sys;
}

/* Two nodes on one host, each with the other as its peer, and the link up. */
static int start_pair(node_t *pair, uint64_t queue2)
{
	uint16_t p1 = rrt_port_reserve();
	uint16_t p2 = rrt_port_reserve();
	int32_t pid1[1] = {2};
	uint16_t pport1[1] = {p2};
	int32_t pid2[1] = {1};
	uint16_t pport2[1] = {p1};

	memset(pair, 0, 2 * sizeof(*pair));
	CHECK(p1 != 0 && p2 != 0);
	CHECK(start_node(&pair[0], 1, p1, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);
	queue_override = queue2;
	CHECK(start_node(&pair[1], 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	queue_override = 0;
	CHECK(deliver(pair, 2, &pair[0], &pair[1], vote(80), 15000) == 0);
	CHECK(deliver(pair, 2, &pair[1], &pair[0], vote(81), 15000) == 0);
	return 0;
}

static void stop_pair(node_t *pair)
{
	rr_net_peers_stop(pair[0].p);
	rr_net_peers_stop(pair[1].p);
	pair[0].p = NULL;
	pair[1].p = NULL;
}

/* A connection that stalls in its handshake does not hold up a node that reconnects. */
static int test_stalled_accept(void)
{
	node_t pair[2];

	handshake_override = (uint32_t) rrt_ms(5000u);
	CHECK(start_pair(pair, 0) == 0);

	int stall = rrt_raw_stall(pair[1].port);
	int32_t pid1[1] = {2};
	uint16_t pport1[1] = {pair[1].port};

	CHECK(stall >= 0);
	sleep_ms(100);
	rr_net_peers_stop(pair[0].p);
	pair[0].p = NULL;
	CHECK(start_node(&pair[0], 1, pair[0].port, pid1, pport1, 1, "node1", DIR_NAME "/ca.crt") == 0);
	handshake_override = 0;

	uint64_t start = now_ms();
	int rc = deliver(pair, 2, &pair[0], &pair[1], vote(95), 15000);
	uint64_t ms = now_ms() - start;

	close(stall);
	stop_pair(pair);
	CHECK(rc == 0);
	CHECK(ms < rrt_ms(1500u));
	return 0;
}

/*
 * An idle loop sleeps without spinning, a message queued from another thread goes out without
 * waiting for a timeout, and a burst larger than one pass all arrives.
 */
static int test_idle_and_wake(void)
{
	node_t pair[2];

	CHECK(start_pair(pair, 0) == 0);
	pump(pair, 2, 300);

	uint64_t cpu0 = cpu_us();

	sleep_ms(2000);
	CHECK(cpu_us() - cpu0 < 200000u);

	rr_consensus_msg_t m = vote(82);
	uint64_t got = pair[1].got;
	uint64_t t0 = now_ms();

	m.last_log_idx = ++last_tag;
	CHECK(rr_net_peers_send(pair[0].p, GROUP, 2, &m) == RR_OK);

	while (pair[1].got == got) {
		CHECK(now_ms() - t0 < rrt_ms(3000u));
		pump(pair, 2, 2);
	}

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_RESP;
	m.success = 1;
	pair[1].last_msg_id = 0;
	got = pair[1].got;

	for (uint64_t i = 1; i <= 1000; i++) {
		m.msg_id = i;
		CHECK(rr_net_peers_send(pair[0].p, GROUP, 2, &m) == RR_OK);
	}

	for (t0 = now_ms(); pair[1].got < got + 1000;) {
		CHECK(now_ms() - t0 < rrt_ms(5000u));
		pump(pair, 2, 2);
	}

	CHECK(pair[1].got == got + 1000 && pair[1].out_of_order == 0);
	stop_pair(pair);
	return 0;
}

/*
 * A full queue of received messages stops the reads of the link without spinning, and a drain
 * starts them again: nothing is lost or reordered.
 */
static int test_full_inbound(void)
{
	enum { COUNT = 400 };
	node_t pair[2];
	static uint8_t payload[16u * 1024u];
	rr_consensus_entry_t e;
	rr_consensus_msg_t m;

	CHECK(start_pair(pair, 64u * 1024u) == 0);
	memset(&e, 0, sizeof(e));
	e.term = 3;
	e.kind = 4;
	e.payload = payload;
	e.payload_len = sizeof(payload);
	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = 3;
	m.leader_id = 1;
	m.entries = &e;
	m.entry_count = 1;

	uint64_t got = pair[1].got;
	uint64_t dups = pair[1].dups;

	for (int i = 0; i < COUNT; i++) {
		m.msg_id = ++last_tag;
		CHECK(rr_net_peers_send(pair[0].p, GROUP, 2, &m) == RR_OK);
	}

	/* Nobody drains node 2: its loop must wait, not poll a readable socket. */
	sleep_ms(300);

	uint64_t cpu0 = cpu_us();

	sleep_ms(1000);
	CHECK(cpu_us() - cpu0 < 400000u);
	CHECK(pair[1].got == got);

	for (uint64_t t0 = now_ms(); pair[1].got < got + COUNT;) {
		CHECK(now_ms() - t0 < rrt_ms(10000u));
		rr_net_peers_drain(pair[1].p, 1, on_recv, &pair[1]);
		rr_net_peers_drain(pair[0].p, 64, on_recv, &pair[0]);
		sleep_ms(1);
	}

	CHECK(pair[1].got == got + COUNT && pair[1].dups == dups);
	stop_pair(pair);
	return 0;
}

/* A removed peer lets its dial go at once and the slot can be added again. */
static int test_remove_mid_dial(void)
{
	node_t n2;
	rr_socket_t lst;
	rr_socket_t dialed;
	uint16_t p2 = rrt_port_reserve();
	uint16_t px = rrt_port_reserve();
	int32_t pid2[1] = {3};
	uint16_t pport2[1] = {px};

	memset(&n2, 0, sizeof(n2));
	CHECK(p2 != 0 && px != 0);
	CHECK(rr_socket_listen("127.0.0.1", px, &lst) == RR_OK);
	handshake_override = 60000;
	CHECK(start_node(&n2, 2, p2, pid2, pport2, 1, "node2", DIR_NAME "/ca.crt") == 0);
	handshake_override = 0;
	CHECK(rr_socket_accept(&lst, (uint32_t) rrt_ms(5000u), &dialed) == RR_OK);

	uint64_t t0 = now_ms();

	CHECK(rr_net_peers_remove(n2.p, 3) == RR_OK);
	CHECK(now_ms() - t0 < 100u);

	long ms = rrt_raw_hold(dialed.fd, false, (long) rrt_ms(5000u));

	rr_socket_close(&dialed);
	CHECK(ms >= 0 && ms < (long) rrt_ms(1000u));

	rr_net_peer_t again = {.id = 3, .host = "127.0.0.1", .port = px};

	CHECK(rr_net_peers_add(n2.p, &again) == RR_OK);
	CHECK(rr_socket_accept(&lst, (uint32_t) rrt_ms(5000u), &dialed) == RR_OK);
	rr_socket_close(&dialed);
	rr_net_peers_stop(n2.p);
	rr_socket_close(&lst);
	return 0;
}

#ifdef RR_TEST_HOOKS
static _Atomic int idle_closes;

static void idle_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	if (strstr(buf, "nothing received for 500 ms") != NULL) {
		atomic_fetch_add(&idle_closes, 1);
	} else if (level >= RR_LOG_ERROR) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

/* A live link that hears nothing within the idle limit is closed. */
static int test_idle_close(void)
{
	node_t pair[2];

	CHECK(start_pair(pair, 0) == 0);
	atomic_store(&idle_closes, 0);
	rr_log_set_sink(idle_sink, NULL);
	rr_log_set_level(RR_LOG_WARN);
	rr_net_peers_test_set_idle_ms(pair[0].p, 500);

	for (uint64_t t0 = now_ms(); atomic_load(&idle_closes) == 0;) {
		CHECK(now_ms() - t0 < rrt_ms(3000u));
		pump(pair, 2, 10);
	}

	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	rr_net_peers_test_set_idle_ms(pair[0].p, 0);
	CHECK(deliver(pair, 2, &pair[0], &pair[1], vote(83), 15000) == 0);
	stop_pair(pair);
	return 0;
}
#else
static int test_idle_close(void)
{
	return 0;
}
#endif

#ifdef RR_TEST_HOOKS
static uint64_t threads_now(void)
{
	rr_proc_stats_t st;

	return rr_proc_stats_get(&st) == RR_OK ? st.threads : 0;
}

/* Wait until the process runs this many threads: a joined thread may leave the count late. */
static int threads_become(uint64_t want)
{
	uint64_t seen = 0;

	for (uint64_t t0 = now_ms(); now_ms() - t0 < rrt_ms(2000u); sleep_ms(10)) {
		seen = threads_now();

		if (seen == want) {
			return 0;
		}
	}

	fprintf(stderr, "threads: expected %llu, the process runs %llu\n", (unsigned long long) want,
	        (unsigned long long) seen);
	return 1;
}

/* The thread count once threads of earlier cases have left it: the same for 200 ms. */
static uint64_t threads_settled(void)
{
	uint64_t last = threads_now();
	unsigned same = 0;

	for (uint64_t t0 = now_ms(); same < 20u && now_ms() - t0 < rrt_ms(5000u); sleep_ms(10)) {
		uint64_t now = threads_now();

		same = now == last ? same + 1u : 0u;
		last = now;
	}

	return same >= 20u ? last : 0;
}

/* Start node 1 with count peers that never answer: every link dials and waits. */
static int start_lonely(node_t *n, uint32_t threads, int32_t *ids, uint16_t *ports, size_t count)
{
	uint16_t own = rrt_port_reserve();

	CHECK(own != 0);

	for (size_t i = 0; i < count; i++) {
		ids[i] = (int32_t) i + 2;
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	memset(n, 0, sizeof(*n));
	threads_override = threads;
	CHECK(start_node(n, 1, own, ids, ports, count, "node1", DIR_NAME "/ca.crt") == 0);
	threads_override = 0;
	return 0;
}

/* Add a peer again once its removed slot was let go. */
static int add_back(rr_net_peers_t *p, int32_t id, uint16_t port)
{
	rr_net_peer_t peer = {.id = id, .host = "127.0.0.1", .port = port};

	for (uint64_t t0 = now_ms(); now_ms() - t0 < rrt_ms(2000u); sleep_ms(10)) {
		rr_status_t st = rr_net_peers_add(p, &peer);

		if (st != RR_ERR_NOMEM) {
			return st == RR_OK ? 0 : 1;
		}
	}

	return 1;
}

/* The node layer runs an accept thread, a resolver and its loops, whatever the number of peers. */
static int test_thread_count(void)
{
	const uint32_t loops[] = {0u, 3u}; /* 0 means 1 */
	int32_t ids[RR_NET_LINKS_MAX];
	uint16_t ports[RR_NET_LINKS_MAX];
	size_t count = RR_NET_LINKS_MAX - 1u;

	rrt_port_mark();

	for (size_t k = 0; k < sizeof(loops) / sizeof(loops[0]); k++) {
		node_t n;
		uint64_t before = threads_settled();

		CHECK(before != 0);
		CHECK(start_lonely(&n, loops[k], ids, ports, count) == 0);

		uint64_t want = before + 2u + (loops[k] != 0 ? loops[k] : 1u);

		CHECK(threads_become(want) == 0);

		for (size_t i = 0; i < 5; i++) {
			CHECK(rr_net_peers_remove(n.p, ids[i]) == RR_OK);
		}

		for (size_t i = 0; i < 5; i++) {
			CHECK(add_back(n.p, ids[i], ports[i]) == 0);
		}

		sleep_ms(200);
		CHECK(threads_now() == want);
		rr_net_peers_stop(n.p);
		CHECK(threads_become(before) == 0);
		rrt_port_rewind();
	}

	return 0;
}

static _Atomic int loop_of[RR_NET_LINKS_MAX + 2u]; /* by node id: 1 + the loop of its link */

static void loop_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	static const char head[] = "connection to node ";
	static const char mid[] = " on loop ";
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	const char *at = strstr(buf, head);
	char *end = NULL;
	long id = at != NULL ? strtol(at + strlen(head), &end, 10) : 0;
	long loop = -1;

	if (end != NULL && strncmp(end, mid, strlen(mid)) == 0) {
		loop = strtol(end + strlen(mid), &end, 10);
	}

	if (loop >= 0 && id > 0 && id < (long) (RR_NET_LINKS_MAX + 2u)) {
		atomic_store(&loop_of[id], (int) loop + 1);
	} else if (level >= RR_LOG_ERROR) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

static int loop_seen(int32_t id)
{
	for (uint64_t t0 = now_ms(); now_ms() - t0 < rrt_ms(2000u); sleep_ms(5)) {
		int v = atomic_load(&loop_of[id]);

		if (v != 0) {
			return v - 1;
		}
	}

	return -1;
}

/*
 * Links go to the loops by slot, in turn. All slots are full, so the peer added back takes the
 * slot it had, and its loop.
 */
static int test_pinning(void)
{
	node_t n;
	int32_t ids[RR_NET_LINKS_MAX];
	uint16_t ports[RR_NET_LINKS_MAX];
	size_t count = RR_NET_LINKS_MAX;

	for (size_t i = 0; i < RR_NET_LINKS_MAX + 2u; i++) {
		atomic_store(&loop_of[i], 0);
	}

	/* The ports test_thread_count marked and gave back: 17 more would pass the limit. */
	rr_log_set_sink(loop_sink, NULL);
	rr_log_set_level(RR_LOG_DEBUG);
	CHECK(start_lonely(&n, 3, ids, ports, count) == 0);

	for (size_t i = 0; i < count; i++) {
		CHECK(loop_seen(ids[i]) == (int) (i % 3u));
	}

	atomic_store(&loop_of[ids[1]], 0);
	CHECK(rr_net_peers_remove(n.p, ids[1]) == RR_OK);
	CHECK(add_back(n.p, ids[1], ports[1]) == 0);
	CHECK(loop_seen(ids[1]) == 1);

	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	rr_net_peers_stop(n.p);
	rrt_port_rewind();
	return 0;
}

static _Atomic int attaches[RR_NET_LINKS_MAX + 2u]; /* by node id: times a loop took the link */

static void attach_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	static const char head[] = "connection to node ";
	char buf[RR_LOG_LINE_MAX + 1];

	memcpy(buf, line, len);
	buf[len] = '\0';

	const char *at = strstr(buf, head);
	long id = at != NULL ? strtol(at + strlen(head), NULL, 10) : -1;

	if (at != NULL && strstr(at, " on loop ") != NULL && id >= 0 &&
	    id < (long) (RR_NET_LINKS_MAX + 2u)) {
		atomic_fetch_add(&attaches[id], 1);
	} else if (level >= RR_LOG_ERROR) {
		rr_log_stderr_sink(ctx, level, line, len);
	}
}

static int attaches_become(int32_t id, int want)
{
	for (uint64_t t0 = now_ms(); now_ms() - t0 < rrt_ms(2000u); sleep_ms(5)) {
		if (atomic_load(&attaches[id]) == want) {
			return 0;
		}
	}

	return 1;
}

static int parked(rr_net_peers_t *p, uint32_t at)
{
	for (uint64_t t0 = now_ms(); now_ms() - t0 < rrt_ms(2000u); sleep_ms(1)) {
		if (rr_net_peers_test_park(p, at) == 1u) {
			return 0;
		}
	}

	return 1;
}

/*
 * A removed link that its loop let go while a post put it back on the ready list keeps its slot
 * until the loop took it, and the loop does not take it back.
 */
static int test_remove_while_posted(void)
{
	node_t n;
	int32_t ids[3] = {2, 3, 4};
	uint16_t ports[3];

	rrt_port_mark();

	uint16_t own = rrt_port_reserve();

	CHECK(own != 0);

	for (size_t i = 0; i < 3; i++) {
		ports[i] = rrt_port_reserve();
		CHECK(ports[i] != 0);
	}

	for (size_t i = 0; i < RR_NET_LINKS_MAX + 2u; i++) {
		atomic_store(&attaches[i], 0);
	}

	rr_log_set_sink(attach_sink, NULL);
	rr_log_set_level(RR_LOG_DEBUG);

	/* Every peer has a lower id: the links wait for them, so only posts wake the loop. */
	memset(&n, 0, sizeof(n));
	threads_override = 1;
	CHECK(start_node(&n, 5, own, ids, ports, 3, "node1", DIR_NAME "/ca.crt") == 0);
	threads_override = 0;

	for (size_t i = 0; i < 3; i++) {
		CHECK(attaches_become(ids[i], 1) == 0);
	}

	CHECK(rr_net_peers_test_park(n.p, RR_NET_TEST_PARK_TAKEN) == 0u);
	rr_net_peers_close_link(n.p, 2);
	CHECK(parked(n.p, RR_NET_TEST_PARK_TAKEN) == 0);
	CHECK(rr_net_peers_remove(n.p, 2) == RR_OK);
	CHECK(parked(n.p, RR_NET_TEST_PARK_RAN) == 0);
	CHECK(rr_net_peers_remove(n.p, 3) == RR_OK);
	CHECK(rr_net_peers_test_park(n.p, RR_NET_TEST_PARK_OFF) == 0u);

	sleep_ms(200);
	CHECK(atomic_load(&attaches[0]) == 0);
	CHECK(atomic_load(&attaches[2]) == 1);
	CHECK(add_back(n.p, 2, ports[0]) == 0);
	CHECK(attaches_become(2, 2) == 0);
	CHECK(atomic_load(&attaches[0]) == 0);
	CHECK(atomic_load(&attaches[3]) == 1);

	rr_log_set_level(RR_LOG_ERROR);
	rr_log_set_sink(NULL, NULL);
	rr_net_peers_stop(n.p);
	rrt_port_rewind();
	return 0;
}
#else
static int test_thread_count(void)
{
	return 0;
}

static int test_pinning(void)
{
	return 0;
}

static int test_remove_while_posted(void)
{
	return 0;
}
#endif

static int test_bad_config(void)
{
	rr_net_peers_t *p = NULL;
	rr_net_peers_config_t cfg;
	rr_net_peer_t peers[1] = {{1, "127.0.0.1", 9}};

	memset(&cfg, 0, sizeof(cfg));
	cfg.node_id = 1;
	cfg.listen_addr = "127.0.0.1";
	cfg.cert_path = DIR_NAME "/node1.crt";
	cfg.key_path = DIR_NAME "/node1.key";
	cfg.ca_path = DIR_NAME "/ca.crt";
	cfg.peers = peers;
	cfg.peer_count = 1; /* a peer with this node's id */
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_INVALID);

	cfg.peer_count = 0;
	cfg.cert_path = DIR_NAME "/missing.crt";
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_CRYPTO);

	/* The host check comes before the certificate is read: CRYPTO means the host passed. */
	char longest[RR_NODE_HOST_MAX + 2];

	memset(longest, 'h', sizeof(longest) - 1u);
	longest[sizeof(longest) - 1u] = '\0';
	peers[0].id = 2;
	peers[0].host = longest;
	cfg.peer_count = 1;
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_INVALID);
	longest[RR_NODE_HOST_MAX] = '\0';
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_CRYPTO);

	/* At most one loop per link: the check comes before the certificate is read. */
	cfg.threads = RR_NET_LINKS_MAX + 1u;
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_INVALID);
	cfg.threads = RR_NET_LINKS_MAX;
	CHECK(rr_net_peers_start(&cfg, &p) == RR_ERR_CRYPTO);
	return 0;
}

static void clean(void)
{
	static const char *files[] = {
	    "ca.crt",         "other-ca.crt",   "node1.crt",    "node1.key",   "node2.crt",
	    "node2.key",      "node3.crt",      "node3.key",    "node4.crt",   "node4.key",
	    "rogue-name.crt", "rogue-name.key", "rogue-ca.crt", "rogue-ca.key"};
	char path[128];

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), DIR_NAME "/%s", files[i]);
		rr_file_unlink(path);
	}

	rr_dir_remove(DIR_NAME);
}

int main(void)
{
	node_t nodes[NODES];
	int rc;

	memset(nodes, 0, sizeof(nodes));
	rr_log_set_level(RR_LOG_ERROR);
	clean();

	rc = make_pki() != 0 || test_bad_config() != 0 || test_dial_address() != 0 ||
	     test_fresh() != 0 || test_redial_backoff() != 0 || test_wrong_hello_id() != 0 ||
	     test_dial_deadline() != 0 || test_short_handshake() != 0 ||
	     test_stop_mid_handshake() != 0 || test_stalled_accept() != 0 ||
	     test_idle_and_wake() != 0 || test_full_inbound() != 0 || test_remove_mid_dial() != 0 ||
	     test_idle_close() != 0 || test_thread_count() != 0 || test_pinning() != 0 ||
	     test_remove_while_posted() != 0 || test_cluster(nodes) != 0 ||
	     test_order_and_size(nodes) != 0 || test_remove_and_add(nodes) != 0 ||
	     test_unknown_peer_and_bad_message(nodes) != 0 ||
	     test_refused_message_closes_link(nodes) != 0 || test_restart(nodes) != 0 ||
	     test_tls_reload(nodes) != 0 || test_aux_queue_full(nodes) != 0 || test_impostors() != 0;

	for (int i = 0; i < NODES; i++) {
		rr_net_peers_stop(nodes[i].p);
	}

	rrt_ca_free(&ca);
	rrt_ca_free(&other_ca);

	if (getenv("RR_TEST_KEEP") == NULL) {
		clean();
	}

	if (rc == 0) {
		rr_mem_stats_t st;

		rr_mem_get_stats(RR_MEM_NET, &st);

		if (st.used_bytes != 0) {
			fprintf(stderr, "FAIL leaked %llu bytes\n", (unsigned long long) st.used_bytes);
			return 1;
		}

		puts("net_peers: ok");
	}

	return rc;
}
