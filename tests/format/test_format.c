/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/block.h"
#include "ratchet/format/file_header.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_endian(void)
{
	uint8_t b[8];

	rr_put_le32(b, 0x01020304u);
	CHECK(b[0] == 4 && b[1] == 3 && b[2] == 2 && b[3] == 1);
	CHECK(rr_get_le32(b) == 0x01020304u);
	rr_put_le64(b, 0x0102030405060708ull);
	CHECK(b[0] == 8 && b[7] == 1 && rr_get_le64(b) == 0x0102030405060708ull);
	rr_put_le16(b, 0xA1B2u);
	CHECK(b[0] == 0xB2 && b[1] == 0xA1 && rr_get_le16(b) == 0xA1B2u);
	return 0;
}

static int test_file_header(void)
{
	rr_file_header_t h;
	rr_file_header_t back;
	uint8_t raw[RR_FILE_HEADER_BYTES];

	memset(&h, 0, sizeof(h));
	h.type = RR_FILE_TYPE_SEGMENT;
	h.flags = RR_FILE_FLAG_ENCRYPTED;
	h.group_id = 7;
	h.file_id = 0xDEADBEEFu;
	h.base_offset = 0x1122334455667788ull;
	h.partition_map_version = 3;
	h.topic_id = 0x01020304u;

	for (size_t i = 0; i < sizeof(h.wrapped_dek); i++) {
		h.wrapped_dek[i] = (uint8_t) (i + 1);
	}

	rr_file_header_encode(&h, raw);
	CHECK(rr_file_header_decode(raw, &back) == RR_OK);
	CHECK(back.type == h.type && back.flags == h.flags && back.group_id == 7);
	CHECK(back.file_id == h.file_id && back.base_offset == h.base_offset);
	CHECK(back.partition_map_version == 3 && back.topic_id == 0x01020304u);
	CHECK(memcmp(back.wrapped_dek, h.wrapped_dek, sizeof(h.wrapped_dek)) == 0);

	for (size_t i = 0; i < sizeof(raw); i++) {
		uint8_t bad[RR_FILE_HEADER_BYTES];

		memcpy(bad, raw, sizeof(bad));
		bad[i] ^= 0x01;
		CHECK(rr_file_header_decode(bad, &back) != RR_OK);
	}

	/* Only a txlog file keeps a base term; any other type writes zero there. */
	h.base_term = 0x0102030405060708ull;
	rr_file_header_encode(&h, raw);
	CHECK(rr_file_header_decode(raw, &back) == RR_OK && back.base_term == 0);
	h.type = RR_FILE_TYPE_TXLOG;
	rr_file_header_encode(&h, raw);
	CHECK(rr_file_header_decode(raw, &back) == RR_OK && back.base_term == h.base_term);
	CHECK(raw[96] == 0x08 && raw[103] == 0x01);

	return 0;
}

static int test_hdrblock(void)
{
	uint8_t buf[RR_HDRBLOCK_MAX_BYTES + 64];
	uint8_t val[RR_HDR_VALUE_MAX + 1];
	size_t len;
	size_t plen;

	memset(val, 'v', sizeof(val));

	rr_header_t two[2] = {{"trace.id", 8, (const uint8_t *) "abc", 3}, {"x-b_1", 5, NULL, 0}};

	CHECK(rr_hdrblock_encode(two, 2, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len == 2 + (2 + 8 + 2 + 3) + (2 + 5 + 2 + 0));
	CHECK(rr_hdrblock_parse(buf, len, &plen) == RR_OK && plen == len);

	for (size_t i = 0; i < len; i++) {
		CHECK(rr_hdrblock_parse(buf, i, &plen) == RR_ERR_CORRUPT);
	}

	CHECK(rr_hdrblock_encode(NULL, 0, buf, sizeof(buf), &len) == RR_OK && len == 2);

	rr_header_t bad_char = {"a b", 3, NULL, 0};
	rr_header_t empty = {"", 0, NULL, 0};
	rr_header_t long_name = {"abcdefghijklmnopqrstuvwxyz0123456", 33, NULL, 0};
	rr_header_t long_val = {"n", 1, val, RR_HDR_VALUE_MAX + 1};
	rr_header_t max_val = {"n", 1, val, RR_HDR_VALUE_MAX};

	CHECK(rr_hdrblock_encode(&bad_char, 1, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	CHECK(rr_hdrblock_encode(&empty, 1, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	CHECK(rr_hdrblock_encode(&long_name, 1, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	CHECK(rr_hdrblock_encode(&long_val, 1, buf, sizeof(buf), &len) == RR_ERR_INVALID);
	CHECK(rr_hdrblock_encode(&max_val, 1, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_hdrblock_encode(&max_val, 1, buf, 10, &len) == RR_ERR_INVALID);

	/* Enough maximum-size entries to pass the hard cap of 5,408 bytes. */
	rr_header_t many[12];
	char names[12][4];

	for (size_t i = 0; i < 12; i++) {
		snprintf(names[i], sizeof(names[i]), "h%02zu", i);
		many[i].name = names[i];
		many[i].name_len = 3;
		many[i].value = val;
		many[i].value_len = RR_HDR_VALUE_MAX;
	}

	CHECK(rr_hdrblock_encode(many, 10, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len - 2 <= RR_HDR_ENTRIES_MAX_BYTES);
	CHECK(rr_hdrblock_encode(many, 11, buf, sizeof(buf), &len) == RR_ERR_INVALID);

	/* A count that claims more entries than the bytes hold. */
	uint8_t lie[2];

	rr_put_le16(lie, 5);
	CHECK(rr_hdrblock_parse(lie, sizeof(lie), &plen) == RR_ERR_CORRUPT);
	return 0;
}

/* A block that does not hold what its count says is refused, never read past. */
static int test_hdrblock_entry_at(void)
{
	uint8_t buf[64];
	uint8_t block[16] = {2, 0, 1, 0, 'a', 1, 0, 'b'};
	rr_header_t two[2] = {{"trace.id", 8, (const uint8_t *) "abc", 3}, {"x", 1, NULL, 0}};
	rr_header_t h;
	size_t len;

	CHECK(rr_hdrblock_encode(two, 2, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_hdrblock_entry_at(buf, len, 0, &h) == RR_OK && h.name_len == 8);
	CHECK(memcmp(h.name, "trace.id", 8) == 0 && h.value_len == 3 && memcmp(h.value, "abc", 3) == 0);
	CHECK(rr_hdrblock_entry_at(buf, len, 1, &h) == RR_OK && h.name_len == 1 && h.name[0] == 'x');
	CHECK(h.value == NULL && h.value_len == 0);
	CHECK(rr_hdrblock_entry_at(buf, len, 2, &h) == RR_ERR_INVALID);
	CHECK(rr_hdrblock_entry_at(NULL, len, 0, &h) == RR_ERR_CORRUPT);

	/* Every cut of the block refuses the last header; the first is kept once it is whole. */
	for (size_t i = 0; i < len; i++) {
		rr_status_t first = i >= 2 + 2 + 8 + 2 + 3 ? RR_OK : RR_ERR_CORRUPT;

		CHECK(rr_hdrblock_entry_at(buf, i, 1, &h) == RR_ERR_CORRUPT);
		CHECK(rr_hdrblock_entry_at(buf, i, 0, &h) == first);
	}

	/* The second header is missing. */
	CHECK(rr_hdrblock_entry_at(block, 8, 0, &h) == RR_OK && h.name_len == 1 && h.value_len == 1);
	CHECK(rr_hdrblock_entry_at(block, 8, 1, &h) == RR_ERR_CORRUPT);

	/* A name, then a value, that runs past the block. */
	block[2] = 9;
	CHECK(rr_hdrblock_entry_at(block, 8, 0, &h) == RR_ERR_CORRUPT);
	block[2] = 1;
	block[5] = 2;
	CHECK(rr_hdrblock_entry_at(block, 8, 0, &h) == RR_ERR_CORRUPT);
	return 0;
}

static int test_hdrblock_client(void)
{
	uint8_t buf[RR_HDRBLOCK_MAX_BYTES];
	uint8_t val[RR_HDR_VALUE_MAX];
	rr_header_t many[RR_HDR_CLIENT_COUNT_MAX + 1u];
	char names[RR_HDR_CLIENT_COUNT_MAX + 1u][RR_HDR_NAME_MAX + 1u];
	size_t len = 0;
	size_t count = 99;

	memset(val, 'v', sizeof(val));

	for (size_t i = 0; i <= RR_HDR_CLIENT_COUNT_MAX; i++) {
		memset(names[i], 'n', RR_HDR_NAME_MAX);
		names[i][RR_HDR_NAME_MAX - 1u] = (char) ('a' + i);
		names[i][RR_HDR_NAME_MAX] = '\0';
		many[i].name = names[i];
		many[i].name_len = RR_HDR_NAME_MAX;
		many[i].value = val;
		many[i].value_len = RR_HDR_VALUE_MAX;
	}

	/* No block and an empty block have no header. */
	CHECK(rr_hdrblock_client_check(NULL, 0, &count) == RR_OK && count == 0);
	CHECK(rr_hdrblock_encode(NULL, 0, buf, sizeof(buf), &len) == RR_OK);
	count = 99;
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == 0);

	/* The most headers of the largest size are the most bytes a client may send. */
	CHECK(rr_hdrblock_encode(many, RR_HDR_CLIENT_COUNT_MAX, buf, sizeof(buf), &len) == RR_OK);
	CHECK(len == RR_HDRBLOCK_MIN_BYTES + RR_HDR_CLIENT_BYTES_MAX);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == RR_HDR_CLIENT_COUNT_MAX);

	/* A cut block is refused at every length, and never read past its end. */
	for (size_t i = 0; i < len; i++) {
		CHECK(rr_hdrblock_client_check(buf, i, &count) == RR_ERR_CORRUPT);
	}

	/* One header more is above the limit, however small the headers are. */
	CHECK(rr_hdrblock_encode(many, RR_HDR_CLIENT_COUNT_MAX + 1u, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_LIMIT);
	CHECK(count == RR_HDR_CLIENT_COUNT_MAX + 1u);

	for (size_t i = 0; i <= RR_HDR_CLIENT_COUNT_MAX; i++) {
		names[i][0] = (char) ('a' + i);
		many[i].name_len = 1;
		many[i].value_len = 0;
	}

	CHECK(rr_hdrblock_encode(many, RR_HDR_CLIENT_COUNT_MAX + 1u, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_LIMIT);

	/* Names of the broker are refused in any place of the block and in any case of the letters. */
	static const char *const taken[] = {"rr.",  "rr.x", "rr.trace.id", "Rr.x",
	                                    "rR.x", "RR.",  "RR.x"};
	static const char *const open[] = {"rr",   "r",    "RR",   "rrx",  "r.r",  "xrr.", "rr-x",
	                                   "rr_x", "r2.x", "2r.x", "rq.x", "qr.x", "Rq.x", "QR.x"};

	for (size_t i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
		for (size_t at = 0; at < RR_HDR_CLIENT_COUNT_MAX; at++) {
			rr_header_t h[RR_HDR_CLIENT_COUNT_MAX];

			memcpy(h, many, sizeof(h));
			h[at].name = taken[i];
			h[at].name_len = (uint16_t) strlen(taken[i]);
			CHECK(rr_hdrblock_encode(h, RR_HDR_CLIENT_COUNT_MAX, buf, sizeof(buf), &len) == RR_OK);
			CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_DENIED);
		}
	}

	for (size_t i = 0; i < sizeof(open) / sizeof(open[0]); i++) {
		rr_header_t h = {open[i], (uint16_t) strlen(open[i]), NULL, 0};

		CHECK(rr_hdrblock_encode(&h, 1, buf, sizeof(buf), &len) == RR_OK);
		CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == 1);
	}

	/* A short name is not read past its end: the value length after "rr" is '.' here. */
	rr_header_t dot = {"rr", 2, val, '.'};

	CHECK(rr_hdrblock_encode(&dot, 1, buf, sizeof(buf), &len) == RR_OK && buf[6] == '.');
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK);
	return 0;
}

static int encode_pair(const char *a, const char *b, uint8_t *buf, size_t cap, size_t *len)
{
	rr_header_t h[2] = {{a, (uint16_t) strlen(a), NULL, 0}, {b, (uint16_t) strlen(b), NULL, 0}};

	CHECK(rr_hdrblock_encode(h, 2, buf, cap, len) == RR_OK);
	return 0;
}

/* A client may not repeat a name, compared without case. */
static int test_hdrblock_repeated_name(void)
{
	static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
	uint8_t buf[RR_HDRBLOCK_MAX_BYTES];
	size_t len = 0;
	size_t count = 0;

	CHECK(encode_pair("trace-id", "trace-id", buf, sizeof(buf), &len) == 0);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_EXISTS);
	CHECK(encode_pair("Trace-Id", "trace-id", buf, sizeof(buf), &len) == 0);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_EXISTS);
	CHECK(encode_pair("n_345678901234567890123456789012", "N_345678901234567890123456789012", buf,
	                  sizeof(buf), &len) == 0);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_EXISTS);

	/* A name that only starts with another is no repeat, in the 8-byte words and in the tail. */
	static const char *const prefixes[][2] = {{"a", "ab"},
	                                          {"trace-id", "trace-id-"},
	                                          {"trace-id-x", "trace-id-xy"},
	                                          {"abcdefg", "abcdefgh"},
	                                          {"abcdefgh", "abcdefghABCDEFGH"}};

	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		CHECK(encode_pair(prefixes[i][0], prefixes[i][1], buf, sizeof(buf), &len) == 0);
		CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == 2);
		CHECK(encode_pair(prefixes[i][1], prefixes[i][0], buf, sizeof(buf), &len) == 0);
		CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == 2);
	}

	/* Two name bytes match when they are one letter in any case: two words and a tail byte. */
	for (size_t at = 0; at < 17u; at++) {
		for (size_t x = 0; x < sizeof(chars) - 1u; x++) {
			for (size_t y = 0; y < sizeof(chars) - 1u; y++) {
				char a[18];
				char b[18];

				memset(a, 'k', 17u);
				memset(b, 'K', 17u);
				a[at] = chars[x];
				b[at] = chars[y];
				a[17] = '\0';
				b[17] = '\0';

				int same = x == y || (x < 26u && y == x + 26u) || (y < 26u && x == y + 26u);

				CHECK(encode_pair(a, b, buf, sizeof(buf), &len) == 0);
				CHECK(rr_hdrblock_client_check(buf, len, &count) == (same ? RR_ERR_EXISTS : RR_OK));
			}
		}
	}

	/* Eight distinct names pass; a repeat of any earlier one in eighth place is refused. */
	static const char *const eight[RR_HDR_CLIENT_COUNT_MAX] = {
	    "trace-id", "Span-Id", "tenant", "content-type", "a", "b", "abcdefgh", "abcdefgi"};
	rr_header_t h[RR_HDR_CLIENT_COUNT_MAX];

	for (size_t i = 0; i < RR_HDR_CLIENT_COUNT_MAX; i++) {
		h[i] = (rr_header_t) {eight[i], (uint16_t) strlen(eight[i]), NULL, 0};
	}

	CHECK(rr_hdrblock_encode(h, RR_HDR_CLIENT_COUNT_MAX, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_OK && count == RR_HDR_CLIENT_COUNT_MAX);

	for (size_t i = 0; i + 1u < RR_HDR_CLIENT_COUNT_MAX; i++) {
		rr_header_t r[RR_HDR_CLIENT_COUNT_MAX];

		memcpy(r, h, sizeof(r));
		r[RR_HDR_CLIENT_COUNT_MAX - 1u] = h[i];
		CHECK(rr_hdrblock_encode(r, RR_HDR_CLIENT_COUNT_MAX, buf, sizeof(buf), &len) == RR_OK);
		CHECK(rr_hdrblock_client_check(buf, len, &count) == RR_ERR_EXISTS);
	}

	return 0;
}

static void fill_record(rr_record_t *r, uint32_t i, const uint8_t *hdr, uint32_t hdr_len,
                        const uint8_t *key, uint32_t key_len, const uint8_t *val, uint32_t val_len)
{
	memset(r, 0, sizeof(*r));
	r->offset_delta = i;
	r->seq_delta = i * 3;
	r->ts_delta_us = i * 7;
	r->payload_tag = 42 + i;
	memset(r->idem_key, (int) (i + 1), RR_IDEM_KEY_BYTES);
	r->hdr_block = hdr;
	r->hdr_block_len = hdr_len;
	r->key = key;
	r->key_len = key_len;
	r->value = val;
	r->value_len = val_len;
}

static int test_record(void)
{
	uint8_t hdr[64];
	size_t hdr_len;
	rr_header_t h = {"trace", 5, (const uint8_t *) "01234567", 8};

	CHECK(rr_hdrblock_encode(&h, 1, hdr, sizeof(hdr), &hdr_len) == RR_OK);

	static const uint8_t key[] = "the-key";
	static const uint8_t val[] = "some value bytes";
	rr_record_t r;
	rr_record_t back;
	uint8_t buf[256];
	size_t size;
	size_t len;
	size_t used;

	fill_record(&r, 5, hdr, (uint32_t) hdr_len, key, 7, val, 16);
	CHECK(rr_record_size(&r, &size) == RR_OK);
	CHECK(size == RR_RECORD_FIXED_BYTES + hdr_len + 8 + 7 + 16);
	CHECK(rr_record_encode(&r, buf, sizeof(buf), &len) == RR_OK && len == size);
	CHECK(rr_record_decode(buf, len, &back, &used) == RR_OK && used == len);
	CHECK(back.offset_delta == 5 && back.seq_delta == 15 && back.ts_delta_us == 35);
	CHECK(back.payload_tag == 47 && memcmp(back.idem_key, r.idem_key, RR_IDEM_KEY_BYTES) == 0);
	CHECK(back.hdr_block_len == hdr_len && memcmp(back.hdr_block, hdr, hdr_len) == 0);
	CHECK(back.key_len == 7 && memcmp(back.key, key, 7) == 0);
	CHECK(back.value_len == 16 && memcmp(back.value, val, 16) == 0);

	for (size_t i = 0; i < len; i++) {
		CHECK(rr_record_decode(buf, i, &back, &used) == RR_ERR_CORRUPT);
	}

	CHECK(rr_record_encode(&r, buf, len - 1, &used) == RR_ERR_INVALID);

	fill_record(&r, 0, NULL, 0, NULL, 0, NULL, 0);
	CHECK(rr_record_size(&r, &size) == RR_OK && size == RR_RECORD_FIXED_BYTES + 2 + 8);
	CHECK(rr_record_encode(&r, buf, sizeof(buf), &len) == RR_OK);
	CHECK(rr_record_decode(buf, len, &back, &used) == RR_OK && used == len);
	CHECK(back.key_len == 0 && back.value_len == 0 && back.hdr_block_len == 2);

	fill_record(&r, 0, NULL, 0, key, 7, val, RR_MESSAGE_HARD_MAX_BYTES);
	CHECK(rr_record_size(&r, &size) == RR_ERR_INVALID);
	fill_record(&r, 0, NULL, 0, NULL, 4, val, 1);
	CHECK(rr_record_size(&r, &size) == RR_ERR_INVALID);
	fill_record(&r, 0, key, 3, NULL, 0, NULL, 0);
	CHECK(rr_record_size(&r, &size) == RR_ERR_INVALID);

	fill_record(&r, 0, NULL, 0, key, 7, val, 16);
	CHECK(rr_record_encode(&r, buf, sizeof(buf), &len) == RR_OK);
	rr_put_le32(buf + RR_RECORD_FIXED_BYTES + 2, RR_MESSAGE_HARD_MAX_BYTES + 1);
	CHECK(rr_record_decode(buf, len, &back, &used) == RR_ERR_CORRUPT);
	return 0;
}

static int build_block(rr_aead_t *aead, uint8_t *buf, size_t *total)
{
	uint8_t *rec = buf + RR_BLOCK_HEADER_BYTES;
	size_t pos = 0;

	for (uint32_t i = 0; i < 3; i++) {
		rr_record_t r;
		size_t len;

		fill_record(&r, i, NULL, 0, (const uint8_t *) "key", 3, (const uint8_t *) "value-bytes",
		            11);
		CHECK(rr_record_encode(&r, rec + pos, 200, &len) == RR_OK);
		pos += len;
	}

	rr_block_header_t h;

	memset(&h, 0, sizeof(h));
	h.record_count = 3;
	h.base_offset = 100;
	h.base_seq = 200;
	h.base_ts_us = 300;
	CHECK(rr_block_seal(&h, aead, buf, pos, total) == RR_OK);
	return 0;
}

static int open_block(rr_aead_t *aead, const uint8_t *block, size_t total, rr_status_t *st)
{
	uint8_t copy[1024];
	rr_block_header_t h;
	size_t rec_len;

	memcpy(copy, block, total);
	*st = rr_block_header_decode(copy, &h);

	if (*st != RR_OK) {
		return 0;
	}

	size_t tail = rr_block_tail_len(&h, aead != NULL);

	if (RR_BLOCK_HEADER_BYTES + tail > total) {
		*st = RR_ERR_CORRUPT;
		return 0;
	}

	*st = rr_block_open(&h, copy, aead, copy + RR_BLOCK_HEADER_BYTES, &rec_len);
	return 0;
}

static int contains(const uint8_t *buf, size_t len, const char *needle, size_t n)
{
	for (size_t i = 0; i + n <= len; i++) {
		if (memcmp(buf + i, needle, n) == 0) {
			return 1;
		}
	}

	return 0;
}

static int test_block(int encrypted)
{
	uint8_t key[32];
	rr_aead_t *aead = NULL;
	uint8_t buf[1024];
	size_t total;
	rr_status_t st;

	if (encrypted) {
		CHECK(rr_crypto_random(key, sizeof(key)) == RR_OK);
		CHECK(rr_aead_create(key, &aead) == RR_OK);
	}

	CHECK(build_block(aead, buf, &total) == 0);

	size_t expect = RR_BLOCK_HEADER_BYTES + 3 * (RR_RECORD_FIXED_BYTES + 2 + 8 + 3 + 11) +
	                RR_BLOCK_CRC_BYTES + (encrypted ? RR_AEAD_TAG_BYTES : 0);

	CHECK(total == expect);
	CHECK(open_block(aead, buf, total, &st) == 0 && st == RR_OK);

	for (size_t i = 0; i < total; i++) {
		uint8_t bad[1024];

		memcpy(bad, buf, total);
		bad[i] ^= 0x04;
		CHECK(open_block(aead, bad, total, &st) == 0 && st != RR_OK);
	}

	if (encrypted) {
		/* The same records sealed twice get different nonces and different ciphertext. */
		uint8_t again[1024];
		size_t total2;

		CHECK(build_block(aead, again, &total2) == 0 && total2 == total);
		CHECK(memcmp(buf + 40, again + 40, RR_AEAD_NONCE_BYTES) != 0);
		CHECK(memcmp(buf + RR_BLOCK_HEADER_BYTES, again + RR_BLOCK_HEADER_BYTES, 16) != 0);
	}

	CHECK(contains(buf, total, "value-bytes", 11) == !encrypted);

	rr_aead_destroy(aead);
	return 0;
}

int main(void)
{
	if (test_endian() != 0 || test_file_header() != 0 || test_hdrblock() != 0 ||
	    test_hdrblock_entry_at() != 0 || test_hdrblock_client() != 0 ||
	    test_hdrblock_repeated_name() != 0 || test_record() != 0 || test_block(0) != 0 ||
	    test_block(1) != 0) {
		return 1;
	}

	puts("format: ok");
	return 0;
}
