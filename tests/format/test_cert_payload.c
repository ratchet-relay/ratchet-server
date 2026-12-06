#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/format/txlog_entry.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static uint8_t buf[RR_CERT_SEEN_MAX_BYTES + 64u];
static char long_name[RR_CERT_NAME_MAX + 2];

static rr_cert_row_t row(uint8_t kind, uint8_t fp0, const char *name)
{
	rr_cert_row_t r;

	memset(&r, 0, sizeof(r));
	r.kind = kind;
	r.name = name;
	r.name_len = (uint16_t) strlen(name);
	r.last_day = 20427;
	r.not_before = -86400;
	r.not_after = 1893456000;
	r.fp[0] = fp0;
	r.fp[31] = 0xA5;
	r.issuer[0] = 0x77;
	return r;
}

static rr_cert_del_t del(uint8_t kind, uint8_t fp0)
{
	rr_cert_del_t d;

	memset(&d, 0, sizeof(d));
	d.kind = kind;
	d.fp[0] = fp0;
	d.fp[31] = 0xA5;
	return d;
}

static int test_row_layout(void)
{
	rr_cert_row_t r = row(RR_CERT_KIND_LEAF, 9, "spiffe://a/b");
	uint8_t out[RR_CERT_ROW_MAX];
	rr_cert_row_t back;
	size_t used = 0;

	CHECK(rr_cert_row_valid(&r));
	CHECK(rr_cert_row_size(&r) == RR_CERT_ROW_FIXED + 12u);
	rr_cert_row_encode(&r, out);
	CHECK(out[0] == 1 && out[1] == 0 && rr_get_le16(out + 2) == 12);
	CHECK(rr_get_le32(out + 4) == 20427);
	CHECK(rr_get_le64(out + 8) == (uint64_t) (int64_t) -86400);
	CHECK(rr_get_le64(out + 16) == 1893456000u);
	CHECK(out[24] == 9 && out[55] == 0xA5 && out[56] == 0x77);
	CHECK(memcmp(out + 88, "spiffe://a/b", 12) == 0);

	CHECK(rr_cert_row_decode(out, sizeof(out), &back, &used) == RR_OK);
	CHECK(used == 100 && back.not_before == -86400 && back.last_day == 20427);
	CHECK(back.name == (const char *) out + 88 && back.name_len == 12);
	CHECK(memcmp(back.fp, r.fp, RR_CERT_FP_BYTES) == 0);
	CHECK(memcmp(back.issuer, r.issuer, RR_CERT_FP_BYTES) == 0);
	CHECK(rr_cert_row_decode(out, used - 1, &back, &used) == RR_ERR_CORRUPT);
	CHECK(rr_cert_row_decode(out, RR_CERT_ROW_FIXED - 1, &back, &used) == RR_ERR_CORRUPT);
	return 0;
}

static int test_row_rules(void)
{
	rr_cert_row_t r = row(RR_CERT_KIND_LEAF, 1, "spiffe://a");

	r.kind = 0;
	CHECK(!rr_cert_row_valid(&r));
	r.kind = 3;
	CHECK(!rr_cert_row_valid(&r));
	r.kind = RR_CERT_KIND_LEAF;
	r.flags = RR_CERT_FLAG_NAME_CUT;
	CHECK(!rr_cert_row_valid(&r));
	r.flags = 0;
	r.not_after = r.not_before - 1;
	CHECK(!rr_cert_row_valid(&r));
	r.not_after = r.not_before;
	CHECK(rr_cert_row_valid(&r));

	r.name = "spiffe://a b";
	r.name_len = 12;
	CHECK(!rr_cert_row_valid(&r));
	r.kind = RR_CERT_KIND_CA;
	CHECK(rr_cert_row_valid(&r));
	r.flags = RR_CERT_FLAG_NAME_CUT;
	CHECK(rr_cert_row_valid(&r));
	r.flags = 2;
	CHECK(!rr_cert_row_valid(&r));
	r.flags = 0;
	r.name = "CN=\x7F";
	r.name_len = 4;
	CHECK(!rr_cert_row_valid(&r));
	r.name = "CN=\x1F";
	CHECK(!rr_cert_row_valid(&r));

	r.name_len = 0;
	CHECK(!rr_cert_row_valid(&r));
	memset(long_name, 'x', sizeof(long_name) - 1);
	r.name = long_name;
	r.name_len = RR_CERT_NAME_MAX;
	CHECK(rr_cert_row_valid(&r));
	r.name_len = RR_CERT_NAME_MAX + 1;
	CHECK(!rr_cert_row_valid(&r));
	return 0;
}

static int test_seen_round_trip(void)
{
	rr_cert_row_t puts[3] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://a"),
	                         row(RR_CERT_KIND_LEAF, 2, "spiffe://b"),
	                         row(RR_CERT_KIND_CA, 1, "CN=Issuing CA,O=Example")};
	rr_cert_del_t dels[2] = {del(RR_CERT_KIND_LEAF, 3), del(RR_CERT_KIND_CA, 0)};
	rr_cert_seen_t s = {puts, 3, dels, 2};
	rr_cert_seen_view_t v;
	size_t len = 0;

	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len == 8u + 98u + 98u + 111u + 72u);
	CHECK(buf[0] == 1 && buf[1] == 0 && rr_get_le16(buf + 2) == 3 && rr_get_le16(buf + 4) == 2);
	CHECK(rr_get_le16(buf + 6) == 0);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK);
	CHECK(v.put_count == 3 && v.del_count == 2);

	size_t pos = 0;
	rr_cert_row_t r;

	for (size_t i = 0; i < 3; i++) {
		CHECK(rr_cert_seen_next_put(&v, &pos, &r));
		CHECK(r.kind == puts[i].kind && r.name_len == puts[i].name_len);
		CHECK(memcmp(r.name, puts[i].name, r.name_len) == 0 && r.fp[0] == puts[i].fp[0]);
	}

	CHECK(!rr_cert_seen_next_put(&v, &pos, &r));

	rr_cert_del_t d;

	rr_cert_seen_del(&v, 1, &d);
	CHECK(d.kind == RR_CERT_KIND_CA && d.fp[0] == 0 && d.fp[31] == 0xA5);

	s.put_count = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK && len == 8u + 72u);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK && v.put_count == 0);
	pos = 0;
	CHECK(!rr_cert_seen_next_put(&v, &pos, &r));

	s.put_count = 3;
	s.del_count = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK && v.del_count == 0);
	return 0;
}

static int test_seen_encode_refused(void)
{
	rr_cert_row_t puts[2] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://a"),
	                         row(RR_CERT_KIND_LEAF, 2, "spiffe://b")};
	rr_cert_del_t dels[2] = {del(RR_CERT_KIND_LEAF, 2), del(RR_CERT_KIND_LEAF, 5)};
	rr_cert_seen_t s = {puts, 2, NULL, 0};
	size_t len = 0;

	CHECK(rr_cert_seen_encode(&s, buf, 8u + 196u, &len) == RR_OK);
	CHECK(rr_cert_seen_encode(&s, buf, 8u + 195u, &len) == RR_ERR_INVALID);

	s.put_count = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);

	s.put_count = 2;
	puts[1].fp[0] = 1;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	puts[1].fp[0] = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	puts[1].fp[0] = 2;
	puts[1].kind = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	puts[1].kind = RR_CERT_KIND_LEAF;

	s.dels = dels;
	s.del_count = 2;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	dels[0].fp[0] = 3;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK);
	dels[1].fp[0] = 3;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	dels[1].fp[0] = 5;
	dels[1].kind = 0;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	return 0;
}

/* A payload at the byte limit encodes and decodes; one byte more does not encode. */
static int test_seen_size_limit(void)
{
	static rr_cert_row_t puts[24];
	size_t len = 0;

	memset(long_name, 'n', sizeof(long_name) - 1);

	for (size_t i = 0; i < 24; i++) {
		puts[i] = row(RR_CERT_KIND_LEAF, (uint8_t) i, long_name);
		puts[i].name_len = RR_CERT_NAME_MAX;
	}

	size_t used = RR_CERT_SEEN_FIXED + 22u * RR_CERT_ROW_MAX;
	size_t left = RR_CERT_SEEN_MAX_BYTES - used - 2u * RR_CERT_ROW_FIXED;

	puts[22].name_len = (uint16_t) (left / 2u);
	puts[23].name_len = (uint16_t) (left - left / 2u);

	rr_cert_seen_t s = {puts, 24, NULL, 0};
	rr_cert_seen_view_t v;

	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len == RR_CERT_SEEN_MAX_BYTES);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK);

	/* One delete more passes the byte limit and nothing else. */
	rr_put_le16(buf + 4, 1);
	memset(buf + len, 0, RR_CERT_DELETE_BYTES);
	buf[len] = RR_CERT_KIND_CA;
	CHECK(rr_cert_seen_decode(buf, len + RR_CERT_DELETE_BYTES, &v) == RR_ERR_CORRUPT);

	puts[23].name_len++;
	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	return 0;
}

static int test_seen_decode_refused(void)
{
	rr_cert_row_t puts[2] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://a"),
	                         row(RR_CERT_KIND_LEAF, 4, "spiffe://b")};
	rr_cert_del_t dels[2] = {del(RR_CERT_KIND_LEAF, 2), del(RR_CERT_KIND_LEAF, 3)};
	rr_cert_seen_t s = {puts, 2, dels, 2};
	rr_cert_seen_view_t v;
	size_t len = 0;

	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK);
	CHECK(rr_cert_seen_decode(buf, len - 1, &v) == RR_ERR_CORRUPT);
	CHECK(rr_cert_seen_decode(buf, RR_CERT_SEEN_FIXED - 1, &v) == RR_ERR_CORRUPT);
	CHECK(rr_cert_seen_decode(buf, RR_CERT_SEEN_MAX_BYTES + 1, &v) == RR_ERR_CORRUPT);

	size_t del0 = len - 2u * RR_CERT_DELETE_BYTES;
	static const size_t zero_bytes[] = {1, 6, 7};

	CHECK(buf[0] == 1);
	buf[0] = 2;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[0] = 1;

	for (size_t i = 0; i < sizeof(zero_bytes) / sizeof(zero_bytes[0]); i++) {
		buf[zero_bytes[i]] = 1;
		CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
		buf[zero_bytes[i]] = 0;
	}

	for (size_t k = 1; k < 4; k++) {
		buf[del0 + k] = 1;
		CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
		buf[del0 + k] = 0;
	}

	/* A delete count that does not match the bytes after the puts. */
	rr_put_le16(buf + 4, 1);
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	rr_put_le16(buf + 4, 2);

	/* A delete of kind 0; deletes out of order; a delete of a put key. */
	buf[del0] = 0;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[del0] = RR_CERT_KIND_LEAF;
	buf[del0 + 4] = 3;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[del0 + 4] = 4;
	buf[del0 + RR_CERT_DELETE_BYTES + 4] = 5;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[del0 + 4] = 2;
	buf[del0 + RR_CERT_DELETE_BYTES + 4] = 4;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[del0 + RR_CERT_DELETE_BYTES + 4] = 3;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_OK);

	/* Puts out of order, and a bad put row. */
	size_t put1 = RR_CERT_SEEN_FIXED + RR_CERT_ROW_FIXED + 10u;

	buf[put1 + 24] = 1;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[put1 + 24] = 4;
	buf[put1 + 1] = RR_CERT_FLAG_NAME_CUT;
	CHECK(rr_cert_seen_decode(buf, len, &v) == RR_ERR_CORRUPT);
	buf[put1 + 1] = 0;

	uint8_t empty[RR_CERT_SEEN_FIXED] = {RR_CERT_SEEN_VERSION};

	CHECK(rr_cert_seen_decode(empty, sizeof(empty), &v) == RR_ERR_CORRUPT);
	return 0;
}

/* Every single-byte change of a payload decodes or is refused; read back, it stays in bounds. */
static int test_seen_byte_flips(void)
{
	rr_cert_row_t puts[2] = {row(RR_CERT_KIND_LEAF, 1, "spiffe://a/b/c"),
	                         row(RR_CERT_KIND_CA, 1, "CN=Root,O=X")};
	rr_cert_del_t dels[1] = {del(RR_CERT_KIND_LEAF, 9)};
	rr_cert_seen_t s = {puts, 2, dels, 1};
	uint8_t copy[512];
	size_t len = 0;
	uint32_t seed = 12345u;

	CHECK(rr_cert_seen_encode(&s, buf, sizeof(buf), &len) == RR_OK && len <= sizeof(copy));

	for (size_t n = 0; n < 20000; n++) {
		memcpy(copy, buf, len);
		seed = seed * 1103515245u + 12345u;
		size_t at = (seed >> 8) % len;
		seed = seed * 1103515245u + 12345u;
		copy[at] = (uint8_t) (seed >> 16);
		seed = seed * 1103515245u + 12345u;
		size_t cut = (seed >> 8) % 4u == 0 ? (seed >> 12) % (len + 1u) : len;

		rr_cert_seen_view_t v;

		if (rr_cert_seen_decode(copy, cut, &v) != RR_OK) {
			continue;
		}

		size_t pos = 0;
		size_t puts_read = 0;
		rr_cert_row_t r;

		while (rr_cert_seen_next_put(&v, &pos, &r)) {
			CHECK(rr_cert_row_valid(&r) && r.name + r.name_len <= (const char *) copy + cut);
			puts_read++;
		}

		CHECK(puts_read == v.put_count);
		CHECK(v.dels + (size_t) v.del_count * RR_CERT_DELETE_BYTES == copy + cut);
	}

	return 0;
}

static int test_entry_kind(void)
{
	uint8_t body[RR_TXLOG_ENTRY_FIXED_BYTES] = {RR_TXLOG_CERT_SEEN};
	rr_txlog_entry_t e;

	CHECK(rr_txlog_entry_decode(body, sizeof(body), &e) == RR_OK);
	CHECK(e.kind == RR_TXLOG_CERT_SEEN && RR_TXLOG_CERT_SEEN == 19);
	body[0] = RR_TXLOG_CERT_SEEN + 1;
	CHECK(rr_txlog_entry_decode(body, sizeof(body), &e) == RR_ERR_CORRUPT);
	return 0;
}

int main(void)
{
	if (test_row_layout() != 0 || test_row_rules() != 0 || test_seen_round_trip() != 0 ||
	    test_seen_encode_refused() != 0 || test_seen_size_limit() != 0 ||
	    test_seen_decode_refused() != 0 || test_seen_byte_flips() != 0 || test_entry_kind() != 0) {
		return 1;
	}

	puts("cert_payload ok");
	return 0;
}
