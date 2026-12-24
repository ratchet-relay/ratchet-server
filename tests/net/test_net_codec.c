/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/msg.h"
#include "ratchet/net/peer_members_frame.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static uint8_t buf[4096];

static int round_trip(const rr_consensus_msg_t *m, rr_net_decoded_t *d)
{
	size_t size = 0;
	size_t len = 0;

	CHECK(rr_net_msg_size(m, &size) == RR_OK);
	CHECK(size <= sizeof(buf));
	CHECK(rr_net_msg_encode(m, buf, size, &len) == RR_OK && len == size);
	CHECK(rr_net_msg_decode(buf, len, d) == RR_OK);
	return 0;
}

static int test_vote(void)
{
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;

	m.type = RR_CONSENSUS_VOTE_REQ;
	m.term = 7;
	m.prevote = 1;
	m.candidate_id = 3;
	m.last_log_idx = 99;
	m.last_log_term = 6;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.type == m.type && d.msg.term == 7 && d.msg.prevote == 1);
	CHECK(d.msg.candidate_id == 3 && d.msg.last_log_idx == 99 && d.msg.last_log_term == 6);
	rr_net_decoded_release(&d);

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_VOTE_RESP;
	m.term = 8;
	m.request_term = 7;
	m.vote_granted = 1;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.term == 8 && d.msg.request_term == 7 && d.msg.vote_granted == 1);
	CHECK(d.msg.prevote == 0);
	rr_net_decoded_release(&d);
	return 0;
}

static int test_append(void)
{
	static const uint8_t p1[] = {1, 2, 3};
	static const uint8_t p2[] = {9};
	rr_consensus_entry_t es[3] = {{0, 4, 4, p1, 3}, {0, 5, 1, NULL, 0}, {0, 5, 4, p2, 1}};
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = 5;
	m.leader_id = 2;
	m.msg_id = 1ull << 40;
	m.prev_log_idx = 10;
	m.prev_log_term = 4;
	m.leader_commit = 9;
	m.entries = es;
	m.entry_count = 3;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.leader_id == 2 && d.msg.msg_id == (1ull << 40) && d.msg.prev_log_idx == 10);
	CHECK(d.msg.prev_log_term == 4 && d.msg.leader_commit == 9 && d.msg.entry_count == 3);
	CHECK(d.msg.entries[0].term == 4 && d.msg.entries[0].kind == 4);
	CHECK(d.msg.entries[0].payload_len == 3 && memcmp(d.msg.entries[0].payload, p1, 3) == 0);
	CHECK(d.msg.entries[1].kind == 1 && d.msg.entries[1].payload_len == 0);
	CHECK(d.msg.entries[2].payload_len == 1 && d.msg.entries[2].payload[0] == 9);
	rr_net_decoded_release(&d);

	m.entry_count = 0;
	m.entries = NULL;
	CHECK(round_trip(&m, &d) == 0 && d.msg.entry_count == 0 && d.msg.entries == NULL);
	rr_net_decoded_release(&d);

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_APPEND_RESP;
	m.term = 5;
	m.msg_id = 77;
	m.success = 1;
	m.current_idx = 12;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.msg_id == 77 && d.msg.success == 1 && d.msg.current_idx == 12);
	rr_net_decoded_release(&d);
	return 0;
}

/* Every cut of a valid body, and one extra byte, is rejected. */
static int test_truncation(void)
{
	static const uint8_t p1[] = {1, 2, 3};
	rr_consensus_entry_t e = {0, 4, 4, p1, 3};
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t len = 0;

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.term = 5;
	m.leader_id = 2;
	m.entries = &e;
	m.entry_count = 1;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_OK);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_net_msg_decode(buf, cut, &d) == RR_ERR_CORRUPT);
	}

	buf[len] = 0;
	CHECK(rr_net_msg_decode(buf, len + 1, &d) == RR_ERR_CORRUPT);
	return 0;
}

static int test_malformed(void)
{
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t len = 0;

	m.type = RR_CONSENSUS_VOTE_REQ;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_OK);

	buf[0] = 0;
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	buf[0] = 5;
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	buf[0] = RR_CONSENSUS_VOTE_REQ;

	buf[9] = 2; /* prevote must be 0 or 1 */
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	buf[9] = 0;

	rr_put_le32(buf + 10, 0x80000000u); /* a negative node id */
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);

	m.type = RR_CONSENSUS_APPEND_REQ;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_OK);
	rr_put_le32(buf + 45, 1000); /* more entries than bytes */
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 45, RR_NET_MSG_MAX_ENTRIES + 1);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);

	rr_mem_stats_t st;

	rr_mem_get_stats(RR_MEM_NET, &st);
	CHECK(st.used_bytes == 0);
	return 0;
}

/* TIMEOUT_NOW: term and leader id, every cut and one extra byte rejected, no negative id. */
static int test_timeout_now(void)
{
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t len = 0;

	m.type = RR_CONSENSUS_TIMEOUT_NOW;
	m.term = 1ull << 40;
	m.leader_id = INT32_MAX;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.type == RR_CONSENSUS_TIMEOUT_NOW && d.msg.term == (1ull << 40));
	CHECK(d.msg.leader_id == INT32_MAX);
	rr_net_decoded_release(&d);

	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_OK && len == 13);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_net_msg_decode(buf, cut, &d) == RR_ERR_CORRUPT);
	}

	buf[len] = 0;
	CHECK(rr_net_msg_decode(buf, len + 1, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 9, 0x80000000u);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	buf[0] = RR_CONSENSUS_TIMEOUT_NOW + 1;
	rr_put_le32(buf + 9, 1);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);

	m.leader_id = -1;
	CHECK(rr_net_msg_size(&m, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_entry_length_lies(void)
{
	static const uint8_t p1[] = {1, 2, 3};
	rr_consensus_entry_t e = {0, 4, 4, p1, 3};
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t len = 0;

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.entries = &e;
	m.entry_count = 1;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_OK);
	rr_put_le32(buf + 49 + 9, 4); /* payload length one too long */
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 49 + 9, RR_TXN_ENTRY_MAX_BYTES + 1);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);

	rr_mem_stats_t st;

	rr_mem_get_stats(RR_MEM_NET, &st);
	CHECK(st.used_bytes == 0);
	return 0;
}

static int test_encode_rejects(void)
{
	rr_consensus_msg_t m = {0};
	size_t len = 0;
	rr_consensus_entry_t e = {0, 1, 4, NULL, 5};

	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_ERR_INVALID); /* type 0 */

	m.type = RR_CONSENSUS_VOTE_REQ;
	m.candidate_id = -1;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	m.candidate_id = 1;
	CHECK(rr_net_msg_encode(&m, buf, 10, &len) == RR_ERR_INVALID); /* too small */

	m.type = RR_CONSENSUS_APPEND_REQ;
	m.entries = &e;
	m.entry_count = 1;
	CHECK(rr_net_msg_encode(&m, buf, sizeof(buf), &len) == RR_ERR_INVALID); /* payload NULL */

	e.payload_len = RR_TXN_ENTRY_MAX_BYTES + 1;
	CHECK(rr_net_msg_size(&m, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_frame(void)
{
	static const uint8_t body[] = {1, 2, 3, 4, 5};
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t h;

	rr_net_frame_header_encode(hdr, RR_NET_FRAME_CONSENSUS, body, sizeof(body));
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK);
	CHECK(h.type == RR_NET_FRAME_CONSENSUS && h.body_len == sizeof(body));
	CHECK(rr_net_frame_check(hdr, body, sizeof(body)) == RR_OK);

	/* A flipped bit anywhere in the header or the body fails decode or the CRC. */
	for (size_t i = 0; i < sizeof(hdr); i++) {
		uint8_t bad[RR_NET_FRAME_HEADER_BYTES];

		memcpy(bad, hdr, sizeof(bad));
		bad[i] ^= 0x10;
		CHECK(rr_net_frame_header_decode(bad, &h) != RR_OK ||
		      rr_net_frame_check(bad, body, sizeof(body)) != RR_OK);
	}

	for (size_t i = 0; i < sizeof(body); i++) {
		uint8_t bad[sizeof(body)];

		memcpy(bad, body, sizeof(bad));
		bad[i] ^= 1;
		CHECK(rr_net_frame_check(hdr, bad, sizeof(bad)) == RR_ERR_CORRUPT);
	}

	rr_net_frame_header_encode(hdr, RR_NET_FRAME_HELLO, NULL, 0);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.body_len == 0);
	CHECK(rr_net_frame_check(hdr, NULL, 0) == RR_OK);

	rr_net_frame_header_encode(hdr, RR_NET_FRAME_HELLO, NULL, 0);
	rr_put_le32(hdr + 8, RR_NET_FRAME_MAX_BODY + 1);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	rr_put_le32(hdr + 8, RR_NET_FRAME_MAX_BODY);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK);

	hdr[1] = 9;
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	hdr[1] = RR_NET_FRAME_HELLO;
	hdr[0] = 2;
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	return 0;
}

static int test_fragment_frame(void)
{
	static const uint8_t prefix[] = {RR_NET_FRAG_FIRST, 9, 0, 0, 0};
	static const uint8_t chunk[] = {7, 8, 9, 10};
	uint8_t joined[sizeof(prefix) + sizeof(chunk)];
	uint8_t a[RR_NET_FRAME_HEADER_BYTES];
	uint8_t b[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t h;

	memcpy(joined, prefix, sizeof(prefix));
	memcpy(joined + sizeof(prefix), chunk, sizeof(chunk));
	rr_net_frame_header_encode2(a, 0, RR_NET_FRAME_FRAGMENT, prefix, sizeof(prefix), chunk,
	                            sizeof(chunk));
	rr_net_frame_header_encode(b, RR_NET_FRAME_FRAGMENT, joined, sizeof(joined));
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(rr_net_frame_header_decode(a, &h) == RR_OK && h.type == RR_NET_FRAME_FRAGMENT);
	CHECK(h.body_len == sizeof(joined));
	CHECK(rr_net_frame_check(a, joined, sizeof(joined)) == RR_OK);

	rr_put_le32(a + 8, RR_NET_FRAGMENT_MAX_BODY);
	CHECK(rr_net_frame_header_decode(a, &h) == RR_OK);
	rr_put_le32(a + 8, RR_NET_FRAGMENT_MAX_BODY + 1);
	CHECK(rr_net_frame_header_decode(a, &h) == RR_ERR_CORRUPT);
	return 0;
}

static int test_hello(void)
{
	uint8_t b[RR_NET_HELLO_BYTES];
	rr_net_hello_t in = {5, false};
	rr_net_hello_t out;

	rr_net_hello_encode(&in, b);
	CHECK(rr_get_le32(b) == 5u);
	CHECK(rr_net_hello_decode(b, sizeof(b), &out) == RR_OK);
	CHECK(out.node_id == 5 && !out.fresh);
	CHECK(rr_net_hello_decode(b, sizeof(b) - 1, &out) == RR_ERR_CORRUPT);

	/* The fresh bit is bit 31 of the node id word and leaves the id alone. */
	in.fresh = true;
	in.node_id = 0x7fffffffu;
	rr_net_hello_encode(&in, b);
	CHECK(rr_get_le32(b) == 0xffffffffu);
	CHECK(rr_net_hello_decode(b, sizeof(b), &out) == RR_OK);
	CHECK(out.node_id == 0x7fffffffu && out.fresh);
	in.fresh = false;
	rr_net_hello_encode(&in, b);
	CHECK(rr_get_le32(b) == 0x7fffffffu);
	CHECK(RR_NET_HELLO_FRESH == 0x80000000u);

	/* The second word is reserved: a HELLO that sets it is refused. */
	rr_put_le32(b + 4, 1);
	CHECK(rr_net_hello_decode(b, sizeof(b), &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_frame_group(void)
{
	static const uint8_t body[] = {1, 2, 3};
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t h;

	/* A group id round-trips on every frame type that carries one. */
	static const uint32_t groups[] = {0, 7, 0xffffffffu};

	for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
		uint32_t group = groups[i];

		rr_net_frame_header_encode_group(hdr, group, RR_NET_FRAME_CONSENSUS, body, sizeof(body));
		CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.group_id == group);
		CHECK(rr_net_frame_check(hdr, body, sizeof(body)) == RR_OK);
		rr_net_frame_header_encode_group(hdr, group, RR_NET_FRAME_NODE_HEALTH, body, sizeof(body));
		CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.group_id == group);
		rr_net_frame_header_encode2(hdr, group, RR_NET_FRAME_FRAGMENT, body, 1, body + 1, 2);
		CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.group_id == group);
		CHECK(rr_net_frame_check(hdr, body, sizeof(body)) == RR_OK);
	}

	/* The CRC covers the group id: a changed id fails the check. */
	rr_net_frame_header_encode_group(hdr, 7, RR_NET_FRAME_CONSENSUS, body, sizeof(body));
	rr_put_le32(hdr + 4, 8);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK);
	CHECK(rr_net_frame_check(hdr, body, sizeof(body)) == RR_ERR_CORRUPT);

	/* A HELLO or a client frame names no group: a group id on it is a protocol error. */
	rr_net_frame_header_encode_group(hdr, 1, RR_NET_FRAME_HELLO, NULL, 0);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	rr_net_frame_header_encode_group(hdr, 1, RR_NET_FRAME_CLIENT_HELLO, NULL, 0);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	rr_net_frame_header_encode_group(hdr, 1, RR_NET_FRAME_PUBLISH, NULL, 0);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_ERR_CORRUPT);
	rr_net_frame_header_encode_group(hdr, 0, RR_NET_FRAME_PUBLISH, NULL, 0);
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.group_id == 0);

	CHECK(rr_net_frame_has_group(RR_NET_FRAME_CONSENSUS) &&
	      rr_net_frame_has_group(RR_NET_FRAME_FRAGMENT));
	CHECK(rr_net_frame_has_group(RR_NET_FRAME_CURSOR_UPDATE) &&
	      !rr_net_frame_has_group(RR_NET_FRAME_HELLO));
	return 0;
}

static void make_record(rr_record_t *r, uint8_t id, const char *value)
{
	memset(r, 0, sizeof(*r));
	memset(r->idem_key, id, RR_IDEM_KEY_BYTES);
	r->payload_tag = 0x100u + id;
	r->value = (const uint8_t *) value;
	r->value_len = (uint32_t) strlen(value);
}

static int test_publish_frames(void)
{
	uint8_t b[RR_NET_CLIENT_REPLY_MAX];
	uint8_t big[1024];
	size_t len = 0;
	uint32_t rid = 0;
	rr_net_begin_t be = {5, "orders"};
	rr_net_begin_t be2;

	CHECK(rr_net_begin_encode(&be, b, &len) == RR_OK && len == RR_NET_BEGIN_FIXED + 6u);
	CHECK(rr_net_begin_decode(b, len, &be2) == RR_OK);
	CHECK(be2.request_id == 5 && strcmp(be2.topic, "orders") == 0);
	CHECK(rr_net_begin_decode(b, len - 1, &be2) == RR_ERR_CORRUPT);
	CHECK(rr_net_begin_decode(b, len + 1, &be2) == RR_ERR_CORRUPT);
	CHECK(rr_net_begin_decode(b, RR_NET_BEGIN_FIXED, &be2) == RR_ERR_CORRUPT);
	CHECK(rr_net_begin_decode(b, RR_NET_BEGIN_FIXED - 1, &be2) == RR_ERR_CORRUPT);
	b[6] = 1;
	CHECK(rr_net_begin_decode(b, len, &be2) == RR_ERR_CORRUPT);
	be.topic[0] = '\0';
	CHECK(rr_net_begin_encode(&be, b, &len) == RR_ERR_INVALID);

	rr_net_begin_ok_t bo = {6, 30000};
	rr_net_begin_ok_t bo2;

	rr_net_begin_ok_encode(&bo, b);
	CHECK(rr_net_begin_ok_decode(b, RR_NET_BEGIN_OK_BYTES, &bo2) == RR_OK);
	CHECK(bo2.request_id == 6 && bo2.timeout_ms == 30000);
	CHECK(rr_net_begin_ok_decode(b, RR_NET_BEGIN_OK_BYTES - 1, &bo2) == RR_ERR_CORRUPT);

	rr_net_txn_ref_t tr = {7, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}};
	rr_net_txn_ref_t tr2;

	rr_net_txn_ref_encode(&tr, b);
	CHECK(rr_net_txn_ref_decode(b, RR_NET_COMMIT_BYTES, &tr2) == RR_OK);
	CHECK(tr2.request_id == 7 && memcmp(tr2.id, tr.id, RR_NET_TXN_ID_BYTES) == 0);
	CHECK(rr_net_txn_ref_decode(b, RR_NET_COMMIT_BYTES - 1, &tr2) == RR_ERR_CORRUPT);

	rr_net_commit_ok_t co = {8, 4242};
	rr_net_commit_ok_t co2;

	rr_net_commit_ok_encode(&co, b);
	CHECK(rr_net_commit_ok_decode(b, RR_NET_COMMIT_OK_BYTES, &co2) == RR_OK);
	CHECK(co2.request_id == 8 && co2.index == 4242);
	CHECK(rr_net_commit_ok_decode(b, RR_NET_COMMIT_OK_BYTES + 1, &co2) == RR_ERR_CORRUPT);

	rr_net_rollback_ok_encode(9, b);
	CHECK(rr_net_rollback_ok_decode(b, RR_NET_ROLLBACK_OK_BYTES, &rid) == RR_OK && rid == 9);
	CHECK(rr_net_rollback_ok_decode(b, 3, &rid) == RR_ERR_CORRUPT);

	rr_net_prepare_encode(10, b);
	CHECK(rr_net_prepare_decode(b, RR_NET_PREPARE_BYTES, &rid) == RR_OK && rid == 10);
	CHECK(rr_net_prepare_decode(b, RR_NET_PREPARE_BYTES + 1, &rid) == RR_ERR_CORRUPT);

	rr_net_txn_ref_t po = {.request_id = 11};
	rr_net_txn_ref_t po2;
	uint32_t group = 0;
	uint64_t index = 0;

	rr_net_txn_id_make(1, 123456789012ull, po.id);
	rr_net_prepare_ok_encode(&po, b);
	CHECK(rr_net_prepare_ok_decode(b, RR_NET_PREPARE_OK_BYTES, &po2) == RR_OK);
	CHECK(po2.request_id == 11 && memcmp(po2.id, po.id, RR_NET_TXN_ID_BYTES) == 0);
	CHECK(rr_net_prepare_ok_decode(b, RR_NET_PREPARE_OK_BYTES - 1, &po2) == RR_ERR_CORRUPT);
	rr_net_txn_id_split(po2.id, &group, &index);
	CHECK(group == 1 && index == 123456789012ull);

	/* A frame of two messages: head, then each message. */
	rr_record_t r1;
	rr_record_t r2;
	rr_net_publish_t head = {11, RR_NET_PUBLISH_IN_TXN, RR_NET_ACK_COMMIT, 2};
	size_t n = 0;

	make_record(&r1, 1, "first");
	make_record(&r2, 2, "second one");
	rr_net_publish_head_encode(&head, big);
	len = RR_NET_PUBLISH_FIXED;
	CHECK(rr_net_publish_msg_encode("orders", &r1, big + len, sizeof(big) - len, &n) == RR_OK);
	len += n;
	CHECK(rr_net_publish_msg_encode("payments.v1", &r2, big + len, sizeof(big) - len, &n) == RR_OK);
	len += n;

	rr_net_publish_t h2;
	rr_net_publish_iter_t it;
	rr_net_publish_msg_t m;

	CHECK(rr_net_publish_decode(big, len, &h2, &it) == RR_OK);
	CHECK(h2.request_id == 11 && h2.mode == RR_NET_PUBLISH_IN_TXN && h2.count == 2);
	CHECK(rr_net_publish_next(&it, &m) == RR_OK && strcmp(m.topic, "orders") == 0);
	CHECK(m.rec.value_len == 5 && memcmp(m.rec.value, "first", 5) == 0 && m.rec.idem_key[0] == 1);
	CHECK(rr_net_publish_finish(&it) == RR_ERR_CORRUPT);
	CHECK(rr_net_publish_next(&it, &m) == RR_OK && strcmp(m.topic, "payments.v1") == 0);
	CHECK(m.rec.value_len == 10 && rr_net_publish_finish(&it) == RR_OK);
	CHECK(rr_net_publish_next(&it, &m) == RR_ERR_CORRUPT);

	/* Every shorter body fails on the head or on a message. */
	for (size_t cut = 0; cut < len; cut++) {
		rr_status_t st = rr_net_publish_decode(big, cut, &h2, &it);

		for (uint16_t i = 0; st == RR_OK && i < h2.count; i++) {
			st = rr_net_publish_next(&it, &m);
		}

		CHECK(st != RR_OK || rr_net_publish_finish(&it) != RR_OK);
	}

	CHECK(rr_net_publish_decode(big, len + 1, &h2, &it) == RR_OK);
	CHECK(rr_net_publish_next(&it, &m) == RR_OK && rr_net_publish_next(&it, &m) == RR_OK);
	CHECK(rr_net_publish_finish(&it) == RR_ERR_CORRUPT);

	/* Bad head values. */
	uint8_t bad[RR_NET_PUBLISH_FIXED];

	memcpy(bad, big, sizeof(bad));
	bad[4] = 2;
	CHECK(rr_net_publish_decode(bad, sizeof(bad), &h2, &it) == RR_ERR_CORRUPT);
	memcpy(bad, big, sizeof(bad));
	bad[5] = 0;
	CHECK(rr_net_publish_decode(bad, sizeof(bad), &h2, &it) == RR_ERR_CORRUPT);
	memcpy(bad, big, sizeof(bad));
	rr_put_le16(bad + 6, 0);
	CHECK(rr_net_publish_decode(bad, sizeof(bad), &h2, &it) == RR_ERR_CORRUPT);
	rr_put_le16(bad + 6, RR_NET_PUBLISH_COUNT_MAX + 1u);
	CHECK(rr_net_publish_decode(bad, sizeof(bad), &h2, &it) == RR_ERR_CORRUPT);

	/* A bad topic name length, and a name that does not fit. */
	memcpy(bad, big, sizeof(bad));
	big[RR_NET_PUBLISH_FIXED] = 0;
	CHECK(rr_net_publish_decode(big, len, &h2, &it) == RR_OK);
	CHECK(rr_net_publish_next(&it, &m) == RR_ERR_CORRUPT);
	CHECK(rr_net_publish_msg_encode("", &r1, big, sizeof(big), &n) == RR_ERR_INVALID);
	CHECK(rr_net_publish_msg_encode("orders", &r1, big, 8, &n) == RR_ERR_INVALID);

	uint8_t st[RR_NET_PUBLISH_COUNT_MAX];
	uint8_t st2[RR_NET_PUBLISH_COUNT_MAX];
	uint16_t count = 0;

	st[0] = RR_NET_MSG_OK;
	st[1] = RR_NET_MSG_CONFLICT;
	rr_net_publish_ok_encode(12, st, 2, b, &len);
	CHECK(len == RR_NET_PUBLISH_OK_FIXED + 2u);
	CHECK(rr_net_publish_ok_decode(b, len, &rid, st2, &count) == RR_OK);
	CHECK(rid == 12 && count == 2 && st2[0] == RR_NET_MSG_OK && st2[1] == RR_NET_MSG_CONFLICT);
	CHECK(rr_net_publish_ok_decode(b, len - 1, &rid, st2, &count) == RR_ERR_CORRUPT);
	CHECK(rr_net_publish_ok_decode(b, len + 1, &rid, st2, &count) == RR_ERR_CORRUPT);
	b[7] = 1;
	CHECK(rr_net_publish_ok_decode(b, len, &rid, st2, &count) == RR_ERR_CORRUPT);

	memset(st, 0, sizeof(st));
	rr_net_publish_ok_encode(13, st, RR_NET_PUBLISH_COUNT_MAX, b, &len);
	CHECK(len == RR_NET_PUBLISH_OK_FIXED + RR_NET_PUBLISH_COUNT_MAX &&
	      len <= RR_NET_CLIENT_REPLY_MAX);
	return 0;
}

static int deprecation_is(uint16_t agreed, uint16_t node, uint16_t flags, uint16_t last)
{
	uint16_t f = 0xFFFFu;
	uint16_t l = 0xFFFFu;

	rr_net_server_hello_deprecation(agreed, node, &f, &l);
	CHECK(f == flags && l == last);
	return 0;
}

/* The rule on made-up versions: an agreed version of an older major than the node's. */
static int test_hello_deprecation(void)
{
	CHECK(deprecation_is(0x0001, 0x0001, 0, 0) == 0);
	CHECK(deprecation_is(0x0001, 0x0002, RR_NET_SERVER_HELLO_DEPRECATED, 0x0002) == 0);
	CHECK(deprecation_is(0x0002, 0x0003, RR_NET_SERVER_HELLO_DEPRECATED, 0x0003) == 0);
	CHECK(deprecation_is(0x0103, 0x0103, 0, 0) == 0);
	CHECK(deprecation_is(0x0100, 0x0105, 0, 0) == 0);
	CHECK(deprecation_is(0x0103, 0x0200, RR_NET_SERVER_HELLO_DEPRECATED, 0x0200) == 0);
	CHECK(deprecation_is(0x01FF, 0x0201, RR_NET_SERVER_HELLO_DEPRECATED, 0x0200) == 0);
	CHECK(deprecation_is(0x0009, 0x0100, RR_NET_SERVER_HELLO_DEPRECATED, 0x0100) == 0);
	CHECK(deprecation_is(0x0009, 0x0103, RR_NET_SERVER_HELLO_DEPRECATED, 0x0100) == 0);
	return 0;
}

static int test_client_frames(void)
{
	uint8_t b[RR_NET_CLIENT_REPLY_MAX];
	size_t len = 0;

	rr_net_client_hello_t ch = {1, 0xa5};
	rr_net_client_hello_t ch2;

	rr_net_client_hello_encode(&ch, b);
	CHECK(rr_net_client_hello_decode(b, RR_NET_CLIENT_HELLO_BYTES, &ch2) == RR_OK);
	CHECK(ch2.version == 1 && ch2.caps == 0xa5);
	CHECK(rr_net_client_hello_decode(b, RR_NET_CLIENT_HELLO_BYTES - 1, &ch2) == RR_ERR_CORRUPT);
	b[2] = 1;
	CHECK(rr_net_client_hello_decode(b, RR_NET_CLIENT_HELLO_BYTES, &ch2) == RR_ERR_CORRUPT);

	rr_net_server_hello_t sh = {
	    1, 2, 0x1122334455667788ull, 1u << 20, 9u << 20, 16u << 20, 1000, 30000, 256, 0, 0};
	rr_net_server_hello_t sh2;
	uint16_t version = 0;

	rr_net_server_hello_encode(&sh, b);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_OK);
	CHECK(sh2.session_id == sh.session_id && sh2.max_message_bytes == (1u << 20) && sh2.caps == 2);
	CHECK(sh2.max_frame_bytes == (9u << 20) && sh2.txn_max_bytes == (16u << 20));
	CHECK(sh2.txn_max_messages == 1000 && sh2.txn_timeout_ms == 30000 && sh2.max_in_flight == 256);
	CHECK(sh2.flags == 0 && sh2.last_version == 0);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES + 1, &sh2) == RR_ERR_CORRUPT);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES - 4, &sh2) == RR_ERR_CORRUPT);
	CHECK(rr_net_server_hello_version(b, 2, &version) == RR_OK && version == 1);
	CHECK(rr_net_server_hello_version(b, 1, &version) == RR_ERR_CORRUPT);

	sh.flags = RR_NET_SERVER_HELLO_DEPRECATED;
	sh.last_version = 0x0002;
	rr_net_server_hello_encode(&sh, b);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_OK);
	CHECK(sh2.flags == RR_NET_SERVER_HELLO_DEPRECATED && sh2.last_version == 0x0002);
	CHECK(rr_get_le16(b + 2) == RR_NET_SERVER_HELLO_DEPRECATED && rr_get_le16(b + 40) == 2);
	b[42] = 1;
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);
	b[42] = 0;
	b[43] = 1;
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);
	b[43] = 0;
	rr_put_le16(b + 2, RR_NET_SERVER_HELLO_DEPRECATED | 0x0002u);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 2, 0x8000u | RR_NET_SERVER_HELLO_DEPRECATED);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 2, 0);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 2, RR_NET_SERVER_HELLO_DEPRECATED);
	rr_put_le16(b + 40, 0);
	CHECK(rr_net_server_hello_decode(b, RR_NET_SERVER_HELLO_BYTES, &sh2) == RR_ERR_CORRUPT);

	rr_net_version_refused_t vr = {3, 5};
	rr_net_version_refused_t vr2;

	rr_net_version_refused_encode(&vr, b);
	CHECK(rr_net_version_refused_decode(b, RR_NET_VERSION_REFUSED_BYTES, &vr2) == RR_OK);
	CHECK(vr2.min == 3 && vr2.max == 5);
	CHECK(rr_net_version_refused_decode(b, 3, &vr2) == RR_ERR_CORRUPT);
	CHECK(rr_net_version_refused_decode(b, 5, &vr2) == RR_ERR_CORRUPT);
	vr.max = 3;
	rr_net_version_refused_encode(&vr, b);
	CHECK(rr_net_version_refused_decode(b, RR_NET_VERSION_REFUSED_BYTES, &vr2) == RR_OK);
	vr.max = 2;
	rr_net_version_refused_encode(&vr, b);
	CHECK(rr_net_version_refused_decode(b, RR_NET_VERSION_REFUSED_BYTES, &vr2) == RR_ERR_CORRUPT);
	vr = (rr_net_version_refused_t) {0, 5};
	rr_net_version_refused_encode(&vr, b);
	CHECK(rr_net_version_refused_decode(b, RR_NET_VERSION_REFUSED_BYTES, &vr2) == RR_ERR_CORRUPT);

	rr_net_error_t e = {77, RR_NET_ERR_BUSY};
	rr_net_error_t e2;

	rr_net_error_encode(&e, b);
	CHECK(rr_net_error_decode(b, RR_NET_ERROR_BYTES, &e2) == RR_OK);
	CHECK(e2.request_id == 77 && e2.code == RR_NET_ERR_BUSY);
	CHECK(rr_net_error_decode(b, RR_NET_ERROR_BYTES - 1, &e2) == RR_ERR_CORRUPT);

	rr_net_redirect_t r = {.request_id = 5,
	                       .term = 9,
	                       .port = 7443,
	                       .host = "leader.example",
	                       .group_id = 0x01020304u,
	                       .role = RR_NET_REDIRECT_LEADER};
	rr_net_redirect_t r2;

	CHECK(rr_net_redirect_encode(&r, b, &len) == RR_OK && len == RR_NET_REDIRECT_FIXED + 14u);
	CHECK(rr_get_le32(b + 12) == 0x01020304u && rr_get_le16(b + 16) == 7443 && b[19] == 14u);
	CHECK(rr_net_redirect_decode(b, len, &r2) == RR_OK);
	CHECK(r2.request_id == 5 && r2.term == 9 && r2.port == 7443 && r2.group_id == 0x01020304u);
	CHECK(r2.role == RR_NET_REDIRECT_LEADER && strcmp(r2.host, "leader.example") == 0);
	CHECK(rr_net_redirect_decode(b, len - 1, &r2) == RR_ERR_CORRUPT);
	CHECK(rr_net_redirect_decode(b, len + 1, &r2) == RR_ERR_CORRUPT);
	CHECK(rr_net_redirect_decode(b, RR_NET_REDIRECT_FIXED - 1, &r2) == RR_ERR_CORRUPT);

	/* The cluster group is 0; a member that serves the request is the other role. */
	r.group_id = 0;
	r.role = RR_NET_REDIRECT_MEMBER;
	CHECK(rr_net_redirect_encode(&r, b, &len) == RR_OK &&
	      rr_net_redirect_decode(b, len, &r2) == RR_OK);
	CHECK(r2.group_id == 0 && r2.role == RR_NET_REDIRECT_MEMBER);

	/* Only the two roles. */
	for (unsigned role = 0; role < 256; role++) {
		bool known = role == RR_NET_REDIRECT_LEADER || role == RR_NET_REDIRECT_MEMBER;

		b[18] = (uint8_t) role;
		CHECK((rr_net_redirect_decode(b, len, &r2) == RR_OK) == known);
		r.role = (uint8_t) role;
		CHECK((rr_net_redirect_encode(&r, b, &len) == RR_OK) == known);
	}

	r.role = RR_NET_REDIRECT_LEADER;
	CHECK(rr_net_redirect_encode(&r, b, &len) == RR_OK);
	b[19] = RR_NET_HOST_MAX + 1;
	CHECK(rr_net_redirect_decode(b, RR_NET_REDIRECT_FIXED + b[19], &r2) == RR_ERR_CORRUPT);
	memset(r.host, 'h', sizeof(r.host) - 1);
	r.host[sizeof(r.host) - 1] = '\0';
	memset(r.host, 'h', RR_NET_HOST_MAX);
	CHECK(rr_net_redirect_encode(&r, b, &len) == RR_OK &&
	      len == RR_NET_REDIRECT_FIXED + RR_NET_HOST_MAX);
	r.host[RR_NET_HOST_MAX] = 'h';
	CHECK(rr_net_redirect_encode(&r, b, &len) == RR_ERR_INVALID);

	rr_net_topic_create_t t = {3,        4,          1u << 30, 1u << 20, 86400000u, RR_NET_ENC_OFF,
	                           "orders", {0, {{0}}}, false,    false,    ""};
	rr_net_topic_create_t t2;

	CHECK(rr_net_topic_create_encode(&t, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_CREATE_FIXED + 6u);
	CHECK(rr_net_topic_create_decode(b, len, &t2) == RR_OK);
	CHECK(t2.request_id == 3 && t2.partition_count == 4 && t2.segment_bytes == (1u << 30));
	CHECK(t2.max_message_bytes == (1u << 20) && t2.encryption == RR_NET_ENC_OFF);
	CHECK(t2.retention_ms == 86400000u);
	CHECK(strcmp(t2.name, "orders") == 0);
	CHECK(rr_net_topic_create_decode(b, len - 1, &t2) == RR_ERR_CORRUPT);
	CHECK(rr_net_topic_create_decode(b, len + 1, &t2) == RR_ERR_CORRUPT);
	CHECK(rr_net_topic_create_decode(b, RR_NET_TOPIC_CREATE_FIXED - 1, &t2) == RR_ERR_CORRUPT);
	b[35] = 1;
	CHECK(rr_net_topic_create_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[35] = 0;
	b[34] = 1;
	CHECK(rr_net_topic_create_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[34] = 0;
	b[33] = 255;
	CHECK(rr_net_topic_create_decode(b, RR_NET_TOPIC_CREATE_FIXED + 128u, &t2) == RR_ERR_CORRUPT);
	memset(t.name, 'n', sizeof(t.name) - 1);
	t.name[sizeof(t.name) - 1] = '\0';
	t.name[RR_NET_TOPIC_NAME_BYTES] = 'n';
	CHECK(rr_net_topic_create_encode(&t, b, &len) == RR_ERR_INVALID);

	rr_net_topic_create_ok_t ok = {8, 2, 1000};
	rr_net_topic_create_ok_t ok2;

	rr_net_topic_create_ok_encode(&ok, b);
	CHECK(rr_net_topic_create_ok_decode(b, RR_NET_TOPIC_CREATE_OK_BYTES, &ok2) == RR_OK);
	CHECK(ok2.request_id == 8 && ok2.topic_id == 2 && ok2.index == 1000);
	CHECK(rr_net_topic_create_ok_decode(b, RR_NET_TOPIC_CREATE_OK_BYTES + 1, &ok2) ==
	      RR_ERR_CORRUPT);

	/* Client types decode with their own size cap. Types in the gap between the kinds do not. */
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t fh;

	rr_net_frame_header_encode(hdr, RR_NET_FRAME_TOPIC_CREATE, b, 0);
	CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_OK && fh.type == RR_NET_FRAME_TOPIC_CREATE);
	rr_put_le32(hdr + 8, RR_NET_CLIENT_BODY_MAX);
	CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_OK);
	rr_put_le32(hdr + 8, RR_NET_CLIENT_BODY_MAX + 1u);
	CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_ERR_CORRUPT);
	rr_put_le32(hdr + 8, 0);

	for (uint8_t type = RR_NET_FRAME_MEMBERS + 1; type < 16; type++) {
		hdr[1] = type;
		CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_ERR_CORRUPT);
	}

	/* The auxiliary frames take a body up to RR_NET_AUX_BODY_MAX and no more. */
	for (uint8_t type = RR_NET_FRAME_CURSOR_UPDATE; type <= (uint8_t) RR_NET_FRAME_MEMBERS;
	     type++) {
		hdr[1] = type;
		rr_put_le32(hdr + 8, RR_NET_AUX_BODY_MAX);
		CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_OK && fh.type == type);
		CHECK(rr_net_frame_is_aux(type));
		rr_put_le32(hdr + 8, RR_NET_AUX_BODY_MAX + 1u);
		CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_ERR_CORRUPT);
	}

	CHECK(!rr_net_frame_is_aux(RR_NET_FRAME_CONSENSUS) && !rr_net_frame_is_aux(RR_NET_FRAME_HELLO));
	CHECK(!rr_net_frame_is_aux(RR_NET_FRAME_FRAGMENT) &&
	      !rr_net_frame_is_aux(RR_NET_FRAME_MEMBERS + 1));
	rr_put_le32(hdr + 8, 0);

	for (unsigned type = RR_NET_FRAME_CLIENT_HELLO; type <= RR_NET_FRAME_VERSION_REFUSED; type++) {
		hdr[1] = (uint8_t) type;
		CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_OK && fh.type == type);
	}

	hdr[1] = RR_NET_FRAME_VERSION_REFUSED + 1;
	CHECK(rr_net_frame_header_decode(hdr, &fh) == RR_ERR_CORRUPT);

	static uint8_t big[RR_NET_ACL_CHANGE_MAX];
	static rr_net_acl_change_t ac;
	static rr_net_acl_change_t ac2;

	memset(&ac, 0, sizeof(ac));
	ac.request_id = 6;
	ac.change.expected_version = 77;
	ac.change.count = 3;
	ac.change.rows[0].op = RR_ACL_OP_ADD;
	ac.change.rows[0].rule.actions = RR_NET_ACL_PUBLISH | RR_NET_ACL_ADMIN;
	snprintf(ac.change.rows[0].rule.principal, sizeof(ac.change.rows[0].rule.principal),
	         "spiffe://org/a/*");
	snprintf(ac.change.rows[0].rule.topic, sizeof(ac.change.rows[0].rule.topic), "t.*");
	ac.change.rows[1].op = RR_ACL_OP_REMOVE_PRINCIPAL;
	snprintf(ac.change.rows[1].rule.principal, sizeof(ac.change.rows[1].rule.principal), "p2");
	ac.change.rows[2].op = RR_ACL_OP_REMOVE;
	ac.change.rows[2].rule.actions = RR_NET_ACL_CONSUME;
	snprintf(ac.change.rows[2].rule.principal, sizeof(ac.change.rows[2].rule.principal), "p3");
	snprintf(ac.change.rows[2].rule.topic, sizeof(ac.change.rows[2].rule.topic), "t3");

	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_OK);
	CHECK(len == RR_NET_ACL_CHANGE_FIXED + 3u * RR_NET_ACL_ROW_FIXED + strlen("spiffe://org/a/*") +
	                 strlen("t.*") + 2u + 2u + 2u);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_OK);
	CHECK(ac2.request_id == 6 && ac2.change.expected_version == 77 && ac2.change.count == 3);
	CHECK(ac2.change.rows[0].op == RR_ACL_OP_ADD && ac2.change.rows[0].rule.actions == 5);
	CHECK(strcmp(ac2.change.rows[0].rule.principal, "spiffe://org/a/*") == 0);
	CHECK(strcmp(ac2.change.rows[0].rule.topic, "t.*") == 0);
	CHECK(ac2.change.rows[1].op == RR_ACL_OP_REMOVE_PRINCIPAL &&
	      ac2.change.rows[1].rule.actions == 0);
	CHECK(strcmp(ac2.change.rows[1].rule.principal, "p2") == 0);
	CHECK(ac2.change.rows[1].rule.topic[0] == '\0');
	CHECK(ac2.change.rows[2].op == RR_ACL_OP_REMOVE &&
	      strcmp(ac2.change.rows[2].rule.topic, "t3") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_acl_change_decode(big, n, &ac2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_acl_change_decode(big, len + 1, &ac2) == RR_ERR_CORRUPT);
	big[14] = 1;
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);
	big[14] = 0;
	rr_put_le16(big + 12, 0);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);
	rr_put_le16(big + 12, RR_NET_ACL_BATCH_MAX + 1u);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);
	rr_put_le16(big + 12, 2);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);
	rr_put_le16(big + 12, 3);
	big[RR_NET_ACL_CHANGE_FIXED] = 0;
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);
	big[RR_NET_ACL_CHANGE_FIXED] = RR_NET_ACL_OP_ADD;
	rr_put_le16(big + RR_NET_ACL_CHANGE_FIXED + 2, RR_NET_ACL_PRINCIPAL_MAX + 1u);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_ERR_CORRUPT);

	for (uint32_t i = 0; i < RR_NET_ACL_BATCH_MAX; i++) {
		ac.change.rows[i] = ac.change.rows[0];
		memset(ac.change.rows[i].rule.principal, 'p', RR_NET_ACL_PRINCIPAL_MAX);
		ac.change.rows[i].rule.principal[RR_NET_ACL_PRINCIPAL_MAX] = '\0';
		memset(ac.change.rows[i].rule.topic, 't', RR_NET_ACL_TOPIC_MAX);
		ac.change.rows[i].rule.topic[RR_NET_ACL_TOPIC_MAX] = '\0';
	}

	ac.change.count = RR_NET_ACL_BATCH_MAX;
	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_OK && len == RR_NET_ACL_CHANGE_MAX);
	CHECK(rr_net_acl_change_decode(big, len, &ac2) == RR_OK && ac2.change.count == 64);
	ac.change.rows[63].rule.principal[RR_NET_ACL_PRINCIPAL_MAX] = 'p';
	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_ERR_INVALID);
	ac.change.rows[63].rule.principal[RR_NET_ACL_PRINCIPAL_MAX] = '\0';
	ac.change.rows[63].rule.topic[RR_NET_ACL_TOPIC_MAX] = 't';
	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_ERR_INVALID);
	ac.change.rows[63].rule.topic[RR_NET_ACL_TOPIC_MAX] = '\0';
	ac.change.count = 0;
	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_ERR_INVALID);
	ac.change.count = RR_NET_ACL_BATCH_MAX + 1u;
	CHECK(rr_net_acl_change_encode(&ac, big, &len) == RR_ERR_INVALID);

	rr_net_acl_ok_t ao = {4, 12, 99};
	rr_net_acl_ok_t ao2;

	rr_net_acl_ok_encode(&ao, b);
	CHECK(rr_net_acl_ok_decode(b, RR_NET_ACL_OK_BYTES, &ao2) == RR_OK);
	CHECK(ao2.request_id == 4 && ao2.version == 12 && ao2.index == 99);
	CHECK(rr_net_acl_ok_decode(b, RR_NET_ACL_OK_BYTES - 1, &ao2) == RR_ERR_CORRUPT);

	rr_net_acl_list_t al = {5, 3, ""};
	rr_net_acl_list_t al2;

	CHECK(rr_net_acl_list_encode(&al, b, &len) == RR_OK && len == RR_NET_ACL_LIST_FIXED);
	CHECK(rr_net_acl_list_decode(b, len, &al2) == RR_OK);
	CHECK(al2.request_id == 5 && al2.index == 3 && al2.principal[0] == '\0');
	CHECK(rr_net_acl_list_decode(b, len + 1, &al2) == RR_ERR_CORRUPT);
	CHECK(rr_net_acl_list_decode(b, len - 1, &al2) == RR_ERR_CORRUPT);

	snprintf(al.principal, sizeof(al.principal), "spiffe://org/a/*");
	CHECK(rr_net_acl_list_encode(&al, b, &len) == RR_OK);
	CHECK(len == RR_NET_ACL_LIST_FIXED + strlen("spiffe://org/a/*"));
	CHECK(rr_net_acl_list_decode(b, len, &al2) == RR_OK);
	CHECK(strcmp(al2.principal, "spiffe://org/a/*") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_acl_list_decode(b, n, &al2) == RR_ERR_CORRUPT);
	}

	b[10] = 1;
	CHECK(rr_net_acl_list_decode(b, len, &al2) == RR_ERR_CORRUPT);
	b[10] = 0;
	b[RR_NET_ACL_LIST_FIXED] = ' ';
	CHECK(rr_net_acl_list_decode(b, len, &al2) == RR_ERR_CORRUPT);
	snprintf(al.principal, sizeof(al.principal), "a b");
	CHECK(rr_net_acl_list_encode(&al, b, &len) == RR_ERR_INVALID);

	rr_net_acl_rule_t ar = {7, 8, 9, 2, RR_NET_ACL_CONSUME, "p", "t"};
	rr_net_acl_rule_t ar2;

	CHECK(rr_net_acl_rule_encode(&ar, b, &len) == RR_OK && len == RR_NET_ACL_RULE_FIXED + 2u);
	CHECK(rr_net_acl_rule_decode(b, len, &ar2) == RR_OK);
	CHECK(ar2.request_id == 7 && ar2.version == 8 && ar2.total == 9 && ar2.index == 2);
	CHECK(ar2.actions == 2 && strcmp(ar2.principal, "p") == 0 && strcmp(ar2.topic, "t") == 0);
	CHECK(rr_net_acl_rule_decode(b, len - 1, &ar2) == RR_ERR_CORRUPT);
	b[21] = 1;
	CHECK(rr_net_acl_rule_decode(b, len, &ar2) == RR_ERR_CORRUPT);
	b[21] = 0;

	ar.actions = 0;
	ar.principal[0] = '\0';
	ar.topic[0] = '\0';
	CHECK(rr_net_acl_rule_encode(&ar, b, &len) == RR_OK && len == RR_NET_ACL_RULE_FIXED);
	CHECK(rr_net_acl_rule_decode(b, len, &ar2) == RR_OK && ar2.actions == 0);

	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_ERROR_BYTES];

	rr_net_error_encode(&e, b);
	CHECK(rr_net_client_frame_build(frame, RR_NET_FRAME_ERROR, b, RR_NET_ERROR_BYTES) ==
	      sizeof(frame));
	CHECK(rr_net_frame_header_decode(frame, &fh) == RR_OK && fh.type == RR_NET_FRAME_ERROR);
	CHECK(rr_net_frame_check(frame, frame + RR_NET_FRAME_HEADER_BYTES, RR_NET_ERROR_BYTES) ==
	      RR_OK);
	return 0;
}

static int test_consume_frames(void)
{
	uint8_t b[512];
	size_t len = 0;

	rr_net_subscribe_t s = {
	    21, RR_NET_SUB_BATCH, RR_NET_START_EARLIEST, 100, 1u << 20, "billing", "orders", 0};
	rr_net_subscribe_t s2;

	CHECK(rr_net_subscribe_encode(&s, b, &len) == RR_OK);
	CHECK(len == RR_NET_SUBSCRIBE_FIXED + 7u + 6u);
	CHECK(rr_net_subscribe_decode(b, len, &s2) == RR_OK);
	CHECK(s2.request_id == 21 && s2.form == RR_NET_SUB_BATCH && s2.start == RR_NET_START_EARLIEST);
	CHECK(s2.batch_max_messages == 100 && s2.batch_max_bytes == (1u << 20));
	CHECK(strcmp(s2.name, "billing") == 0 && strcmp(s2.topic, "orders") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_subscribe_decode(b, n, &s2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_subscribe_decode(b, len + 1, &s2) == RR_ERR_CORRUPT);

	/* The flags and the extension are reserved for a join: a decoder refuses any value. */
	b[16] = 1;
	CHECK(rr_net_subscribe_decode(b, len, &s2) == RR_ERR_CORRUPT);
	b[16] = 0;
	b[18] = 1;
	CHECK(rr_net_subscribe_decode(b, len + 1, &s2) == RR_ERR_CORRUPT);
	b[18] = 0;
	s.flags = 1;
	CHECK(rr_net_subscribe_encode(&s, b, &len) == RR_ERR_INVALID);
	s.flags = 0;
	CHECK(rr_net_subscribe_encode(&s, b, &len) == RR_OK);
	b[4] = 2;
	CHECK(rr_net_subscribe_decode(b, len, &s2) == RR_ERR_CORRUPT);
	b[4] = 0;
	b[5] = 3;
	CHECK(rr_net_subscribe_decode(b, len, &s2) == RR_ERR_CORRUPT);
	b[5] = 0;
	b[6] = 0;
	CHECK(rr_net_subscribe_decode(b, len, &s2) == RR_ERR_CORRUPT);
	s.name[0] = '\0';
	CHECK(rr_net_subscribe_encode(&s, b, &len) == RR_ERR_INVALID);

	rr_net_subscribe_ok_t so = {22, 5, 9, 1234567890123ull, 50, 1u << 19, 0};
	rr_net_subscribe_ok_t so2;

	rr_net_subscribe_ok_encode(&so, b);
	CHECK(rr_net_subscribe_ok_decode(b, RR_NET_SUBSCRIBE_OK_BYTES, &so2) == RR_OK);
	CHECK(so2.request_id == 22 && so2.subscription_id == 5 && so2.generation == 9);
	CHECK(so2.cursor == so.cursor);
	CHECK(so2.batch_max_messages == 50 && so2.batch_max_bytes == (1u << 19));
	CHECK(rr_net_subscribe_ok_decode(b, RR_NET_SUBSCRIBE_OK_BYTES + 1, &so2) == RR_ERR_CORRUPT);
	b[28] = 1;
	CHECK(rr_net_subscribe_ok_decode(b, RR_NET_SUBSCRIBE_OK_BYTES, &so2) == RR_ERR_CORRUPT);
	b[28] = 0;
	b[30] = 1;
	CHECK(rr_net_subscribe_ok_decode(b, RR_NET_SUBSCRIBE_OK_BYTES, &so2) == RR_ERR_CORRUPT);
	b[30] = 0;

	rr_net_ack_t a = {23, 5, 9, 99};
	rr_net_ack_t a2;

	rr_net_ack_encode(&a, b);
	CHECK(rr_net_ack_decode(b, RR_NET_ACK_BYTES, &a2) == RR_OK);
	CHECK(a2.request_id == 23 && a2.subscription_id == 5 && a2.generation == 9);
	CHECK(a2.sequence == 99);
	CHECK(rr_net_ack_decode(b, RR_NET_ACK_BYTES - 1, &a2) == RR_ERR_CORRUPT);

	rr_net_seek_t k = {24, 5, RR_NET_SEEK_SEQUENCE, 77};
	rr_net_seek_t k2;

	rr_net_seek_encode(&k, b);
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_OK);
	CHECK(k2.request_id == 24 && k2.subscription_id == 5 && k2.kind == 0 && k2.value == 77);
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES + 1, &k2) == RR_ERR_CORRUPT);
	b[8] = RR_NET_SEEK_TIME;
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_OK && k2.kind == RR_NET_SEEK_TIME);
	b[8] = RR_NET_SEEK_EARLIEST;
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_ERR_CORRUPT);
	k.kind = RR_NET_SEEK_LATEST;
	k.value = 0;
	rr_net_seek_encode(&k, b);
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_OK);
	b[8] = 4;
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_ERR_CORRUPT);
	b[8] = 0;
	b[9] = 1;
	CHECK(rr_net_seek_decode(b, RR_NET_SEEK_BYTES, &k2) == RR_ERR_CORRUPT);

	rr_net_seek_ok_t ko = {25, 9, 4000};
	rr_net_seek_ok_t ko2;

	rr_net_seek_ok_encode(&ko, b);
	CHECK(rr_net_seek_ok_decode(b, RR_NET_SEEK_OK_BYTES, &ko2) == RR_OK);
	CHECK(ko2.request_id == 25 && ko2.generation == 9 && ko2.cursor == 4000);
	CHECK(rr_net_seek_ok_decode(b, RR_NET_SEEK_OK_BYTES - 1, &ko2) == RR_ERR_CORRUPT);

	/* MESSAGE: the fixed part, then the record. */
	rr_net_message_t m;
	rr_net_message_t m2;
	rr_record_t rec;
	size_t rl = 0;

	memset(&m, 0, sizeof(m));
	m.subscription_id = 5;
	m.generation = 9;
	m.flags = RR_NET_DELIVER_REDELIVERED | RR_NET_DELIVER_TXN_LAST;
	m.delivery_count = 3;
	m.sequence = 42;
	m.commit_time_us = 1700000000ull;

	make_record(&rec, 7, "payload");
	rr_net_message_head_encode(&m, b);
	CHECK(rr_record_encode(&rec, b + RR_NET_MESSAGE_FIXED, sizeof(b) - RR_NET_MESSAGE_FIXED, &rl) ==
	      RR_OK);
	len = RR_NET_MESSAGE_FIXED + rl;
	CHECK(rr_net_message_decode(b, len, &m2) == RR_OK);
	CHECK(m2.subscription_id == 5 && m2.generation == 9 && m2.flags == m.flags);
	CHECK(m2.delivery_count == 3);
	CHECK(m2.sequence == 42 && m2.commit_time_us == 1700000000ull);
	CHECK(m2.rec.value_len == 7 && memcmp(m2.rec.value, "payload", 7) == 0 && m2.record_len == rl);
	CHECK(m2.rec.payload_tag == 0x107u);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_message_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_message_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);
	b[9] = 1;
	CHECK(rr_net_message_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[9] = 0;
	rr_put_le32(b + RR_NET_MESSAGE_FIXED, 1);
	CHECK(rr_net_message_decode(b, len, &m2) == RR_ERR_CORRUPT);

	/* BATCH: the fixed part, then each entry with its record. */
	uint8_t big[1024];
	rr_net_batch_t bh = {5, 9, RR_NET_DELIVER_REDELIVERED, 2, 10, 2};
	rr_net_batch_t bh2;
	rr_net_batch_iter_t it;
	rr_net_batch_entry_t e1;
	rr_net_batch_entry_t e2;
	rr_net_batch_entry_t g;

	memset(&e1, 0, sizeof(e1));
	memset(&e2, 0, sizeof(e2));
	e1.sequence = 10;
	e1.commit_time_us = 1000;
	e1.flags = RR_NET_DELIVER_TXN_FIRST;
	e2.sequence = 11;
	e2.commit_time_us = 1000;
	e2.flags = RR_NET_DELIVER_TXN_LAST;

	rr_net_batch_head_encode(&bh, big);
	len = RR_NET_BATCH_FIXED;
	rr_net_batch_entry_head_encode(&e1, big + len);
	len += RR_NET_BATCH_ENTRY_FIXED;
	make_record(&rec, 1, "one");
	CHECK(rr_record_encode(&rec, big + len, sizeof(big) - len, &rl) == RR_OK);
	len += rl;
	rr_net_batch_entry_head_encode(&e2, big + len);
	len += RR_NET_BATCH_ENTRY_FIXED;
	make_record(&rec, 2, "two!");
	CHECK(rr_record_encode(&rec, big + len, sizeof(big) - len, &rl) == RR_OK);
	len += rl;

	CHECK(rr_net_batch_decode(big, len, &bh2, &it) == RR_OK);
	CHECK(bh2.subscription_id == 5 && bh2.generation == 9);
	CHECK(bh2.flags == RR_NET_DELIVER_REDELIVERED);
	CHECK(bh2.delivery_count == 2 && bh2.first_sequence == 10 && bh2.count == 2);
	CHECK(rr_net_batch_next(&it, &g) == RR_OK && g.sequence == 10 && g.rec.value_len == 3);
	CHECK(g.rec.payload_tag == 0x101u);
	CHECK(g.flags == RR_NET_DELIVER_TXN_FIRST && rr_net_batch_finish(&it) == RR_ERR_CORRUPT);
	CHECK(rr_net_batch_next(&it, &g) == RR_OK && g.sequence == 11 && g.rec.value_len == 4);
	CHECK(g.rec.payload_tag == 0x102u);
	CHECK(g.flags == RR_NET_DELIVER_TXN_LAST && rr_net_batch_finish(&it) == RR_OK);
	CHECK(rr_net_batch_next(&it, &g) == RR_ERR_CORRUPT);

	/* Every shorter body fails on the head or on an entry. */
	for (size_t cut = 0; cut < len; cut++) {
		rr_status_t st = rr_net_batch_decode(big, cut, &bh2, &it);

		for (uint32_t i = 0; st == RR_OK && i < bh2.count; i++) {
			st = rr_net_batch_next(&it, &g);
		}

		CHECK(st != RR_OK || rr_net_batch_finish(&it) != RR_OK);
	}

	CHECK(rr_net_batch_decode(big, len + 1, &bh2, &it) == RR_OK);
	CHECK(rr_net_batch_next(&it, &g) == RR_OK && rr_net_batch_next(&it, &g) == RR_OK);
	CHECK(rr_net_batch_finish(&it) == RR_ERR_CORRUPT);

	rr_put_le32(big + 20, 0);
	CHECK(rr_net_batch_decode(big, len, &bh2, &it) == RR_ERR_CORRUPT);
	rr_put_le32(big + 20, RR_NET_BATCH_COUNT_MAX + 1u);
	CHECK(rr_net_batch_decode(big, len, &bh2, &it) == RR_ERR_CORRUPT);
	rr_put_le32(big + 20, 2);
	big[9] = 1;
	CHECK(rr_net_batch_decode(big, len, &bh2, &it) == RR_ERR_CORRUPT);
	big[9] = 0;
	big[RR_NET_BATCH_FIXED + 17] = 1;
	CHECK(rr_net_batch_decode(big, len, &bh2, &it) == RR_OK);
	CHECK(rr_net_batch_next(&it, &g) == RR_ERR_CORRUPT);
	return 0;
}

static int test_topic_list_frames(void)
{
	uint8_t b[RR_NET_TOPIC_INFO_MAX_BYTES];
	size_t len = 0;
	rr_net_topic_list_t l = {7, 3, ""};
	rr_net_topic_list_t l2;
	rr_net_topic_info_t t;
	rr_net_topic_info_t t2;

	CHECK(rr_net_topic_list_encode(&l, b, &len) == RR_OK && len == RR_NET_TOPIC_LIST_FIXED);
	CHECK(rr_net_topic_list_decode(b, len, &l2) == RR_OK);
	CHECK(l2.request_id == 7 && l2.index == 3 && l2.pattern[0] == '\0');
	CHECK(rr_net_topic_list_decode(b, len + 1, &l2) == RR_ERR_CORRUPT);
	CHECK(rr_net_topic_list_decode(b, len - 1, &l2) == RR_ERR_CORRUPT);

	snprintf(l.pattern, sizeof(l.pattern), "%s", "orders.*");
	CHECK(rr_net_topic_list_encode(&l, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_LIST_FIXED + strlen("orders.*"));
	CHECK(rr_net_topic_list_decode(b, len, &l2) == RR_OK && strcmp(l2.pattern, "orders.*") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_list_decode(b, n, &l2) == RR_ERR_CORRUPT);
	}

	b[10] = 1;
	CHECK(rr_net_topic_list_decode(b, len, &l2) == RR_ERR_CORRUPT);
	b[10] = 0;
	b[RR_NET_TOPIC_LIST_FIXED + 1] = '*';
	CHECK(rr_net_topic_list_decode(b, len, &l2) == RR_ERR_CORRUPT);

	snprintf(l.pattern, sizeof(l.pattern), "%s", "a*b");
	CHECK(rr_net_topic_list_encode(&l, b, &len) == RR_ERR_INVALID);

	memset(&t, 0, sizeof(t));
	t.request_id = 9;
	t.total = 5;
	t.index = 4;
	t.topic_id = 12;
	t.partition_count = 8;
	t.max_message_bytes = 1u << 20;
	t.segment_bytes = 1ull << 30;
	t.retention_ms = 86400000ull;
	t.messages = 123456789012ull;
	t.encrypted = 1;
	t.settings_version = 6;
	t.ext_version = 3;
	snprintf(t.name, sizeof(t.name), "%s", "orders.eu");
	snprintf(t.group, sizeof(t.group), "%s", "billing");
	t.exts.count = 2;
	snprintf(t.exts.name[0], sizeof(t.exts.name[0]), "%s", "test_leader");
	snprintf(t.exts.name[1], sizeof(t.exts.name[1]), "%s", "audit");
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_OK);
	CHECK(len ==
	      RR_NET_TOPIC_INFO_FIXED + strlen("orders.eu") + strlen("billing") + 1 + 11 + 1 + 5);
	CHECK(b[60] == 7 && b[61] == 0 && memcmp(b + RR_NET_TOPIC_INFO_FIXED + 9, "billing", 7) == 0);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_OK);
	CHECK(t2.request_id == 9 && t2.total == 5 && t2.index == 4 && t2.topic_id == 12);
	CHECK(t2.partition_count == 8 && t2.max_message_bytes == (1u << 20));
	CHECK(t2.segment_bytes == (1ull << 30) && t2.retention_ms == 86400000ull);
	CHECK(t2.messages == 123456789012ull && t2.encrypted == 1 && strcmp(t2.name, "orders.eu") == 0);
	CHECK(t2.settings_version == 6 && t2.ext_version == 3 && strcmp(t2.group, "billing") == 0);
	CHECK(t2.exts.count == 2 && strcmp(t2.exts.name[0], "test_leader") == 0);
	CHECK(strcmp(t2.exts.name[1], "audit") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_info_decode(b, n, &t2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_info_decode(b, len + 1, &t2) == RR_ERR_CORRUPT);
	b[49] = 1;
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[49] = 3;
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[49] = 9;
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[49] = 2;
	b[48] = 2;
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	b[48] = 1;
	rr_put_le16(b + 50, RR_NET_TOPIC_NAME_BYTES + 1u);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 50, 9);
	rr_put_le16(b + 60, RR_NET_TOPIC_NAME_BYTES + 1u);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 60, 8);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 60, 7);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_OK);

	/* A group name one byte too long, with the bytes present. */
	memset(b, 0, RR_NET_TOPIC_INFO_FIXED);
	rr_put_le16(b + 60, RR_NET_TOPIC_NAME_BYTES + 1u);
	memset(b + RR_NET_TOPIC_INFO_FIXED, 'g', RR_NET_TOPIC_NAME_BYTES + 1u);
	CHECK(rr_net_topic_info_decode(b, RR_NET_TOPIC_INFO_FIXED + RR_NET_TOPIC_NAME_BYTES + 1u,
	                               &t2) == RR_ERR_CORRUPT);
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_OK);

	/* A past-the-end reply has no name. */
	memset(&t, 0, sizeof(t));
	t.request_id = 10;
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_OK && len == RR_NET_TOPIC_INFO_FIXED);
	CHECK(rr_net_topic_info_decode(b, len, &t2) == RR_OK && t2.topic_id == 0 && t2.name[0] == '\0');
	CHECK(t2.group[0] == '\0');

	memset(t.group, 'g', sizeof(t.group));
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_ERR_INVALID);
	t.group[0] = '\0';

	memset(t.name, 'x', sizeof(t.name));
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_ERR_INVALID);
	t.name[0] = '\0';
	t.exts.count = 1;
	snprintf(t.exts.name[0], sizeof(t.exts.name[0]), "%s", "Bad Name");
	CHECK(rr_net_topic_info_encode(&t, b, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_topic_drop_frames(void)
{
	uint8_t b[RR_NET_TOPIC_DROP_OK_FIXED + RR_NET_TOPIC_NAME_BYTES + 8];
	size_t len = 0;
	rr_net_topic_drop_t d = {.request_id = 7, .flags = RR_NET_DROP_DRY_RUN, .name = "orders.eu"};
	rr_net_topic_drop_t d2;
	rr_net_topic_drop_ok_t ok = {.request_id = 8,
	                             .flags = RR_NET_DROP_DRY_RUN,
	                             .index = 99,
	                             .topic_id = 3,
	                             .partitions = 4,
	                             .messages = 123456789012ull,
	                             .bytes = 1ull << 40,
	                             .acl_rules = 5,
	                             .consumers = 6,
	                             .cursors = 7,
	                             .staged_txns = 8,
	                             .prepared_txns = 9,
	                             .group_bytes = 1ull << 41,
	                             .group = "billing"};
	rr_net_topic_drop_ok_t ok2;

	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_DROP_FIXED + strlen("orders.eu"));
	CHECK(rr_net_topic_drop_decode(b, len, &d2) == RR_OK);
	CHECK(d2.request_id == 7 && d2.flags == RR_NET_DROP_DRY_RUN &&
	      strcmp(d2.name, "orders.eu") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_drop_decode(b, n, &d2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_drop_decode(b, len + 1, &d2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 4, 2);
	CHECK(rr_net_topic_drop_decode(b, len, &d2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 4, 1);
	b[RR_NET_TOPIC_DROP_FIXED] = '/';
	CHECK(rr_net_topic_drop_decode(b, len, &d2) == RR_ERR_CORRUPT);
	b[RR_NET_TOPIC_DROP_FIXED] = 'o';
	rr_put_le16(b + 6, 0);
	CHECK(rr_net_topic_drop_decode(b, RR_NET_TOPIC_DROP_FIXED, &d2) == RR_ERR_CORRUPT);

	d.flags = 2;
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_ERR_INVALID);
	d.flags = 8;
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_ERR_INVALID);
	d.flags = RR_NET_DROP_ABORT_TXNS;
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_OK);
	CHECK(rr_net_topic_drop_decode(b, len, &d2) == RR_OK && d2.flags == RR_NET_DROP_ABORT_TXNS);
	rr_put_le16(b + 4, 8);
	CHECK(rr_net_topic_drop_decode(b, len, &d2) == RR_ERR_CORRUPT);
	d.flags = 0;
	snprintf(d.name, sizeof(d.name), "%s", "__cursors");
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_ERR_INVALID);
	d.name[0] = '\0';
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_ERR_INVALID);
	memset(d.name, 'x', sizeof(d.name));
	CHECK(rr_net_topic_drop_encode(&d, b, &len) == RR_ERR_INVALID);

	rr_net_topic_drop_ok_encode(&ok, b, &len);
	CHECK(len == RR_NET_TOPIC_DROP_OK_FIXED + strlen("billing"));
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_OK);
	CHECK(ok2.request_id == 8 && ok2.flags == RR_NET_DROP_DRY_RUN && ok2.index == 99);
	CHECK(ok2.topic_id == 3 && ok2.partitions == 4 && ok2.messages == 123456789012ull);
	CHECK(ok2.bytes == (1ull << 40) && ok2.acl_rules == 5 && ok2.consumers == 6);
	CHECK(ok2.cursors == 7 && ok2.staged_txns == 8 && ok2.prepared_txns == 9);
	CHECK(ok2.group_bytes == (1ull << 41) && strcmp(ok2.group, "billing") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_drop_ok_decode(b, n, &ok2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_drop_ok_decode(b, len + 1, &ok2) == RR_ERR_CORRUPT);
	b[6] = 1;
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_ERR_CORRUPT);
	b[6] = 0;
	b[4] = RR_NET_DROP_NOT_HOSTED;
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_OK &&
	      ok2.flags == RR_NET_DROP_NOT_HOSTED);
	b[4] = (uint8_t) (RR_NET_DROP_NOT_HOSTED << 1);
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_ERR_CORRUPT);
	b[4] = 0;
	b[RR_NET_TOPIC_DROP_OK_FIXED + 2] = '/';
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_ERR_CORRUPT);
	b[RR_NET_TOPIC_DROP_OK_FIXED + 2] = 0;
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_ERR_CORRUPT);

	/* A group that stays has no name and no bytes. */
	ok.group[0] = '\0';
	rr_net_topic_drop_ok_encode(&ok, b, &len);
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_ERR_CORRUPT);
	ok.group_bytes = 0;
	rr_net_topic_drop_ok_encode(&ok, b, &len);
	CHECK(rr_net_topic_drop_ok_decode(b, len, &ok2) == RR_OK && ok2.group[0] == '\0');
	return 0;
}

static int test_topic_alter_frames(void)
{
	uint8_t b[RR_NET_TOPIC_ALTER_OK_BYTES + 8];
	size_t len = 0;
	rr_net_topic_alter_t a = {.request_id = 7,
	                          .flags = RR_NET_ALTER_DRY_RUN | RR_NET_ALTER_CONFIRM_REDUCTION,
	                          .mask = RR_NET_ALTER_RETENTION | RR_NET_ALTER_SEGMENT,
	                          .expected_version = 3,
	                          .segment_bytes = 1ull << 30,
	                          .retention_ms = 86400000ull,
	                          .name = "orders.eu"};
	rr_net_topic_alter_t a2;
	rr_net_topic_alter_ok_t ok = {.request_id = 8,
	                              .flags = RR_NET_ALTER_DRY_RUN,
	                              .index = 99,
	                              .topic_id = 3,
	                              .settings_version = 4,
	                              .changed = RR_NET_ALTER_RETENTION | RR_NET_ALTER_MAX_MESSAGE,
	                              .reductions = RR_NET_ALTER_RETENTION,
	                              .old_retention_ms = 0,
	                              .new_retention_ms = 86400000ull,
	                              .old_max_message_bytes = 4096,
	                              .new_max_message_bytes = 8192,
	                              .old_segment_bytes = 1ull << 20,
	                              .new_segment_bytes = 1ull << 21,
	                              .detach_files = 5,
	                              .detach_bytes = 1ull << 40,
	                              .detach_messages = 123456789012ull};
	rr_net_topic_alter_ok_t ok2;

	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_ALTER_FIXED + strlen("orders.eu"));
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_OK);
	CHECK(a2.request_id == 7 && a2.flags == a.flags && a2.mask == a.mask);
	CHECK(a2.expected_version == 3 && a2.max_message_bytes == 0);
	CHECK(a2.segment_bytes == (1ull << 30) && a2.retention_ms == 86400000ull);
	CHECK(strcmp(a2.name, "orders.eu") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_alter_decode(b, n, &a2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_alter_decode(b, len + 1, &a2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 4, 4);
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_ERR_CORRUPT);
	rr_put_le16(b + 4, 1);
	rr_put_le32(b + 8, 0);
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_ERR_CORRUPT);
	rr_put_le32(b + 8, 8);
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_ERR_CORRUPT);
	rr_put_le32(b + 8, RR_NET_ALTER_RETENTION | RR_NET_ALTER_SEGMENT);
	rr_put_le32(b + 16, 5);
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_ERR_CORRUPT);
	rr_put_le32(b + 16, 0);
	b[RR_NET_TOPIC_ALTER_FIXED] = '/';
	CHECK(rr_net_topic_alter_decode(b, len, &a2) == RR_ERR_CORRUPT);

	a.flags = 4;
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);
	a.flags = 0;
	a.mask = 0;
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);
	a.mask = 8;
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);
	a.mask = RR_NET_ALTER_SEGMENT;
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);
	a.mask = RR_NET_ALTER_RETENTION | RR_NET_ALTER_SEGMENT;
	snprintf(a.name, sizeof(a.name), "%s", "__cursors");
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);
	memset(a.name, 'x', sizeof(a.name));
	CHECK(rr_net_topic_alter_encode(&a, b, &len) == RR_ERR_INVALID);

	rr_net_topic_alter_ok_encode(&ok, b);
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_OK);
	CHECK(ok2.request_id == 8 && ok2.flags == RR_NET_ALTER_DRY_RUN && ok2.index == 99);
	CHECK(ok2.topic_id == 3 && ok2.settings_version == 4 && ok2.changed == ok.changed);
	CHECK(ok2.reductions == RR_NET_ALTER_RETENTION && ok2.old_retention_ms == 0);
	CHECK(ok2.new_retention_ms == 86400000ull && ok2.old_max_message_bytes == 4096);
	CHECK(ok2.new_max_message_bytes == 8192 && ok2.old_segment_bytes == (1ull << 20));
	CHECK(ok2.new_segment_bytes == (1ull << 21) && ok2.detach_files == 5);
	CHECK(ok2.detach_bytes == (1ull << 40) && ok2.detach_messages == 123456789012ull);

	for (size_t n = 0; n < RR_NET_TOPIC_ALTER_OK_BYTES; n++) {
		CHECK(rr_net_topic_alter_ok_decode(b, n, &ok2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES + 1, &ok2) == RR_ERR_CORRUPT);
	b[6] = 1;
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[6] = 0;
	b[76] = 1;
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[76] = 0;
	b[4] = RR_NET_ALTER_CONFIRM_REDUCTION;
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[4] = (uint8_t) (RR_NET_ALTER_NOT_HOSTED << 1);
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[4] = RR_NET_ALTER_DRY_RUN | RR_NET_ALTER_NOT_HOSTED;
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_OK);
	CHECK(ok2.flags == (RR_NET_ALTER_DRY_RUN | RR_NET_ALTER_NOT_HOSTED));
	b[4] = 1;
	b[24] = 8;
	CHECK(rr_net_topic_alter_ok_decode(b, RR_NET_TOPIC_ALTER_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	return 0;
}

static void set_names(rr_net_ext_names_t *n, const char *const *names, size_t count)
{
	memset(n, 0, sizeof(*n));
	n->count = (uint8_t) count;

	for (size_t i = 0; i < count; i++) {
		strcpy(n->name[i], names[i]);
	}
}

static int test_ext_frames(void)
{
	uint8_t b[RR_NET_TOPIC_EXT_MAX_BYTES + 8];
	size_t len = 0;
	const char *two[] = {"rr_protobuf", "audit_x"};
	const char *one[] = {"old_ext"};
	rr_net_topic_create_t c = {.request_id = 3, .partition_count = 2, .name = "orders"};
	rr_net_topic_create_t c2;
	rr_net_topic_ext_t e = {
	    .request_id = 9, .flags = RR_NET_EXT_DRY_RUN, .expected_version = 4, .name = "orders"};
	rr_net_topic_ext_t e2;
	rr_net_topic_ext_ok_t ok = {9, RR_NET_EXT_DRY_RUN, 77, 5, 6, 2, 1, 3};
	rr_net_topic_ext_ok_t ok2;

	set_names(&c.exts, two, 2);
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_CREATE_FIXED + 6u + 12u + 8u && b[34] == 2 && b[35] == 0);
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_OK);
	CHECK(c2.exts.count == 2 && strcmp(c2.exts.name[0], "rr_protobuf") == 0 &&
	      strcmp(c2.exts.name[1], "audit_x") == 0 && strcmp(c2.name, "orders") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_create_decode(b, n, &c2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_create_decode(b, len + 1, &c2) == RR_ERR_CORRUPT);
	CHECK(!c2.force);
	c.force = true;
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_OK && b[35] == RR_NET_EXT_FORCE);
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_OK && c2.force);
	b[35] = RR_NET_EXT_DRY_RUN;
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_ERR_CORRUPT);
	b[35] = 4;
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_ERR_CORRUPT);
	c.force = false;
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_OK);
	b[34] = 9;
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_ERR_CORRUPT);
	b[34] = 1;
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_ERR_CORRUPT);
	strcpy(c.group, "billing");
	c.new_group = true;
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_OK && b[35] == RR_NET_TOPIC_NEW_GROUP);
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_OK && c2.new_group && !c2.force);
	CHECK(strcmp(c2.group, "billing") == 0 && strcmp(c2.name, "orders") == 0 && c2.exts.count == 2);
	CHECK(rr_net_topic_create_decode(b, len - 1, &c2) == RR_ERR_CORRUPT);
	b[39] = 1;
	CHECK(rr_net_topic_create_decode(b, len, &c2) == RR_ERR_CORRUPT);
	c.group[0] = '\0';
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_ERR_INVALID);
	c.new_group = false;
	strcpy(c.exts.name[1], "rr_protobuf");
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_ERR_INVALID);
	strcpy(c.exts.name[1], "Bad Name");
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_ERR_INVALID);
	c.exts.count = 9;
	CHECK(rr_net_topic_create_encode(&c, b, &len) == RR_ERR_INVALID);

	set_names(&e.enable, two, 2);
	set_names(&e.disable, one, 1);
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_OK);
	CHECK(len == RR_NET_TOPIC_EXT_FIXED + 6u + 20u + 8u);
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_OK);
	CHECK(e2.request_id == 9 && e2.flags == RR_NET_EXT_DRY_RUN && e2.expected_version == 4);
	CHECK(strcmp(e2.name, "orders") == 0 && e2.enable.count == 2 && e2.disable.count == 1);
	CHECK(strcmp(e2.enable.name[1], "audit_x") == 0 && strcmp(e2.disable.name[0], "old_ext") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_topic_ext_decode(b, n, &e2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_ext_decode(b, len + 1, &e2) == RR_ERR_CORRUPT);
	b[15] = 1;
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_ERR_CORRUPT);
	b[15] = 0;
	b[4] = 4;
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_ERR_CORRUPT);
	b[4] = RR_NET_EXT_DRY_RUN | RR_NET_EXT_FORCE;
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_OK && e2.flags == 3u);
	b[4] = 1;
	b[12] = 0;
	b[13] = 0;
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_ERR_CORRUPT);

	e.enable.count = 0;
	e.disable.count = 0;
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_ERR_INVALID);
	set_names(&e.enable, one, 1);
	set_names(&e.disable, one, 1);
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_ERR_INVALID);
	set_names(&e.disable, two, 1);
	e.flags = 4;
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_ERR_INVALID);
	e.flags = 0;
	strcpy(e.name, "Bad Topic");
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_ERR_INVALID);
	strcpy(e.name, "orders");
	strcpy(e.disable.name[0], "old_exu");
	CHECK(rr_net_topic_ext_encode(&e, b, &len) == RR_OK);
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_OK);
	b[len - 1] = 't';
	CHECK(rr_net_topic_ext_decode(b, len, &e2) == RR_ERR_CORRUPT);

	rr_net_topic_ext_ok_encode(&ok, b);
	CHECK(rr_net_topic_ext_ok_decode(b, RR_NET_TOPIC_EXT_OK_BYTES, &ok2) == RR_OK);
	CHECK(ok2.request_id == 9 && ok2.flags == RR_NET_EXT_DRY_RUN && ok2.index == 77 &&
	      ok2.topic_id == 5 && ok2.ext_version == 6 && ok2.added == 2 && ok2.removed == 1 &&
	      ok2.enabled == 3);

	for (size_t n = 0; n < RR_NET_TOPIC_EXT_OK_BYTES; n++) {
		CHECK(rr_net_topic_ext_ok_decode(b, n, &ok2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_topic_ext_ok_decode(b, RR_NET_TOPIC_EXT_OK_BYTES + 1, &ok2) == RR_ERR_CORRUPT);
	b[6] = 1;
	CHECK(rr_net_topic_ext_ok_decode(b, RR_NET_TOPIC_EXT_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[6] = 0;
	b[36] = 1;
	CHECK(rr_net_topic_ext_ok_decode(b, RR_NET_TOPIC_EXT_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	b[36] = 0;
	b[4] = 2;
	CHECK(rr_net_topic_ext_ok_decode(b, RR_NET_TOPIC_EXT_OK_BYTES, &ok2) == RR_ERR_CORRUPT);
	return 0;
}

static int test_ext_command(void)
{
	uint8_t b[RR_NET_EXT_COMMAND_FIXED + 63 + 31 + 128 + 64];
	size_t len = 0;
	rr_net_ext_command_t c = {.request_id = 7, .ext = "rr_protobuf", .op = "register_schema"};
	rr_net_ext_command_t c2;
	rr_net_ext_command_ok_t ok = {.request_id = 7, .code = 0};
	rr_net_ext_command_ok_t ok2;
	uint8_t reply[RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_TEXT_BYTES + 8];
	const uint8_t data[] = {1, 2, 3, 4, 5};

	/* A global op: empty topic, with a body. */
	c.body = data;
	c.body_len = sizeof(data);
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_OK);
	CHECK(len == RR_NET_EXT_COMMAND_FIXED + 11u + 15u + 5u && b[4] == 11 && b[5] == 15);
	CHECK(rr_net_ext_command_decode(b, len, &c2) == RR_OK);
	CHECK(c2.request_id == 7 && strcmp(c2.ext, "rr_protobuf") == 0);
	CHECK(strcmp(c2.op, "register_schema") == 0 && c2.topic[0] == '\0');
	CHECK(c2.body_len == 5 && memcmp(c2.body, data, 5) == 0);

	/* A topic op with no body. */
	strcpy(c.topic, "orders");
	c.body = NULL;
	c.body_len = 0;
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_OK);
	CHECK(rr_net_ext_command_decode(b, len, &c2) == RR_OK);
	CHECK(strcmp(c2.topic, "orders") == 0 && c2.body == NULL && c2.body_len == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_ext_command_decode(b, n, &c2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_ext_command_decode(b, len + 1, &c2) == RR_ERR_CORRUPT);
	b[5] = 0;
	CHECK(rr_net_ext_command_decode(b, len, &c2) == RR_ERR_CORRUPT);
	b[5] = 15;
	b[12 + 11] = 'R';
	CHECK(rr_net_ext_command_decode(b, len, &c2) == RR_ERR_CORRUPT);
	CHECK(rr_net_ext_command_encode(&c, b, 10, &len) == RR_ERR_INVALID);
	strcpy(c.op, "Bad-Op");
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_ERR_INVALID);
	memset(c.op, 'a', sizeof(c.op));
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_ERR_INVALID);
	strcpy(c.op, "ok");
	strcpy(c.ext, "Bad");
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_ERR_INVALID);
	strcpy(c.ext, "rr_protobuf");
	strcpy(c.topic, "Bad Topic");
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_ERR_INVALID);
	strcpy(c.topic, "orders");
	c.body = data;
	c.body_len = RR_NET_EXT_COMMAND_BODY_MAX + 1u;
	CHECK(rr_net_ext_command_encode(&c, b, sizeof(b), &len) == RR_ERR_INVALID);

	/* Success: a reply and no text. */
	ok.reply = data;
	ok.reply_len = 5;
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_OK);
	CHECK(len == RR_NET_EXT_COMMAND_OK_FIXED + 5u);
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_OK);
	CHECK(ok2.request_id == 7 && ok2.code == 0 && ok2.text[0] == '\0');
	CHECK(ok2.reply_len == 5 && memcmp(ok2.reply, data, 5) == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_ext_command_ok_decode(reply, n, &ok2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_ext_command_ok_decode(reply, len + 1, &ok2) == RR_ERR_CORRUPT);
	reply[10] = 1;
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_ERR_CORRUPT);
	reply[10] = 0;
	rr_put_le32(reply + 4, 7);
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_ERR_CORRUPT);
	rr_put_le32(reply + 4, 0);

	/* An error: a code and a text, no reply. */
	memset(&ok, 0, sizeof(ok));
	ok.request_id = 8;
	ok.code = 7;
	strcpy(ok.text, "no such schema");
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_OK);
	CHECK(len == RR_NET_EXT_COMMAND_OK_FIXED + 14u);
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_OK);
	CHECK(ok2.code == 7 && strcmp(ok2.text, "no such schema") == 0 && ok2.reply_len == 0);

	/* The rules between code, text and reply. */
	ok.reply = data;
	ok.reply_len = 5;
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_ERR_INVALID);
	ok.reply = NULL;
	ok.reply_len = 0;
	ok.code = 0;
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_ERR_INVALID);
	ok.code = 7;
	memset(ok.text, 'x', sizeof(ok.text));
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_ERR_INVALID);
	ok.text[255] = '\0';
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, sizeof(reply), &len) == RR_OK);
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_OK && strlen(ok2.text) == 255);
	CHECK(rr_net_ext_command_ok_encode(&ok, reply, 20, &len) == RR_ERR_INVALID);
	rr_put_le32(reply + 4, 0);
	CHECK(rr_net_ext_command_ok_decode(reply, len, &ok2) == RR_ERR_CORRUPT);

	/* Both frame types are client frames, and a header with them decodes. */
	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	rr_net_frame_header_t h;

	rr_net_frame_header_encode(hdr, RR_NET_FRAME_EXT_COMMAND, data, sizeof(data));
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.type == RR_NET_FRAME_EXT_COMMAND);
	rr_net_frame_header_encode(hdr, RR_NET_FRAME_EXT_COMMAND_OK, data, sizeof(data));
	CHECK(rr_net_frame_header_decode(hdr, &h) == RR_OK && h.type == RR_NET_FRAME_EXT_COMMAND_OK);
	return 0;
}

static int test_ext_loaded(void)
{
	uint8_t b[RR_NET_EXT_LOADED_MAX_BYTES + 1];
	size_t len = 0;
	const char *two[] = {"rr_protobuf", "audit_x"};
	rr_net_ext_names_t n;
	rr_net_ext_names_t n2;

	set_names(&n, two, 2);
	CHECK(rr_net_ext_loaded_encode(&n, b, &len) == RR_OK);
	CHECK(len == 1u + 12u + 8u && b[0] == 2);
	CHECK(rr_net_ext_loaded_decode(b, len, &n2) == RR_OK);
	CHECK(n2.count == 2 && strcmp(n2.name[0], "rr_protobuf") == 0 &&
	      strcmp(n2.name[1], "audit_x") == 0);

	for (size_t i = 0; i < len; i++) {
		CHECK(rr_net_ext_loaded_decode(b, i, &n2) == RR_ERR_CORRUPT);
	}

	b[len] = 0;
	CHECK(rr_net_ext_loaded_decode(b, len + 1, &n2) == RR_ERR_CORRUPT);
	b[0] = 9;
	CHECK(rr_net_ext_loaded_decode(b, len, &n2) == RR_ERR_CORRUPT);
	b[0] = 1;
	CHECK(rr_net_ext_loaded_decode(b, len, &n2) == RR_ERR_CORRUPT);

	set_names(&n, two, 0);
	CHECK(rr_net_ext_loaded_encode(&n, b, &len) == RR_OK && len == 1u && b[0] == 0);
	CHECK(rr_net_ext_loaded_decode(b, len, &n2) == RR_OK && n2.count == 0);

	set_names(&n, two, 2);
	strcpy(n.name[1], "rr_protobuf");
	CHECK(rr_net_ext_loaded_encode(&n, b, &len) == RR_ERR_INVALID);
	n.count = 9;
	CHECK(rr_net_ext_loaded_encode(&n, b, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_ext_rejected(void)
{
	uint8_t b[RR_NET_EXT_REJECTED_FIXED + RR_NET_EXT_NAME_BYTES + RR_NET_EXT_TEXT_BYTES];
	size_t len = 0;
	rr_net_ext_rejected_t m = {.request_id = 9, .code = 4, .ext = "rr_protobuf"};
	rr_net_ext_rejected_t m2;

	strcpy(m.text, "field 3 is not a string");
	CHECK(rr_net_ext_rejected_encode(&m, b, &len) == RR_OK);
	CHECK(len == RR_NET_EXT_REJECTED_FIXED + 11u + 23u && b[8] == 11);
	CHECK(rr_net_ext_rejected_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 9 && m2.code == 4 && strcmp(m2.ext, "rr_protobuf") == 0);
	CHECK(strcmp(m2.text, m.text) == 0);

	m.text[0] = '\0';
	CHECK(rr_net_ext_rejected_encode(&m, b, &len) == RR_OK &&
	      len == RR_NET_EXT_REJECTED_FIXED + 11u);
	CHECK(rr_net_ext_rejected_decode(b, len, &m2) == RR_OK && m2.text[0] == '\0');

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_ext_rejected_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	CHECK(rr_net_ext_rejected_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);
	b[9] = 1;
	CHECK(rr_net_ext_rejected_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[9] = 0;
	b[4] = 0;
	CHECK(rr_net_ext_rejected_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[4] = 4;
	b[RR_NET_EXT_REJECTED_FIXED] = 'R';
	CHECK(rr_net_ext_rejected_decode(b, len, &m2) == RR_ERR_CORRUPT);

	m.code = 0;
	CHECK(rr_net_ext_rejected_encode(&m, b, &len) == RR_ERR_INVALID);
	m.code = 1;
	strcpy(m.ext, "Bad Name");
	CHECK(rr_net_ext_rejected_encode(&m, b, &len) == RR_ERR_INVALID);
	strcpy(m.ext, "ok");
	memset(m.text, 'x', sizeof(m.text));
	CHECK(rr_net_ext_rejected_encode(&m, b, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_node_list_frames(void)
{
	static uint8_t b[RR_NET_NODE_LIST_OK_MAX + 1];
	rr_net_node_list_ok_t m;
	rr_net_node_list_ok_t m2;
	uint32_t rid = 0;
	size_t len = 0;

	memset(&m, 0, sizeof(m));
	rr_net_settings_default(&m.settings);
	m.settings.max_frame_bytes = RR_NET_MAX_FRAME_BYTES_MAX;
	m.settings.min_voters = 2;
	m.request_id = 5;
	m.count = 2;
	m.rows[0] = (rr_net_node_row_t) {.id = 1,
	                                 .flags = RR_NET_NODE_VOTING | RR_NET_NODE_SELF |
	                                          RR_NET_NODE_READ_ONLY | RR_NET_NODE_FOUNDED,
	                                 .state = RR_NET_HEALTH_STATE_OK,
	                                 .port = 7000,
	                                 .age_ms = 0,
	                                 .host = "node-a"};
	m.rows[1] = (rr_net_node_row_t) {.id = 2,
	                                 .flags = RR_NET_NODE_LEADER,
	                                 .state = RR_NET_NODE_STATE_UNKNOWN,
	                                 .age_ms = RR_NET_NODE_AGE_NONE};

	rr_net_node_list_encode(9, b);
	CHECK(rr_net_node_list_decode(b, RR_NET_NODE_LIST_BYTES, &rid) == RR_OK && rid == 9);
	CHECK(rr_net_node_list_decode(b, RR_NET_NODE_LIST_BYTES + 1, &rid) == RR_ERR_CORRUPT);

	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_OK);
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 5 && m2.count == 2 && m2.rows[0].id == 1 && m2.rows[0].port == 7000);
	CHECK(m2.settings.max_frame_bytes == RR_NET_MAX_FRAME_BYTES_MAX && m2.settings.min_voters == 2);
	CHECK(m2.settings.max_inflight_appends == RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT);
	CHECK(strcmp(m2.rows[0].host, "node-a") == 0 && m2.rows[1].host[0] == '\0');
	CHECK(m2.rows[0].flags ==
	      (RR_NET_NODE_VOTING | RR_NET_NODE_SELF | RR_NET_NODE_READ_ONLY | RR_NET_NODE_FOUNDED));
	CHECK(m2.rows[1].state == RR_NET_NODE_STATE_UNKNOWN &&
	      m2.rows[1].age_ms == RR_NET_NODE_AGE_NONE);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_node_list_ok_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	b[len] = 0;
	CHECK(rr_net_node_list_ok_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);

	rr_put_le32(b + 4, RR_NET_NODES_MAX + 1u);
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	rr_put_le32(b + 4, 2);

	b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 5] = 3;
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 5] = RR_NET_HEALTH_STATE_OK;

	uint8_t row_flags = b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 4];

	b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 4] = RR_NET_NODE_GROUP_NOT_OPEN;
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 4] =
	    (uint8_t) (RR_NET_NODE_GROUP_NOT_OPEN << 1);
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES + 4] = row_flags;
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_OK);

	/* A setting out of its range is refused on both sides. */
	rr_put_le64(b + RR_NET_NODE_LIST_OK_FIXED + 1 + 2, 1);
	CHECK(rr_net_node_list_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	m.settings.max_frame_bytes = 1;
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	m.settings.max_frame_bytes = RR_NET_MAX_FRAME_BYTES_MAX;

	m.rows[0].state = 3;
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	m.rows[0].state = RR_NET_HEALTH_STATE_OK;
	m.rows[0].flags = RR_NET_NODE_GROUP_NOT_OPEN;
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	m.rows[0].flags = (uint8_t) (RR_NET_NODE_GROUP_NOT_OPEN << 1);
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	m.rows[0].flags = 0;
	memset(m.rows[0].host, 'h', RR_NET_HOST_MAX + 1u);
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	m.count = RR_NET_NODES_MAX + 1u;
	CHECK(rr_net_node_list_ok_encode(&m, b, &len) == RR_ERR_INVALID);
	return 0;
}

/* A group at every limit: longest name, zone and tags, 16 members with the longest hosts. */
static void full_group(rr_net_group_info_t *m)
{
	memset(m, 0, sizeof(*m));
	m->request_id = 7;
	m->count = 258;
	m->index = 257;
	m->cluster_applied = 0x0102030405060708ull;
	m->leader = 3;
	m->topic_count = 12;
	m->txlog_bytes = 0x1122334455667788ull;
	m->flags = RR_NET_GROUP_DEFAULT | RR_NET_GROUP_DEGRADED | RR_NET_GROUP_HOSTED;
	m->member_count = RR_NET_NODES_MAX;
	m->tag_count = RR_NET_TAGS_MAX;
	memset(m->name, 'n', RR_NET_TOPIC_NAME_BYTES);
	memset(m->zone, 'z', RR_NET_ZONE_MAX);

	for (size_t i = 0; i < RR_NET_TAGS_MAX; i++) {
		memset(m->tags[i], (int) ('a' + i), RR_NET_TAG_MAX);
	}

	for (size_t i = 0; i < RR_NET_NODES_MAX; i++) {
		m->members[i] = (rr_net_node_row_t) {.id = (int32_t) i + 1,
		                                     .flags = RR_NET_NODE_VOTING,
		                                     .state = RR_NET_HEALTH_STATE_OK,
		                                     .port = (uint16_t) (7000 + i),
		                                     .age_ms = (uint32_t) i};
		memset(m->members[i].host, 'h', RR_NET_HOST_MAX);
	}
}

static int test_group_frames(void)
{
	static uint8_t b[RR_NET_GROUP_INFO_MAX + 1];
	static rr_net_group_info_t m;
	static rr_net_group_info_t m2;
	rr_net_group_list_t q = {.request_id = 4, .index = 9};
	rr_net_group_list_t q2;
	size_t len = 0;

	rr_net_group_list_encode(&q, b);
	CHECK(rr_net_group_list_decode(b, RR_NET_GROUP_LIST_BYTES, &q2) == RR_OK);
	CHECK(q2.request_id == 4 && q2.index == 9);
	CHECK(rr_net_group_list_decode(b, RR_NET_GROUP_LIST_BYTES - 1, &q2) == RR_ERR_CORRUPT);
	CHECK(rr_net_group_list_decode(b, RR_NET_GROUP_LIST_BYTES + 1, &q2) == RR_ERR_CORRUPT);

	full_group(&m);
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_OK && len == RR_NET_GROUP_INFO_MAX);
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 7 && m2.count == 258 && m2.index == 257 && m2.leader == 3);
	CHECK(m2.cluster_applied == m.cluster_applied && m2.txlog_bytes == m.txlog_bytes);
	CHECK(m2.topic_count == 12 && m2.flags == m.flags && m2.member_count == RR_NET_NODES_MAX);
	CHECK(m2.tag_count == RR_NET_TAGS_MAX && strcmp(m2.name, m.name) == 0 &&
	      strcmp(m2.zone, m.zone) == 0 && strcmp(m2.tags[7], m.tags[7]) == 0);

	for (size_t i = 0; i < RR_NET_NODES_MAX; i++) {
		CHECK(m2.members[i].id == m.members[i].id && m2.members[i].port == m.members[i].port &&
		      m2.members[i].age_ms == m.members[i].age_ms &&
		      strcmp(m2.members[i].host, m.members[i].host) == 0);
	}

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_group_info_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	b[len] = 0;
	CHECK(rr_net_group_info_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);

	/* Each count, length and the reserved field are checked on decode. */
	const size_t bytes[] = {36, 37, 38, 39, 40, 42};
	const uint8_t bad[] = {32, RR_NET_NODES_MAX + 1u, RR_NET_TAGS_MAX + 1u, RR_NET_ZONE_MAX + 1u, 0,
	                       1};

	for (size_t i = 0; i < sizeof(bytes) / sizeof(bytes[0]); i++) {
		uint8_t keep = b[bytes[i]];

		b[bytes[i]] = bytes[i] == 40 ? 0 : bad[i];

		if (bytes[i] == 40) {
			rr_put_le16(b + 40, RR_NET_TOPIC_NAME_BYTES + 1u);
		}

		CHECK(rr_net_group_info_decode(b, len, &m2) == RR_ERR_CORRUPT);
		b[bytes[i]] = keep;
		rr_put_le16(b + 40, RR_NET_TOPIC_NAME_BYTES);
	}

	size_t tag0 = RR_NET_GROUP_INFO_FIXED + RR_NET_TOPIC_NAME_BYTES + RR_NET_ZONE_MAX;

	b[tag0] = 0;
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[tag0] = RR_NET_TAG_MAX + 1u;
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[tag0] = RR_NET_TAG_MAX;
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_OK);

	/* An index past the end: no name, tags or rows. */
	memset(&m, 0, sizeof(m));
	m.request_id = 1;
	m.count = 2;
	m.index = 5;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_OK && len == RR_NET_GROUP_INFO_FIXED);
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_OK && m2.count == 2 && m2.name[0] == '\0');

	full_group(&m);
	m.flags = 32;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);
	full_group(&m);
	m.member_count = RR_NET_NODES_MAX + 1u;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);
	full_group(&m);
	m.tag_count = RR_NET_TAGS_MAX + 1u;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);
	full_group(&m);
	m.tags[2][0] = '\0';
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);
	full_group(&m);
	m.members[3].state = 3;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);

	full_group(&m);
	m.members[3].flags = RR_NET_NODE_VOTING | RR_NET_NODE_GROUP_NOT_OPEN;
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_OK);
	CHECK(rr_net_group_info_decode(b, len, &m2) == RR_OK);
	CHECK(m2.members[3].flags == (RR_NET_NODE_VOTING | RR_NET_NODE_GROUP_NOT_OPEN) &&
	      m2.members[2].flags == RR_NET_NODE_VOTING);
	m.members[3].flags = (uint8_t) (RR_NET_NODE_GROUP_NOT_OPEN << 1);
	CHECK(rr_net_group_info_encode(&m, b, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_health_frames(void)
{
	uint8_t b[RR_NET_HEALTH_OK_BYTES];
	uint32_t rid = 0;
	rr_net_health_ok_t m = {.request_id = 7, .state = RR_NET_HEALTH_STATE_UNHEALTHY, .reasons = 3};
	rr_net_health_ok_t m2;

	rr_net_health_encode(11, b);
	CHECK(rr_net_health_decode(b, RR_NET_HEALTH_BYTES, &rid) == RR_OK && rid == 11);
	CHECK(rr_net_health_decode(b, RR_NET_HEALTH_BYTES + 1, &rid) == RR_ERR_CORRUPT);
	CHECK(rr_net_health_decode(b, 0, &rid) == RR_ERR_CORRUPT);

	CHECK(rr_net_health_ok_encode(&m, b) == RR_OK);
	CHECK(rr_net_health_ok_decode(b, sizeof(b), &m2) == RR_OK);
	CHECK(m2.request_id == 7 && m2.state == RR_NET_HEALTH_STATE_UNHEALTHY && m2.reasons == 3);
	CHECK(rr_net_health_ok_decode(b, sizeof(b) - 1, &m2) == RR_ERR_CORRUPT);

	b[5] = 1;
	CHECK(rr_net_health_ok_decode(b, sizeof(b), &m2) == RR_ERR_CORRUPT);
	b[5] = 0;
	b[4] = 3;
	CHECK(rr_net_health_ok_decode(b, sizeof(b), &m2) == RR_ERR_CORRUPT);
	m.state = 3;
	CHECK(rr_net_health_ok_encode(&m, b) == RR_ERR_INVALID);

	return 0;
}

/* A NODE_HEALTH body with led_n groups (ids 1 up), a zone of zn bytes and tags of tag_len bytes. */
static size_t node_health_raw(uint8_t *b, uint16_t led_n, size_t zn, uint8_t tags, uint8_t tag_len)
{
	memset(b, 0, RR_NET_NODE_HEALTH_FIXED);
	b[0] = 1;
	rr_put_le32(b + 4, 3);
	rr_put_le16(b + 8, 3);
	rr_put_le16(b + 10, led_n);
	b[12] = (uint8_t) zn;
	b[13] = tags;

	size_t p = RR_NET_NODE_HEALTH_FIXED;

	for (uint16_t i = 0; i < led_n; i++) {
		rr_put_le32(b + p, i + 1u);
		rr_put_le64(b + p + 4, 10u + i);
		p += RR_NET_NODE_HEALTH_LED_BYTES;
	}

	memset(b + p, 'z', zn);
	p += zn;

	for (uint8_t i = 0; i < tags; i++) {
		b[p] = tag_len;
		memset(b + p + 1, 'a' + i, tag_len);
		p += 1u + tag_len;
	}

	return p;
}

/* Decodes a copy in a buffer of exactly len bytes, so ASan sees a read past the body. */
static rr_status_t node_health_decode_exact(const uint8_t *b, size_t len)
{
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	rr_net_node_health_t m;
	uint8_t *exact = rr_alloc(RR_MEM_NET, len);

	if (exact == NULL) {
		return RR_ERR_NOMEM;
	}

	memcpy(exact, b, len);

	rr_status_t st = rr_net_node_health_decode(exact, len, &m, led);

	rr_free(exact);
	return st;
}

static int test_node_health_decode_rules(void)
{
	static uint8_t b[RR_NET_NODE_HEALTH_MAX + 128];
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	rr_net_node_health_t m;
	size_t n =
	    node_health_raw(b, RR_NET_MAX_GROUPS_MAX, RR_NET_ZONE_MAX, RR_NET_TAGS_MAX, RR_NET_TAG_MAX);

	CHECK(n == RR_NET_NODE_HEALTH_MAX - RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_AFFECTED_BYTES);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_OK);
	CHECK(m.state == 1 && m.reasons == 3 && m.hosted == 3 && m.led_count == RR_NET_MAX_GROUPS_MAX);
	CHECK(m.affected_count == 0);
	CHECK(m.tag_count == RR_NET_TAGS_MAX && strlen(m.zone) == RR_NET_ZONE_MAX);
	CHECK(strlen(m.tags[7]) == RR_NET_TAG_MAX && m.tags[7][0] == 'h');
	CHECK(led[255].group_id == 256 && led[255].term == 265);
	CHECK(rr_net_node_health_decode(b, n - 1, &m, led) == RR_ERR_CORRUPT);
	CHECK(rr_net_node_health_decode(b, n + 1, &m, led) == RR_ERR_CORRUPT);

	n = node_health_raw(b, RR_NET_MAX_GROUPS_MAX + 1u, 0, 0, 1);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	n = node_health_raw(b, 0, RR_NET_ZONE_MAX + 1u, 0, 1);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	n = node_health_raw(b, 0, 0, RR_NET_TAGS_MAX + 1u, 1);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	n = node_health_raw(b, 0, 0, 1, RR_NET_TAG_MAX + 1u);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	n = node_health_raw(b, 0, 0, 1, 0);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);

	n = node_health_raw(b, 2, 3, 2, 4);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_OK);

	CHECK(node_health_decode_exact(b, n - 1) == RR_ERR_CORRUPT);

	size_t cut = node_health_raw(b, 2, 0, 0, 1);

	CHECK(node_health_decode_exact(b, cut - RR_NET_NODE_HEALTH_LED_BYTES / 2) == RR_ERR_CORRUPT);
	cut = node_health_raw(b, 0, 3, 0, 1);
	CHECK(node_health_decode_exact(b, cut - 1) == RR_ERR_CORRUPT);
	n = node_health_raw(b, 2, 3, 2, 4);
	CHECK(rr_net_node_health_decode(b, 8, &m, led) == RR_ERR_CORRUPT);

	const size_t reserved[] = {1, 2, 3};

	for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		b[reserved[i]] = 1;
		CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
		b[reserved[i]] = 0;
	}

	b[0] = 3;
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	b[0] = 1;
	rr_put_le16(b + 8, RR_NET_MAX_GROUPS_MAX + 1u);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	rr_put_le16(b + 8, RR_NET_MAX_GROUPS_MAX);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_OK && m.hosted == RR_NET_MAX_GROUPS_MAX);

	const size_t g0 = RR_NET_NODE_HEALTH_FIXED;
	const size_t g1 = g0 + RR_NET_NODE_HEALTH_LED_BYTES;

	rr_put_le32(b + g0, 0);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	rr_put_le32(b + g0, 2);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	rr_put_le32(b + g0, 3);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	rr_put_le32(b + g0, 1);
	rr_put_le64(b + g1 + 4, 0);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	rr_put_le64(b + g1 + 4, 11);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_OK);

	const size_t zone = g1 + RR_NET_NODE_HEALTH_LED_BYTES;
	const size_t tag1 = zone + 3 + 5;

	b[zone + 1] = ' ';
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	b[zone + 1] = 'z';
	b[tag1 + 2] = '/';
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	memset(b + tag1 + 1, 'a', 4);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_ERR_CORRUPT);
	memset(b + tag1 + 1, 'b', 4);
	CHECK(rr_net_node_health_decode(b, n, &m, led) == RR_OK);
	CHECK(strcmp(m.zone, "zzz") == 0 && strcmp(m.tags[1], "bbbb") == 0);
	return 0;
}

static int test_node_health_encode_rules(void)
{
	static uint8_t b[RR_NET_NODE_HEALTH_MAX];
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	static rr_net_node_led_t back[RR_NET_MAX_GROUPS_MAX];
	rr_net_node_health_t m = {
	    .state = 2, .reasons = 9, .hosted = 4, .led_count = 2, .tag_count = 2};
	rr_net_node_health_t m2;
	size_t len = 0;

	strcpy(m.zone, "eu-west-1a");
	strcpy(m.tags[0], "ssd");
	strcpy(m.tags[1], "rack.7");
	led[0] = (rr_net_node_led_t) {.group_id = 3, .term = 5};
	led[1] = (rr_net_node_led_t) {.group_id = 9, .term = 1};

	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);
	CHECK(len == RR_NET_NODE_HEALTH_FIXED + 2 * RR_NET_NODE_HEALTH_LED_BYTES + 10 + 4 + 7);
	CHECK(rr_net_node_health_decode(b, len, &m2, back) == RR_OK);
	CHECK(m2.state == 2 && m2.reasons == 9 && m2.hosted == 4 && m2.led_count == 2);
	CHECK(m2.tag_count == 2 && strcmp(m2.zone, m.zone) == 0);
	CHECK(strcmp(m2.tags[0], "ssd") == 0 && strcmp(m2.tags[1], "rack.7") == 0);
	CHECK(back[0].group_id == 3 && back[0].term == 5 && back[1].group_id == 9 && back[1].term == 1);

	rr_net_node_health_t e = {.state = 0};

	CHECK(rr_net_node_health_encode(&e, NULL, b, &len) == RR_OK);
	CHECK(len == RR_NET_NODE_HEALTH_FIXED);
	CHECK(rr_net_node_health_decode(b, len, &m2, back) == RR_OK && m2.zone[0] == '\0');

	rr_net_node_health_t bad = m;

	bad.state = 3;
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	bad.hosted = RR_NET_MAX_GROUPS_MAX + 1u;
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	bad.led_count = RR_NET_MAX_GROUPS_MAX + 1u;
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	bad.tag_count = RR_NET_TAGS_MAX + 1u;
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	memset(bad.zone, 'z', sizeof(bad.zone));
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	strcpy(bad.zone, "eu west");
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	bad.tags[1][0] = '\0';
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	strcpy(bad.tags[1], "a,b");
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);
	bad = m;
	strcpy(bad.tags[1], "ssd");
	CHECK(rr_net_node_health_encode(&bad, led, b, &len) == RR_ERR_INVALID);

	led[0].group_id = 0;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	led[0].group_id = 9;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	led[0].group_id = 10;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	led[0].group_id = 3;
	led[1].term = 0;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	return 0;
}

/* A degraded report: led groups 3 and 9, affected groups 2, 5 and 12, no zone and no tags. */
static void affected_report(rr_net_node_health_t *m, rr_net_node_led_t *led)
{
	memset(m, 0, sizeof(*m));
	m->state = RR_NET_HEALTH_STATE_DEGRADED;
	m->reasons = RR_NET_HEALTH_GROUP_NOT_OPEN | RR_NET_HEALTH_EXT_MISSING;
	m->hosted = 4;
	m->led_count = 2;
	m->affected_count = 3;
	m->affected[0] = 2;
	m->affected[1] = 5;
	m->affected[2] = 12;
	led[0] = (rr_net_node_led_t) {.group_id = 3, .term = 5};
	led[1] = (rr_net_node_led_t) {.group_id = 9, .term = 1};
}

static int test_node_health_affected_encode(void)
{
	static uint8_t b[RR_NET_NODE_HEALTH_MAX];
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	static rr_net_node_led_t back[RR_NET_MAX_GROUPS_MAX];
	static rr_net_node_health_t m;
	static rr_net_node_health_t m2;
	const size_t ids = RR_NET_NODE_HEALTH_FIXED + 2 * RR_NET_NODE_HEALTH_LED_BYTES;
	size_t len = 0;

	affected_report(&m, led);
	strcpy(m.zone, "az1");
	m.tag_count = 1;
	strcpy(m.tags[0], "ssd");
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);
	CHECK(len == ids + 3 * RR_NET_NODE_HEALTH_AFFECTED_BYTES + 3 + 4);
	CHECK(rr_get_le16(b + 14) == 3 && rr_get_le32(b + ids) == 2 && rr_get_le32(b + ids + 4) == 5);
	CHECK(rr_get_le32(b + ids + 8) == 12 && memcmp(b + ids + 12, "az1", 3) == 0);
	CHECK(rr_net_node_health_decode(b, len, &m2, back) == RR_OK);
	CHECK(m2.state == RR_NET_HEALTH_STATE_DEGRADED && m2.reasons == m.reasons && m2.hosted == 4);
	CHECK(m2.led_count == 2 && back[1].group_id == 9 && m2.affected_count == 3);
	CHECK(m2.affected[0] == 2 && m2.affected[1] == 5 && m2.affected[2] == 12);
	CHECK(strcmp(m2.zone, "az1") == 0 && m2.tag_count == 1 && strcmp(m2.tags[0], "ssd") == 0);

	m.state = RR_NET_HEALTH_STATE_UNHEALTHY;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);
	m.state = RR_NET_HEALTH_STATE_OK;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);

	affected_report(&m, led);
	m.reasons = RR_NET_HEALTH_EXT_MISSING;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	affected_report(&m, led);
	m.affected_count = 0;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);

	const uint32_t bad_second[] = {0, 2, 1, 3, 9, 12, 13};

	for (size_t i = 0; i < sizeof(bad_second) / sizeof(bad_second[0]); i++) {
		affected_report(&m, led);
		m.affected[1] = bad_second[i];
		CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	}

	affected_report(&m, led);
	m.affected[0] = 0;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	affected_report(&m, led);
	m.affected[1] = 4;
	m.affected[2] = 10;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);

	affected_report(&m, led);
	m.led_count = 0;
	m.affected_count = RR_NET_MAX_GROUPS_MAX;

	for (uint32_t i = 0; i < RR_NET_MAX_GROUPS_MAX; i++) {
		m.affected[i] = 2u * i + 1u;
	}

	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);
	CHECK(len ==
	      RR_NET_NODE_HEALTH_FIXED + RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_AFFECTED_BYTES);
	CHECK(rr_net_node_health_decode(b, len, &m2, back) == RR_OK);
	CHECK(m2.affected_count == RR_NET_MAX_GROUPS_MAX && m2.affected[255] == 511);
	m.affected_count = RR_NET_MAX_GROUPS_MAX + 1u;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_ERR_INVALID);
	return 0;
}

static int test_node_health_affected_decode(void)
{
	static uint8_t b[RR_NET_NODE_HEALTH_MAX + 64];
	static rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
	static rr_net_node_health_t m;
	static rr_net_node_health_t m2;
	const size_t ids = RR_NET_NODE_HEALTH_FIXED + 2 * RR_NET_NODE_HEALTH_LED_BYTES;
	size_t len = 0;

	affected_report(&m, led);
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK);
	CHECK(len == ids + 3 * RR_NET_NODE_HEALTH_AFFECTED_BYTES);
	CHECK(node_health_decode_exact(b, len) == RR_OK);
	CHECK(node_health_decode_exact(b, len - 1) == RR_ERR_CORRUPT);
	CHECK(node_health_decode_exact(b, len - RR_NET_NODE_HEALTH_AFFECTED_BYTES) == RR_ERR_CORRUPT);
	b[len] = 0;
	CHECK(rr_net_node_health_decode(b, len + 1, &m2, led) == RR_ERR_CORRUPT);

	rr_put_le32(b + 4, RR_NET_HEALTH_EXT_MISSING);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_ERR_CORRUPT);
	rr_put_le32(b + 4, m.reasons);
	b[0] = RR_NET_HEALTH_STATE_OK;
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_ERR_CORRUPT);
	b[0] = RR_NET_HEALTH_STATE_UNHEALTHY;
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_OK);

	const uint32_t bad_second[] = {0, 2, 1, 3, 9, 12, 13};

	for (size_t i = 0; i < sizeof(bad_second) / sizeof(bad_second[0]); i++) {
		rr_put_le32(b + ids + 4, bad_second[i]);
		CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_ERR_CORRUPT);
	}

	rr_put_le32(b + ids + 4, 5);
	rr_put_le32(b + ids, 0);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_ERR_CORRUPT);
	rr_put_le32(b + ids, 2);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_OK && m2.affected[1] == 5);

	/* The reason without a list. */
	m.affected_count = 0;
	m.reasons = RR_NET_HEALTH_EXT_MISSING;
	CHECK(rr_net_node_health_encode(&m, led, b, &len) == RR_OK && len == ids);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_OK && m2.affected_count == 0);
	rr_put_le32(b + 4, RR_NET_HEALTH_GROUP_NOT_OPEN);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_ERR_CORRUPT);

	/* One id more than the limit, with every byte of it present. */
	memset(b, 0, sizeof(b));
	b[0] = RR_NET_HEALTH_STATE_DEGRADED;
	rr_put_le32(b + 4, RR_NET_HEALTH_GROUP_NOT_OPEN);
	rr_put_le16(b + 14, RR_NET_MAX_GROUPS_MAX + 1u);

	for (uint32_t i = 0; i <= RR_NET_MAX_GROUPS_MAX; i++) {
		rr_put_le32(b + RR_NET_NODE_HEALTH_FIXED + i * RR_NET_NODE_HEALTH_AFFECTED_BYTES, i + 1u);
	}

	len = RR_NET_NODE_HEALTH_FIXED + RR_NET_MAX_GROUPS_MAX * RR_NET_NODE_HEALTH_AFFECTED_BYTES;
	CHECK(rr_net_node_health_decode(b, len + RR_NET_NODE_HEALTH_AFFECTED_BYTES, &m2, led) ==
	      RR_ERR_CORRUPT);
	rr_put_le16(b + 14, RR_NET_MAX_GROUPS_MAX);
	CHECK(rr_net_node_health_decode(b, len, &m2, led) == RR_OK && m2.affected[255] == 256);
	return 0;
}

static int test_sample_frames(void)
{
	uint8_t b[512];
	size_t len = 0;
	rr_net_sample_t q = {.request_id = 5, .budget = 4096, .name = "orders"};
	rr_net_sample_t q2;

	CHECK(rr_net_sample_encode(&q, b, &len) == RR_OK && len == RR_NET_SAMPLE_FIXED + 6u);
	CHECK(rr_net_sample_decode(b, len, &q2) == RR_OK);
	CHECK(q2.request_id == 5 && q2.budget == 4096 && strcmp(q2.name, "orders") == 0);
	CHECK(rr_net_sample_decode(b, len - 1, &q2) == RR_ERR_CORRUPT);
	CHECK(rr_net_sample_decode(b, len + 1, &q2) == RR_ERR_CORRUPT);
	CHECK(rr_net_sample_decode(b, RR_NET_SAMPLE_FIXED - 1, &q2) == RR_ERR_CORRUPT);
	b[4] = 1;
	CHECK(rr_net_sample_decode(b, len, &q2) == RR_ERR_CORRUPT);
	b[4] = 0;
	b[6] = 0;
	CHECK(rr_net_sample_decode(b, len, &q2) == RR_ERR_CORRUPT);
	q.name[0] = '\0';
	CHECK(rr_net_sample_encode(&q, b, &len) == RR_ERR_INVALID);

	static const uint8_t value[3] = {1, 2, 3};
	rr_net_sample_ok_t m;
	rr_net_sample_ok_t m2;

	memset(&m, 0, sizeof(m));
	m.request_id = 9;
	m.count = 1;
	m.sequence = 77;
	m.commit_time_us = 1234;
	m.value_size = 3;
	m.rec.payload_tag = 4;
	m.rec.value = value;
	m.rec.value_len = 3;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_OK);
	CHECK(rr_net_sample_ok_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 9 && m2.count == 1 && m2.flags == 0 && m2.sequence == 77);
	CHECK(m2.commit_time_us == 1234 && m2.value_size == 3 && m2.rec.payload_tag == 4);
	CHECK(m2.rec.value_len == 3 && memcmp(m2.rec.value, value, 3) == 0);
	CHECK(rr_net_sample_ok_decode(b, len - 1, &m2) == RR_ERR_CORRUPT);
	CHECK(rr_net_sample_ok_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);
	CHECK(rr_net_sample_ok_encode(&m, b, len - 1, &len) == RR_ERR_NOMEM);

	m.value_size = 4;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_ERR_INVALID);

	m.flags = RR_NET_SAMPLE_VALUE_OMITTED;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_ERR_INVALID);
	m.rec.value = NULL;
	m.rec.value_len = 0;
	m.value_size = 9000;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_OK);
	CHECK(rr_net_sample_ok_decode(b, len, &m2) == RR_OK);
	CHECK(m2.flags == RR_NET_SAMPLE_VALUE_OMITTED && m2.value_size == 9000 &&
	      m2.rec.value_len == 0);

	m.rec.seq_delta = 1;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_ERR_INVALID);
	m.rec.seq_delta = 0;
	m.flags = 2;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_ERR_INVALID);

	memset(&m, 0, sizeof(m));
	m.request_id = 3;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_OK &&
	      len == RR_NET_SAMPLE_OK_FIXED);
	CHECK(rr_net_sample_ok_decode(b, len, &m2) == RR_OK && m2.count == 0 && m2.request_id == 3);
	CHECK(rr_net_sample_ok_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);
	b[5] = 1;
	CHECK(rr_net_sample_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[5] = 0;
	b[4] = 2;
	CHECK(rr_net_sample_ok_decode(b, len, &m2) == RR_ERR_CORRUPT);
	m.count = 2;
	CHECK(rr_net_sample_ok_encode(&m, b, sizeof(b), &len) == RR_ERR_INVALID);
	return 0;
}

static void found_list(rr_net_found_prepare_t *m, uint8_t voters, uint8_t count)
{
	memset(m, 0, sizeof(*m));
	rr_net_settings_default(&m->settings);
	m->request_id = 9;
	m->voters = voters;
	m->count = count;

	for (uint8_t i = 0; i < count; i++) {
		m->nodes[i].port = (uint16_t) (7000 + i);
		snprintf(m->nodes[i].host, sizeof(m->nodes[i].host), "node%u.example.org", (unsigned) i);
	}
}

static int test_setting_set_frames(void)
{
	uint8_t b[RR_NET_SETTING_SET_BYTES];
	uint8_t o[RR_NET_SETTING_OK_BYTES];
	uint32_t rid = 0;
	uint16_t key = 0;
	uint64_t value = 0;
	uint8_t flags = 0;

	rr_net_setting_set_encode(7, RR_NET_SETTING_MIN_VOTERS, 0x0102030405060708ull, b);
	CHECK(rr_net_setting_set_decode(b, sizeof(b), &rid, &key, &value) == RR_OK && rid == 7 &&
	      key == RR_NET_SETTING_MIN_VOTERS && value == 0x0102030405060708ull);
	CHECK(b[4] == 3 && b[5] == 0 && b[6] == 8 && b[13] == 1);
	CHECK(rr_net_setting_set_decode(b, sizeof(b) - 1, &rid, &key, &value) == RR_ERR_CORRUPT);
	CHECK(rr_net_setting_set_decode(b, sizeof(b) + 1, &rid, &key, &value) == RR_ERR_CORRUPT);
	b[4] = 0;
	CHECK(rr_net_setting_set_decode(b, sizeof(b), &rid, &key, &value) == RR_ERR_CORRUPT);

	rr_net_setting_ok_encode(9, RR_NET_SETTING_OK_RESTART, o);
	CHECK(rr_net_setting_ok_decode(o, sizeof(o), &rid, &flags) == RR_OK && rid == 9 &&
	      flags == RR_NET_SETTING_OK_RESTART);
	CHECK(rr_net_setting_ok_decode(o, sizeof(o) - 1, &rid, &flags) == RR_ERR_CORRUPT);
	o[4] = 2;
	CHECK(rr_net_setting_ok_decode(o, sizeof(o), &rid, &flags) == RR_ERR_CORRUPT);
	return 0;
}

static int test_settings_frames(void)
{
	uint8_t b[RR_NET_SETTINGS_BYTES];
	uint8_t c[RR_NET_SETTINGS_BYTES];
	rr_net_settings_t s;
	rr_net_settings_t s2;

	rr_net_settings_default(&s);
	CHECK(s.max_frame_bytes == RR_NET_MAX_FRAME_BYTES_DEFAULT);
	CHECK(s.max_inflight_appends == RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT);
	CHECK(s.min_voters == RR_NET_MIN_VOTERS_DEFAULT);
	CHECK(s.max_groups == RR_NET_MAX_GROUPS_DEFAULT);
	CHECK(rr_net_settings_encode(&s, b) == RR_OK);
	CHECK(rr_net_settings_decode(b, sizeof(b), &s2) == RR_OK);
	CHECK(memcmp(&s, &s2, sizeof(s)) == 0);
	CHECK(rr_net_settings_decode(b, sizeof(b) - 1, &s2) == RR_ERR_CORRUPT);

	/* Both ends of each range pass, one step outside fails, on both sides of the wire. */
	uint64_t *f[RR_NET_SETTINGS_COUNT] = {&s.max_frame_bytes, &s.max_inflight_appends,
	                                      &s.min_voters, &s.max_groups};
	uint64_t lo[RR_NET_SETTINGS_COUNT] = {RR_NET_MAX_FRAME_BYTES_MIN,
	                                      RR_NET_MAX_INFLIGHT_APPENDS_MIN, RR_NET_MIN_VOTERS_MIN,
	                                      RR_NET_MAX_GROUPS_MIN};
	uint64_t hi[RR_NET_SETTINGS_COUNT] = {RR_NET_MAX_FRAME_BYTES_MAX,
	                                      RR_NET_MAX_INFLIGHT_APPENDS_MAX, RR_NET_MIN_VOTERS_MAX,
	                                      RR_NET_MAX_GROUPS_MAX};

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		uint8_t *v = c + 1 + i * RR_NET_SETTING_ENTRY_BYTES + 2;

		rr_net_settings_default(&s);
		*f[i] = lo[i];
		CHECK(rr_net_settings_encode(&s, c) == RR_OK);
		CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_OK);
		*f[i] = hi[i];
		CHECK(rr_net_settings_encode(&s, c) == RR_OK);
		CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_OK);
		*f[i] = lo[i] - 1;
		CHECK(rr_net_settings_encode(&s, c) == RR_ERR_INVALID);
		*f[i] = hi[i] + 1;
		CHECK(rr_net_settings_encode(&s, c) == RR_ERR_INVALID);
		memcpy(c, b, sizeof(c));
		rr_put_le64(v, lo[i] - 1);
		CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_ERR_CORRUPT);
		rr_put_le64(v, hi[i] + 1);
		CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_ERR_CORRUPT);
	}

	/* A repeated key, an unknown key and a wrong count are refused. */
	memcpy(c, b, sizeof(c));
	rr_put_le16(c + 1 + RR_NET_SETTING_ENTRY_BYTES, RR_NET_SETTING_MAX_FRAME_BYTES);
	CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_ERR_CORRUPT);
	memcpy(c, b, sizeof(c));
	rr_put_le16(c + 1, 99);
	CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_ERR_CORRUPT);
	memcpy(c, b, sizeof(c));
	c[0] = RR_NET_SETTINGS_COUNT - 1u;
	CHECK(rr_net_settings_decode(c, sizeof(c), &s2) == RR_ERR_CORRUPT);
	return 0;
}

static int test_found_frames(void)
{
	uint8_t b[RR_NET_FOUND_PREPARE_MAX + 1];
	uint8_t c[RR_NET_FOUND_PREPARE_MAX + 1];
	rr_net_found_prepare_t m;
	rr_net_found_prepare_t m2;
	size_t len = 0;

	found_list(&m, 3, 5);
	CHECK(rr_net_found_prepare_encode(&m, b, &len) == RR_OK);
	CHECK(rr_net_found_prepare_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 9 && m2.voters == 3 && m2.count == 5);
	CHECK(m2.nodes[4].port == 7004 && strcmp(m2.nodes[4].host, "node4.example.org") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_found_prepare_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	b[len] = 0;
	CHECK(rr_net_found_prepare_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);

	/* The largest list fits RR_NET_FOUND_PREPARE_MAX. */
	found_list(&m, 5, RR_NET_FOUND_NODES_MAX);

	for (size_t i = 0; i < m.count; i++) {
		memset(m.nodes[i].host, 'a', RR_NET_HOST_MAX);
		m.nodes[i].host[RR_NET_HOST_MAX] = '\0';
		m.nodes[i].host[0] = (char) ('a' + i);
	}

	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_OK && len == RR_NET_FOUND_PREPARE_MAX);
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_OK && m2.count == RR_NET_FOUND_NODES_MAX);

	/* Rules on the encoder. */
	found_list(&m, 3, 5);
	m.voters = 4;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_OK);
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_OK && m2.voters == 4);
	m.voters = 2;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_OK);
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_OK && m2.voters == 2);
	m.voters = 1;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	m.voters = 6;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	m.voters = 5;
	m.count = 4;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	found_list(&m, 3, 2);
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	found_list(&m, 3, RR_NET_FOUND_NODES_MAX);
	m.count = RR_NET_FOUND_NODES_MAX + 1u;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	found_list(&m, 3, 3);
	m.nodes[2] = m.nodes[0];
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	found_list(&m, 3, 3);
	m.nodes[1].port = 0;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);
	found_list(&m, 3, 3);
	snprintf(m.nodes[1].host, sizeof(m.nodes[1].host), "bad host");
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_ERR_INVALID);

	/* The same rules on the decoder, and a host with a zero byte inside. */
	found_list(&m, 3, 3);
	CHECK(rr_net_found_prepare_encode(&m, b, &len) == RR_OK);
	memcpy(c, b, len);
	c[4] = 4;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[5] = 2;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[5] = RR_NET_FOUND_NODES_MAX + 1u;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[RR_NET_FOUND_PREPARE_FIXED + RR_NET_SETTINGS_BYTES + RR_NET_FOUND_NODE_FIXED + 2] = 0;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[RR_NET_FOUND_PREPARE_FIXED + RR_NET_SETTINGS_BYTES + RR_NET_FOUND_NODE_FIXED + 3] = 0;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[RR_NET_FOUND_PREPARE_FIXED + RR_NET_SETTINGS_BYTES + 2] = RR_NET_HOST_MAX + 1u;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);

	/* A joiner list may carry fewer voters than min_voters; the digest follows the settings. */
	found_list(&m, 2, 3);
	m.settings.min_voters = 3;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_OK);
	found_list(&m, 3, 3);
	m.settings.max_inflight_appends = 9;
	CHECK(rr_net_found_prepare_encode(&m, c, &len) == RR_OK);
	CHECK(rr_net_found_digest(c, len) != rr_net_found_digest(b, len));
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_OK &&
	      m2.settings.max_inflight_appends == 9);
	memcpy(c, b, len);
	c[RR_NET_FOUND_PREPARE_FIXED + 1 + 2 * RR_NET_SETTING_ENTRY_BYTES + 2] = 6;
	CHECK(rr_net_found_prepare_decode(c, len, &m2) == RR_ERR_CORRUPT);

	/* The digest ignores the request id and follows every other byte. */
	uint32_t d = rr_net_found_digest(b, len);

	memcpy(c, b, len);
	rr_put_le32(c, 77);
	CHECK(rr_net_found_digest(c, len) == d);
	c[len - 1] ^= 1;
	CHECK(rr_net_found_digest(c, len) != d);

	/* COMMIT, ABORT and OK. */
	uint8_t cb[RR_NET_FOUND_COMMIT_BYTES];
	uint8_t ib[RR_NET_FOUND_ID_BYTES];
	uint32_t id = 0;
	uint32_t dg = 0;

	rr_net_found_commit_encode(5, d, cb);
	CHECK(rr_net_found_commit_decode(cb, sizeof(cb), &id, &dg) == RR_OK && id == 5 && dg == d);
	CHECK(rr_net_found_commit_decode(cb, sizeof(cb) - 1, &id, &dg) == RR_ERR_CORRUPT);
	rr_net_found_id_encode(6, ib);
	CHECK(rr_net_found_id_decode(ib, sizeof(ib), &id) == RR_OK && id == 6);
	CHECK(rr_net_found_id_decode(ib, sizeof(ib) + 1, &id) == RR_ERR_CORRUPT);
	return 0;
}

static int test_leader_frames(void)
{
	static uint8_t b[RR_NET_LEADER_TRANSFER_FIXED + RR_NET_HOST_MAX + RR_NET_TOPIC_NAME_BYTES + 1];
	rr_net_leader_transfer_t m = {
	    .request_id = 9, .port = 7443, .host = "n2.example", .group = "billing"};
	rr_net_leader_transfer_t m2;
	size_t len = 0;

	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_OK);
	CHECK(len == RR_NET_LEADER_TRANSFER_FIXED + strlen(m.host) + strlen(m.group));
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_OK && m2.request_id == 9);
	CHECK(m2.port == 7443 && strcmp(m2.host, "n2.example") == 0 &&
	      strcmp(m2.group, "billing") == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_leader_transfer_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	b[len] = 'x';
	CHECK(rr_net_leader_transfer_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);
	b[RR_NET_LEADER_TRANSFER_FIXED + strlen(m.host)] = '\0';
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_ERR_CORRUPT);
	b[RR_NET_LEADER_TRANSFER_FIXED] = ' ';
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_ERR_CORRUPT);

	/* No node: port 0 and no host. A port without a host, or a host without one, is refused. */
	memset(m.host, 0, sizeof(m.host));
	m.port = 0;
	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_OK && len == 15);
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_OK && m2.port == 0 &&
	      m2.host[0] == '\0');
	rr_put_le16(b + 4, 7);
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_ERR_CORRUPT);
	m.port = 7;
	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_ERR_INVALID);
	m.port = 0;
	snprintf(m.host, sizeof(m.host), "n2");
	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_ERR_INVALID);

	/* The longest host and group, and the group empty or one byte too long. */
	memset(m.host, 'h', RR_NET_HOST_MAX);
	memset(m.group, 'g', RR_NET_TOPIC_NAME_BYTES);
	m.port = 1;
	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_OK);
	CHECK(len == sizeof(b) - 1 && rr_net_leader_transfer_decode(b, len, &m2) == RR_OK);
	b[6] = RR_NET_HOST_MAX + 1;
	CHECK(rr_net_leader_transfer_decode(b, len, &m2) == RR_ERR_CORRUPT);
	m.group[0] = '\0';
	CHECK(rr_net_leader_transfer_encode(&m, b, &len) == RR_ERR_INVALID);

	rr_net_leader_transfer_ok_t ok = {5, 3, 1ull << 40};
	rr_net_leader_transfer_ok_t ok2;
	uint8_t ob[RR_NET_LEADER_TRANSFER_OK_BYTES];

	rr_net_leader_transfer_ok_encode(&ok, ob);
	CHECK(rr_net_leader_transfer_ok_decode(ob, sizeof(ob), &ok2) == RR_OK);
	CHECK(ok2.request_id == 5 && ok2.node_id == 3 && ok2.term == (1ull << 40));
	CHECK(rr_net_leader_transfer_ok_decode(ob, sizeof(ob) - 1, &ok2) == RR_ERR_CORRUPT);
	rr_put_le32(ob + 4, 0);
	CHECK(rr_net_leader_transfer_ok_decode(ob, sizeof(ob), &ok2) == RR_ERR_CORRUPT);
	rr_put_le32(ob + 4, 0x80000000u);
	CHECK(rr_net_leader_transfer_ok_decode(ob, sizeof(ob), &ok2) == RR_ERR_CORRUPT);

	/* GROUP_INFO carries the transfer flag. */
	static uint8_t gb[RR_NET_GROUP_INFO_MAX];
	static rr_net_group_info_t g;
	static rr_net_group_info_t g2;

	g.count = 2;
	g.flags = RR_NET_GROUP_HOSTED | RR_NET_GROUP_TRANSFER;
	snprintf(g.name, sizeof(g.name), "default");
	CHECK(rr_net_group_info_encode(&g, gb, &len) == RR_OK);
	CHECK(rr_net_group_info_decode(gb, len, &g2) == RR_OK && g2.flags == g.flags);
	return 0;
}

static int test_member_frames(void)
{
	uint8_t b[RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX + 1];
	rr_net_member_add_t m = {.request_id = 7,
	                         .port = 7443,
	                         .flags = RR_NET_MEMBER_READ_ONLY,
	                         .host = "node4.example.org"};
	rr_net_member_add_t m2;
	size_t len = 0;

	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_OK);
	CHECK(len == RR_NET_MEMBER_ADD_FIXED + strlen(m.host));
	CHECK(rr_net_member_add_decode(b, len, &m2) == RR_OK);
	CHECK(m2.request_id == 7 && m2.port == 7443 && m2.flags == RR_NET_MEMBER_READ_ONLY &&
	      strcmp(m2.host, m.host) == 0);

	for (size_t n = 0; n < len; n++) {
		CHECK(rr_net_member_add_decode(b, n, &m2) == RR_ERR_CORRUPT);
	}

	b[len] = 0;
	CHECK(rr_net_member_add_decode(b, len + 1, &m2) == RR_ERR_CORRUPT);

	/* A bad flag bit, port 0, an empty host, a bad character, a host that is too long. */
	uint8_t c[sizeof(b)];

	memcpy(c, b, len);
	c[6] = 2;
	CHECK(rr_net_member_add_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	rr_put_le16(c + 4, 0);
	CHECK(rr_net_member_add_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[RR_NET_MEMBER_ADD_FIXED] = ' ';
	CHECK(rr_net_member_add_decode(c, len, &m2) == RR_ERR_CORRUPT);
	memcpy(c, b, len);
	c[RR_NET_MEMBER_ADD_FIXED] = '[';
	CHECK(rr_net_member_add_decode(c, len, &m2) == RR_ERR_CORRUPT);
	c[7] = 0;
	CHECK(rr_net_member_add_decode(c, RR_NET_MEMBER_ADD_FIXED, &m2) == RR_ERR_CORRUPT);
	memset(c, 0, sizeof(c));
	memcpy(c, b, RR_NET_MEMBER_ADD_FIXED);
	c[7] = RR_NET_HOST_MAX + 1u;
	memset(c + RR_NET_MEMBER_ADD_FIXED, 'h', RR_NET_HOST_MAX + 1u);
	CHECK(rr_net_member_add_decode(c, RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX + 1u, &m2) ==
	      RR_ERR_CORRUPT);

	m.flags = 2;
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_ERR_INVALID);
	m.flags = 0;
	m.port = 0;
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_ERR_INVALID);
	m.port = 1;
	m.host[0] = '\0';
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_ERR_INVALID);
	snprintf(m.host, sizeof(m.host), "bad host");
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_ERR_INVALID);
	snprintf(m.host, sizeof(m.host), "[::1]");
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_ERR_INVALID);
	snprintf(m.host, sizeof(m.host), "::1");
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_OK);
	memset(m.host, 'a', RR_NET_HOST_MAX);
	m.host[RR_NET_HOST_MAX] = '\0';
	CHECK(rr_net_member_add_encode(&m, b, &len) == RR_OK &&
	      len == RR_NET_MEMBER_ADD_FIXED + RR_NET_HOST_MAX);

	uint8_t d[RR_NET_MEMBER_CHANGE_FIXED + RR_NET_HOST_MAX + 1];
	rr_net_member_change_t ch = {.request_id = 9, .port = 7444, .host = "node5.example.org"};
	rr_net_member_change_t ch2;
	size_t dlen = 0;

	CHECK(rr_net_member_change_encode(&ch, d, &dlen) == RR_OK);
	CHECK(dlen == RR_NET_MEMBER_CHANGE_FIXED + strlen(ch.host));
	CHECK(rr_net_member_change_decode(d, dlen, &ch2) == RR_OK && ch2.request_id == 9 &&
	      ch2.port == 7444 && strcmp(ch2.host, ch.host) == 0);

	for (size_t n = 0; n < dlen; n++) {
		CHECK(rr_net_member_change_decode(d, n, &ch2) == RR_ERR_CORRUPT);
	}

	d[dlen] = 0;
	CHECK(rr_net_member_change_decode(d, dlen + 1, &ch2) == RR_ERR_CORRUPT);
	memcpy(c, d, dlen);
	rr_put_le16(c + 4, 0);
	CHECK(rr_net_member_change_decode(c, dlen, &ch2) == RR_ERR_CORRUPT);
	memcpy(c, d, dlen);
	c[RR_NET_MEMBER_CHANGE_FIXED] = '/';
	CHECK(rr_net_member_change_decode(c, dlen, &ch2) == RR_ERR_CORRUPT);
	ch.port = 0;
	CHECK(rr_net_member_change_encode(&ch, d, &dlen) == RR_ERR_INVALID);
	ch.port = 1;
	ch.host[0] = '\0';
	CHECK(rr_net_member_change_encode(&ch, d, &dlen) == RR_ERR_INVALID);

	uint8_t o[RR_NET_MEMBER_OK_BYTES];
	uint32_t rid = 0;
	int32_t node = 0;

	rr_net_member_ok_encode(11, 1819152922, o);
	CHECK(rr_net_member_ok_decode(o, sizeof(o), &rid, &node) == RR_OK && rid == 11 &&
	      node == 1819152922);
	CHECK(rr_net_member_ok_decode(o, sizeof(o) + 1, &rid, &node) == RR_ERR_CORRUPT);
	CHECK(rr_net_member_ok_decode(o, sizeof(o) - 1, &rid, &node) == RR_ERR_CORRUPT);
	rr_put_le32(o + 4, 0);
	CHECK(rr_net_member_ok_decode(o, sizeof(o), &rid, &node) == RR_ERR_CORRUPT);
	rr_put_le32(o + 4, 0x80000000u);
	CHECK(rr_net_member_ok_decode(o, sizeof(o), &rid, &node) == RR_ERR_CORRUPT);
	return 0;
}

static uint8_t big[RR_NET_SNAPSHOT_CHUNK_MAX + 256];

static int test_snapshot_msgs(void)
{
	static uint8_t chunk[RR_NET_SNAPSHOT_CHUNK_MAX];
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t size = 0;
	size_t len = 0;

	for (size_t i = 0; i < sizeof(chunk); i++) {
		chunk[i] = (uint8_t) (i * 31u);
	}

	m.type = RR_CONSENSUS_SNAPSHOT_REQ;
	m.term = 9;
	m.leader_id = 2;
	m.msg_id = 41;
	m.snapshot_index = 1000;
	m.snapshot_term = 8;
	m.chunk_offset = 3u * RR_NET_SNAPSHOT_CHUNK_MAX;
	m.chunk = chunk;
	m.chunk_len = 100;
	m.last_chunk = 1;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.type == m.type && d.msg.term == 9 && d.msg.leader_id == 2 && d.msg.msg_id == 41);
	CHECK(d.msg.snapshot_index == 1000 && d.msg.snapshot_term == 8);
	CHECK(d.msg.chunk_offset == m.chunk_offset && d.msg.last_chunk == 1);
	CHECK(d.msg.chunk_len == 100 && memcmp(d.msg.chunk, chunk, 100) == 0);
	rr_net_decoded_release(&d);

	/* The largest chunk, and an empty one. */
	m.chunk_len = RR_NET_SNAPSHOT_CHUNK_MAX;
	m.last_chunk = 0;
	CHECK(rr_net_msg_size(&m, &size) == RR_OK && size <= sizeof(big));
	CHECK(rr_net_msg_encode(&m, big, size, &len) == RR_OK && len == size);
	CHECK(rr_net_msg_decode(big, len, &d) == RR_OK && d.msg.chunk_len == RR_NET_SNAPSHOT_CHUNK_MAX);
	CHECK(memcmp(d.msg.chunk, chunk, sizeof(chunk)) == 0 && d.msg.last_chunk == 0);
	rr_net_decoded_release(&d);

	/* One byte more than the limit, with the body to match, is refused. */
	big[len] = 0;
	rr_put_le32(big + 46, RR_NET_SNAPSHOT_CHUNK_MAX + 1u);
	CHECK(rr_net_msg_decode(big, len + 1, &d) == RR_ERR_CORRUPT);

	m.chunk_len = 0;
	m.chunk = NULL;
	CHECK(round_trip(&m, &d) == 0 && d.msg.chunk_len == 0);
	rr_net_decoded_release(&d);

	memset(&m, 0, sizeof(m));
	m.type = RR_CONSENSUS_SNAPSHOT_RESP;
	m.term = 9;
	m.msg_id = 41;
	m.snapshot_index = 1000;
	m.chunk_offset = 5u * RR_NET_SNAPSHOT_CHUNK_MAX;
	m.success = 1;
	m.last_chunk = 1;
	CHECK(round_trip(&m, &d) == 0);
	CHECK(d.msg.term == 9 && d.msg.msg_id == 41 && d.msg.snapshot_index == 1000);
	CHECK(d.msg.chunk_offset == m.chunk_offset && d.msg.success == 1 && d.msg.last_chunk == 1);
	rr_net_decoded_release(&d);
	return 0;
}

/* A chunk above the limit, a missing chunk, a lying length, a cut and a bad flag are all refused.
 */
static int test_snapshot_rejects(void)
{
	static uint8_t chunk[16] = {1, 2, 3};
	rr_consensus_msg_t m = {0};
	rr_net_decoded_t d;
	size_t size = 0;
	size_t len = 0;

	m.type = RR_CONSENSUS_SNAPSHOT_REQ;
	m.leader_id = 1;
	m.chunk = chunk;
	m.chunk_len = RR_NET_SNAPSHOT_CHUNK_MAX + 1u;
	CHECK(rr_net_msg_size(&m, &size) == RR_ERR_INVALID);
	m.chunk_len = 4;
	m.chunk = NULL;
	CHECK(rr_net_msg_size(&m, &size) == RR_ERR_INVALID);
	m.chunk = chunk;
	m.leader_id = -1;
	CHECK(rr_net_msg_size(&m, &size) == RR_ERR_INVALID);
	m.leader_id = 1;
	m.chunk_len = 16;
	CHECK(rr_net_msg_size(&m, &size) == RR_OK && size == 50u + 16u);
	CHECK(rr_net_msg_encode(&m, buf, size, &len) == RR_OK && len == size);

	/* The length field is at 46: it says more than the body holds, or more than the limit. */
	rr_put_le32(buf + 46, 17);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 46, RR_NET_SNAPSHOT_CHUNK_MAX + 1u);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 46, 15);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	rr_put_le32(buf + 46, 16);
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_OK);
	rr_net_decoded_release(&d);

	buf[45] = 2;
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	buf[45] = 1;

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_net_msg_decode(buf, cut, &d) == RR_ERR_CORRUPT);
	}

	m.type = RR_CONSENSUS_SNAPSHOT_RESP;
	m.success = 1;
	CHECK(rr_net_msg_size(&m, &size) == RR_OK && size == 35u);
	CHECK(rr_net_msg_encode(&m, buf, size, &len) == RR_OK);

	for (size_t cut = 0; cut < len; cut++) {
		CHECK(rr_net_msg_decode(buf, cut, &d) == RR_ERR_CORRUPT);
	}

	buf[len] = 0;
	CHECK(rr_net_msg_decode(buf, len + 1, &d) == RR_ERR_CORRUPT);
	buf[33] = 2;
	CHECK(rr_net_msg_decode(buf, len, &d) == RR_ERR_CORRUPT);
	return 0;
}

/* Two rows: a voter and a read-only learner. */
static void members_two(rr_net_members_t *m)
{
	memset(m, 0, sizeof(*m));
	m->token = 0x0102030405060708u;
	m->applied = 77;
	m->count = 2;
	m->rows[0].id = 7;
	m->rows[0].port = 7443;
	m->rows[0].flags = RR_NET_MEMBERS_VOTER;
	snprintf(m->rows[0].host, sizeof(m->rows[0].host), "n7.example");
	m->rows[1].id = 9;
	m->rows[1].port = 9443;
	m->rows[1].flags = RR_NET_MEMBERS_READ_ONLY;
	snprintf(m->rows[1].host, sizeof(m->rows[1].host), "[::1]");
}

/* Decode the first n bytes of body from a buffer of exactly n bytes: want is the status wanted. */
static int members_exact(const uint8_t *body, size_t n, rr_status_t want)
{
	static rr_net_members_t out;
	uint8_t *exact = rr_alloc(RR_MEM_NET, n > 0 ? n : 1);

	CHECK(exact != NULL);
	memcpy(exact, body, n);

	rr_status_t st = rr_net_members_decode(exact, n, &out);

	rr_free(exact);
	CHECK(st == want);
	return 0;
}

/* Decode body with byte at changed to v: RR_ERR_CORRUPT is wanted. */
static int members_poke(const uint8_t *body, size_t len, size_t at, uint8_t v)
{
	static uint8_t copy[RR_NET_MEMBERS_BODY_MAX];
	static rr_net_members_t out;

	memcpy(copy, body, len);
	copy[at] = v;
	CHECK(rr_net_members_decode(copy, len, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_members_frames(void)
{
	static rr_net_members_t m;
	static rr_net_members_t out;
	static uint8_t body[RR_NET_MEMBERS_BODY_MAX + 1u];
	uint8_t ask[RR_NET_MEMBERS_ASK_BYTES];
	uint64_t token = 0;
	size_t len = 0;

	rr_net_members_ask_encode(42, ask);
	CHECK(rr_net_members_ask_decode(ask, sizeof(ask), &token) == RR_OK && token == 42);
	CHECK(rr_net_members_ask_decode(ask, sizeof(ask) - 1u, &token) == RR_ERR_CORRUPT);
	CHECK(rr_net_members_ask_decode(ask, sizeof(ask) + 1u, &token) == RR_ERR_CORRUPT);

	members_two(&m);
	CHECK(rr_net_members_encode(&m, body, &len) == RR_OK);
	CHECK(len == RR_NET_MEMBERS_FIXED + 2u * RR_NET_MEMBERS_ROW_FIXED + 10u + 5u);
	CHECK(rr_net_members_decode(body, len, &out) == RR_OK);
	CHECK(out.token == m.token && out.applied == 77 && out.count == 2);
	CHECK(out.rows[0].id == 7 && out.rows[0].port == 7443 &&
	      out.rows[0].flags == RR_NET_MEMBERS_VOTER && strcmp(out.rows[0].host, "n7.example") == 0);
	CHECK(out.rows[1].id == 9 && out.rows[1].port == 9443 &&
	      out.rows[1].flags == RR_NET_MEMBERS_READ_ONLY && strcmp(out.rows[1].host, "[::1]") == 0);

	/* Every shorter body and one byte more are refused. */
	for (size_t n = 0; n < len; n++) {
		CHECK(members_exact(body, n, RR_ERR_CORRUPT) == 0);
	}

	body[len] = 0;
	CHECK(rr_net_members_decode(body, len + 1u, &out) == RR_ERR_CORRUPT);

	/* Each field out of its range. Row 0 starts at RR_NET_MEMBERS_FIXED. */
	const size_t r0 = RR_NET_MEMBERS_FIXED;
	const size_t r1 = r0 + RR_NET_MEMBERS_ROW_FIXED + 10u;

	CHECK(members_poke(body, len, 16, 0) == 0);
	CHECK(members_poke(body, len, 16, RR_NET_MEMBERS_MAX + 1u) == 0);
	CHECK(members_poke(body, len, r0 + 3, 0x80) == 0);
	CHECK(members_poke(body, len, r1, 7) == 0);
	CHECK(members_poke(body, len, r0 + 6, RR_NET_MEMBERS_VOTER | RR_NET_MEMBERS_READ_ONLY) == 0);
	CHECK(members_poke(body, len, r0 + 6, 4) == 0);
	CHECK(members_poke(body, len, r0 + RR_NET_MEMBERS_ROW_FIXED, '/') == 0);
	CHECK(members_poke(body, len, r0 + RR_NET_MEMBERS_ROW_FIXED, 0) == 0);
	CHECK(members_poke(body, len, r0 + 7, 0) == 0);
	CHECK(members_poke(body, len, r0 + 7, RR_NET_HOST_MAX + 1u) == 0);

	rr_put_le16(body + r0 + 4, 0);
	CHECK(rr_net_members_decode(body, len, &out) == RR_ERR_CORRUPT);

	/* A count of 0 with nothing after it. */
	memset(body, 0, RR_NET_MEMBERS_FIXED);
	CHECK(members_exact(body, RR_NET_MEMBERS_FIXED, RR_ERR_CORRUPT) == 0);

	/* One row with a host of RR_NET_HOST_MAX bytes, then one byte more. */
	for (size_t hn = RR_NET_HOST_MAX; hn <= RR_NET_HOST_MAX + 2u && hn <= 255u; hn++) {
		memset(body, 0, sizeof(body));
		body[16] = 1;
		rr_put_le32(body + r0, 1);
		rr_put_le16(body + r0 + 4, 1);
		body[r0 + 7] = (uint8_t) hn;
		memset(body + r0 + RR_NET_MEMBERS_ROW_FIXED, 'h', hn);
		CHECK(members_exact(body, r0 + RR_NET_MEMBERS_ROW_FIXED + hn,
		                    hn == RR_NET_HOST_MAX ? RR_OK : RR_ERR_CORRUPT) == 0);
	}

	/* The encoder refuses what the decoder refuses. */
	m.count = 0;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	m.count = RR_NET_MEMBERS_MAX + 1u;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	members_two(&m);
	m.rows[1].id = 7;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	members_two(&m);
	m.rows[0].id = -1;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	members_two(&m);
	m.rows[0].port = 0;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	members_two(&m);
	m.rows[0].host[0] = '\0';
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);
	members_two(&m);
	m.rows[0].flags = RR_NET_MEMBERS_VOTER | RR_NET_MEMBERS_READ_ONLY;
	CHECK(rr_net_members_encode(&m, body, &len) == RR_ERR_INVALID);

	/* The largest answer: 16 members with the longest host fills RR_NET_MEMBERS_BODY_MAX. */
	memset(&m, 0, sizeof(m));
	m.count = RR_NET_MEMBERS_MAX;

	for (uint8_t i = 0; i < RR_NET_MEMBERS_MAX; i++) {
		m.rows[i].id = i;
		m.rows[i].port = 1;
		memset(m.rows[i].host, 'h', RR_NET_HOST_MAX);
	}

	CHECK(rr_net_members_encode(&m, body, &len) == RR_OK && len == RR_NET_MEMBERS_BODY_MAX);
	CHECK(rr_net_members_decode(body, len, &out) == RR_OK && out.count == RR_NET_MEMBERS_MAX);
	CHECK(strlen(out.rows[15].host) == RR_NET_HOST_MAX && out.rows[15].id == 15);

	/* A 17th row is refused: there is room for RR_NET_MEMBERS_MAX only. */
	static uint8_t over[RR_NET_MEMBERS_BODY_MAX + RR_NET_MEMBERS_ROW_FIXED + 1u];

	memcpy(over, body, len);
	over[16] = RR_NET_MEMBERS_MAX + 1u;
	rr_put_le32(over + len, 99);
	rr_put_le16(over + len + 4, 1);
	over[len + 6] = 0;
	over[len + 7] = 1;
	over[len + RR_NET_MEMBERS_ROW_FIXED] = 'h';
	CHECK(members_exact(over, sizeof(over), RR_ERR_CORRUPT) == 0);
	return 0;
}

int main(void)
{
	if (test_settings_frames() != 0 || test_setting_set_frames() != 0 || test_found_frames() != 0 ||
	    test_member_frames() != 0 || test_sample_frames() != 0 || test_topic_list_frames() != 0 ||
	    test_topic_drop_frames() != 0 || test_topic_alter_frames() != 0 || test_ext_frames() != 0 ||
	    test_ext_command() != 0 || test_ext_rejected() != 0 || test_health_frames() != 0 ||
	    test_node_health_decode_rules() != 0 || test_node_health_encode_rules() != 0 ||
	    test_node_health_affected_encode() != 0 || test_node_health_affected_decode() != 0 ||
	    test_node_list_frames() != 0 || test_group_frames() != 0 || test_ext_loaded() != 0 ||
	    test_client_frames() != 0 || test_hello_deprecation() != 0 || test_publish_frames() != 0 ||
	    test_consume_frames() != 0 || test_vote() != 0 || test_append() != 0 ||
	    test_snapshot_msgs() != 0 || test_snapshot_rejects() != 0 || test_timeout_now() != 0 ||
	    test_leader_frames() != 0 || test_truncation() != 0 || test_malformed() != 0 ||
	    test_entry_length_lies() != 0 || test_encode_rejects() != 0 || test_frame() != 0 ||
	    test_fragment_frame() != 0 || test_hello() != 0 || test_frame_group() != 0 ||
	    test_members_frames() != 0) {
		return 1;
	}

	puts("net_codec: ok");
	return 0;
}
