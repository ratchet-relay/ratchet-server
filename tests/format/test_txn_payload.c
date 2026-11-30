#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/txn_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void make_msg(rr_txn_msg_t *m, uint32_t topic, uint8_t id, const char *key, const char *val)
{
	memset(m, 0, sizeof(*m));
	m->topic_id = topic;
	m->rec.payload_tag = 9;
	memset(m->rec.idem_key, id, RR_IDEM_KEY_BYTES);
	m->rec.key = (const uint8_t *) key;
	m->rec.key_len = (uint32_t) strlen(key);
	m->rec.value = (const uint8_t *) val;
	m->rec.value_len = (uint32_t) strlen(val);
}

static int test_roundtrip(void)
{
	rr_txn_msg_t msgs[2];
	uint8_t buf[512];
	size_t len;

	make_msg(&msgs[0], 3, 1, "k1", "value one");
	make_msg(&msgs[1], 4, 2, "", "v2");

	rr_txn_payload_t p = {0x1122334455667788ull, 42, 1700000000123456ull, msgs, 2};

	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);

	size_t size;

	CHECK(rr_txn_payload_size(&p, &size) == RR_OK && size == len);
	CHECK(buf[0] == RR_TXN_PAYLOAD_VERSION && rr_get_le32(buf + 4) == 2);

	rr_txn_reader_t r;
	rr_txn_msg_t out;

	CHECK(rr_txn_reader_open(buf, len, &r) == RR_OK);
	CHECK(r.producer_id == p.producer_id && r.txn_seq == 42 && r.msg_count == 2);
	CHECK(r.commit_ts_us == p.commit_ts_us);
	CHECK(rr_txn_reader_next(&r, &out) == RR_OK);
	CHECK(out.topic_id == 3 && out.rec.payload_tag == 9 && out.rec.key_len == 2);
	CHECK(out.rec.value_len == 9 && memcmp(out.rec.value, "value one", 9) == 0);
	CHECK(out.rec.idem_key[0] == 1 && out.rec.idem_key[15] == 1);
	CHECK(rr_txn_reader_next(&r, &out) == RR_OK);
	CHECK(out.topic_id == 4 && out.rec.key_len == 0 && out.rec.value_len == 2);
	CHECK(rr_txn_reader_finish(&r) == RR_OK);
	CHECK(rr_txn_reader_next(&r, &out) == RR_ERR_CORRUPT);
	return 0;
}

static int test_decision_entry(void)
{
	uint8_t buf[RR_TXN_PAYLOAD_FIXED_BYTES];
	size_t len;
	rr_txn_payload_t p = {7, 8, 9, NULL, 0};
	rr_txn_reader_t r;

	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len == RR_TXN_PAYLOAD_FIXED_BYTES);
	CHECK(rr_txn_reader_open(buf, len, &r) == RR_OK && r.msg_count == 0);
	CHECK(rr_txn_reader_finish(&r) == RR_OK);
	return 0;
}

static int test_encode_rejects(void)
{
	rr_txn_msg_t m;
	uint8_t buf[256];
	size_t len;

	make_msg(&m, 1, 1, "k", "v");

	rr_txn_payload_t p = {1, 1, 1, &m, 1};

	CHECK(rr_txn_payload_encode(&p, buf, 10, &len) == RR_ERR_INVALID);

	m.rec.seq_delta = 1;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_ERR_INVALID);

	p.msgs = NULL;
	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	return 0;
}

static int test_decode_rejects(void)
{
	rr_txn_msg_t m;
	uint8_t buf[256];
	size_t len;
	rr_txn_reader_t r;
	rr_txn_msg_t out;

	make_msg(&m, 1, 1, "k", "v");

	rr_txn_payload_t p = {1, 1, 1, &m, 1};

	CHECK(rr_txn_payload_encode(&p, buf, sizeof(buf), &len) == RR_OK);

	for (size_t cut = 0; cut < len; cut++) {
		int ok = rr_txn_reader_open(buf, cut, &r) == RR_OK &&
		         rr_txn_reader_next(&r, &out) == RR_OK && rr_txn_reader_finish(&r) == RR_OK;

		CHECK(!ok);
	}

	uint8_t bad[256];

	memcpy(bad, buf, len);
	bad[0] = 2;
	CHECK(rr_txn_reader_open(bad, len, &r) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[1] = 1;
	CHECK(rr_txn_reader_open(bad, len, &r) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	rr_put_le32(bad + 4, 0xFFFFFFFFu);
	CHECK(rr_txn_reader_open(bad, len, &r) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	bad[RR_TXN_PAYLOAD_FIXED_BYTES + RR_TXN_MSG_PREFIX_BYTES + 4] = 1;
	CHECK(rr_txn_reader_open(bad, len, &r) == RR_OK);
	CHECK(rr_txn_reader_next(&r, &out) == RR_ERR_CORRUPT);

	memcpy(bad, buf, len);
	CHECK(rr_txn_reader_open(bad, len, &r) == RR_OK);
	r.msg_count = 0;
	CHECK(rr_txn_reader_finish(&r) == RR_ERR_CORRUPT);
	return 0;
}

static int test_flags(void)
{
	uint8_t buf[RR_TXN_DECISION_BYTES];
	uint8_t bad[RR_TXN_DECISION_BYTES + 8];
	uint8_t head[64];
	rr_txn_reader_t r;
	const uint8_t who[] = "spiffe://org/a";
	size_t n;

	rr_txn_decision_encode(buf, 7, 8, 9, 1234);
	CHECK(rr_txn_reader_open(buf, sizeof(buf), &r) == RR_OK);
	CHECK(r.decision == 1 && r.prepare_index == 1234 && r.msg_count == 0);
	CHECK(r.producer_id == 7 && r.txn_seq == 8 && r.commit_ts_us == 9 && r.principal == NULL);
	CHECK(rr_txn_reader_finish(&r) == RR_OK);

	/* A decision is exactly 40 bytes with no messages. */
	memset(bad, 0, sizeof(bad));
	memcpy(bad, buf, sizeof(buf));
	CHECK(rr_txn_reader_open(bad, sizeof(buf) + 8, &r) == RR_ERR_CORRUPT);
	CHECK(rr_txn_reader_open(bad, RR_TXN_PAYLOAD_FIXED_BYTES, &r) == RR_ERR_CORRUPT);
	memcpy(bad, buf, sizeof(buf));
	rr_put_le32(bad + 4, 1);
	CHECK(rr_txn_reader_open(bad, sizeof(buf), &r) == RR_ERR_CORRUPT);
	memcpy(bad, buf, sizeof(buf));
	bad[1] = RR_TXN_FLAG_DECISION | RR_TXN_FLAG_PRINCIPAL;
	CHECK(rr_txn_reader_open(bad, sizeof(buf), &r) == RR_ERR_CORRUPT);
	bad[1] = 4;
	CHECK(rr_txn_reader_open(bad, sizeof(buf), &r) == RR_ERR_CORRUPT);

	n = rr_txn_prepare_head_encode(head, 0, 1, 2, 3, who, sizeof(who) - 1);
	CHECK(n == RR_TXN_PAYLOAD_FIXED_BYTES + 2 + sizeof(who) - 1);
	CHECK(rr_txn_reader_open(head, n, &r) == RR_OK);
	CHECK(r.decision == 0 && r.principal_len == sizeof(who) - 1);
	CHECK(memcmp(r.principal, who, r.principal_len) == 0);
	CHECK(rr_txn_reader_finish(&r) == RR_OK);

	/* The principal must fit in the payload, and it is not empty. */
	CHECK(rr_txn_reader_open(head, n - 1, &r) == RR_ERR_CORRUPT);
	CHECK(rr_txn_prepare_head_encode(head, 0, 1, 2, 3, who, 0) == 0);
	memcpy(bad, head, RR_TXN_PAYLOAD_FIXED_BYTES + 2);
	rr_put_le16(bad + RR_TXN_PAYLOAD_FIXED_BYTES, 0);
	CHECK(rr_txn_reader_open(bad, RR_TXN_PAYLOAD_FIXED_BYTES + 2, &r) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_roundtrip() != 0 || test_decision_entry() != 0 || test_encode_rejects() != 0 ||
	    test_decode_rejects() != 0 || test_flags() != 0) {
		return 1;
	}

	puts("txn_payload ok");
	return 0;
}
