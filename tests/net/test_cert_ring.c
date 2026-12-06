#include <stdio.h>
#include <string.h>

#include "ratchet/net/cert_capture.h"
#include "ratchet/platform/thread.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define SMALL 16384u /* the smallest power of two that holds one record of the largest size */
#define RECORDS 200000u

static uint8_t in[RR_NET_CERT_RECORD_MAX];
static uint8_t out[RR_NET_CERT_RECORD_MAX];

/* Record k: its length and bytes follow from k alone. */
static size_t record_len(uint32_t k)
{
	return 1u + (k * 2654435761u) % (k % 64u == 0 ? RR_NET_CERT_RECORD_MAX : 300u);
}

static void fill(uint8_t *buf, uint32_t k, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t) (k + i * 31u);
	}
}

static bool same(const uint8_t *buf, uint32_t k, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != (uint8_t) (k + i * 31u)) {
			return false;
		}
	}

	return true;
}

static int test_create(void)
{
	rr_net_cert_ring_t *r = NULL;

	CHECK(rr_net_cert_ring_create(SMALL / 2, &r) == RR_ERR_INVALID);
	CHECK(rr_net_cert_ring_create(SMALL + 1, &r) == RR_ERR_INVALID);
	CHECK(rr_net_cert_ring_create(SMALL, &r) == RR_OK);
	rr_net_cert_ring_destroy(r);
	CHECK(rr_net_cert_ring_create(RR_NET_CERT_RING_BYTES, &r) == RR_OK);
	rr_net_cert_ring_destroy(r);
	return 0;
}

/* Fill to the last byte, refuse one more, wrap, and read back in order. */
static int test_full_and_wrap(void)
{
	rr_net_cert_ring_t *r = NULL;
	size_t len = 0;

	CHECK(rr_net_cert_ring_create(SMALL, &r) == RR_OK);
	CHECK(!rr_net_cert_ring_waiting(r) && !rr_net_cert_ring_take(r, out, &len));
	fill(in, 0, 1);
	CHECK(rr_net_cert_ring_put(r, in, 1) == RR_OK && rr_net_cert_ring_waiting(r));
	CHECK(rr_net_cert_ring_take(r, out, &len) && !rr_net_cert_ring_waiting(r));
	rr_net_cert_ring_destroy(r);
	CHECK(rr_net_cert_ring_create(SMALL, &r) == RR_OK);

	/* 16 records of 1,022 bytes and their lengths fill 16,384 bytes exactly. */
	for (uint32_t k = 0; k < 16; k++) {
		fill(in, k, 1022);
		CHECK(rr_net_cert_ring_put(r, in, 1022) == RR_OK);
	}

	fill(in, 99, 1);
	CHECK(rr_net_cert_ring_put(r, in, 1) == RR_ERR_LIMIT);
	CHECK(rr_net_cert_ring_take(r, out, &len) && len == 1022 && same(out, 0, len));

	/* 1,024 bytes free: a record of 1,023 does not fit, one of 1,022 does, across the end. */
	fill(in, 16, 1023);
	CHECK(rr_net_cert_ring_put(r, in, 1023) == RR_ERR_LIMIT);
	fill(in, 16, 1022);
	CHECK(rr_net_cert_ring_put(r, in, 1022) == RR_OK);

	for (uint32_t k = 1; k <= 16; k++) {
		CHECK(rr_net_cert_ring_take(r, out, &len) && len == 1022 && same(out, k, len));
	}

	CHECK(!rr_net_cert_ring_take(r, out, &len));

	/* Reads and writes stand at 17,408 = 1,024 mod 16,384; 15,359 bytes more reach 16,383. */
	fill(in, 5, RR_NET_CERT_RECORD_MAX);
	CHECK(rr_net_cert_ring_put(r, in, RR_NET_CERT_RECORD_MAX) == RR_OK);
	CHECK(rr_net_cert_ring_take(r, out, &len) && len == RR_NET_CERT_RECORD_MAX);
	fill(in, 6, 15359 - 2 - (2 + RR_NET_CERT_RECORD_MAX));
	CHECK(rr_net_cert_ring_put(r, in, 15359 - 2 - (2 + RR_NET_CERT_RECORD_MAX)) == RR_OK);
	CHECK(rr_net_cert_ring_take(r, out, &len) && same(out, 6, len));

	/* The length prefix of this record is split by the end of the buffer. */
	fill(in, 7, 1023);
	CHECK(rr_net_cert_ring_put(r, in, 1023) == RR_OK);
	CHECK(rr_net_cert_ring_take(r, out, &len) && len == 1023 && same(out, 7, len));
	fill(in, 8, RR_NET_CERT_RECORD_MAX);
	CHECK(rr_net_cert_ring_put(r, in, RR_NET_CERT_RECORD_MAX) == RR_OK);
	CHECK(rr_net_cert_ring_take(r, out, &len) && len == RR_NET_CERT_RECORD_MAX);
	CHECK(same(out, 8, len));

	rr_net_cert_ring_destroy(r);
	return 0;
}

static void *writer(void *arg)
{
	static uint8_t buf[RR_NET_CERT_RECORD_MAX];
	rr_net_cert_ring_t *r = arg;

	for (uint32_t k = 0; k < RECORDS; k++) {
		size_t len = record_len(k);

		fill(buf, k, len);

		while (rr_net_cert_ring_put(r, buf, len) == RR_ERR_LIMIT) {
		}
	}

	return NULL;
}

/* One writer thread, this thread reads: every record arrives once, whole and in order. */
static int test_threads(void)
{
	rr_net_cert_ring_t *r = NULL;
	rr_thread_t t;
	size_t len = 0;

	CHECK(rr_net_cert_ring_create(SMALL, &r) == RR_OK);
	CHECK(rr_thread_create(&t, writer, r) == RR_OK);

	for (uint32_t k = 0; k < RECORDS;) {
		if (rr_net_cert_ring_take(r, out, &len)) {
			CHECK(len == record_len(k) && same(out, k, len));
			k++;
		}
	}

	CHECK(rr_thread_join(&t, NULL) == RR_OK);
	CHECK(!rr_net_cert_ring_take(r, out, &len));
	rr_net_cert_ring_destroy(r);
	return 0;
}

int main(void)
{
	if (test_create() != 0 || test_full_and_wrap() != 0 || test_threads() != 0) {
		return 1;
	}

	printf("net_cert_ring: all tests passed\n");
	return 0;
}
