/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/platform/cpu.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define BIG_LEN (1024u * 1024u)
#define MAX_OFFSET 16u
#define SMALL_MAX 1024u

static uint32_t ref_table[256];

static void ref_init(void)
{
	for (uint32_t i = 0; i < 256u; i++) {
		uint32_t c = i;

		for (int k = 0; k < 8; k++) {
			c = (c & 1u) != 0 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
		}

		ref_table[i] = c;
	}
}

/* The byte-at-a-time reference every implementation must match. */
static uint32_t ref_crc(uint32_t crc, const uint8_t *p, size_t len)
{
	uint32_t c = ~crc;

	for (size_t i = 0; i < len; i++) {
		c = ref_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
	}

	return ~c;
}

static int check_vectors(void)
{
	uint8_t zeros[32];
	uint8_t ones[32];

	memset(zeros, 0x00, sizeof(zeros));
	memset(ones, 0xFF, sizeof(ones));

	/* Vectors from RFC 3720 appendix B.4 and the standard check string. */
	CHECK(rr_crc32c("123456789", 9) == 0xE3069283u);
	CHECK(rr_crc32c(zeros, sizeof(zeros)) == 0x8A9136AAu);
	CHECK(rr_crc32c(ones, sizeof(ones)) == 0x62A8AB43u);
	CHECK(rr_crc32c("", 0) == 0);

	uint32_t part = rr_crc32c("1234", 4);

	CHECK(rr_crc32c_update(part, "56789", 5) == 0xE3069283u);
	return 0;
}

/* Every length 0..SMALL_MAX at every start offset, 1 MB, and update chains split anywhere. */
static int check_against_ref(const uint8_t *data)
{
	for (size_t off = 0; off < MAX_OFFSET; off++) {
		for (size_t len = 0; len <= SMALL_MAX; len++) {
			CHECK(rr_crc32c(data + off, len) == ref_crc(0, data + off, len));
		}

		CHECK(rr_crc32c(data + off, BIG_LEN) == ref_crc(0, data + off, BIG_LEN));
	}

	uint32_t seed = ref_crc(0, data, 7);

	CHECK(rr_crc32c_update(seed, data, SMALL_MAX) == ref_crc(seed, data, SMALL_MAX));

	for (size_t split = 0; split <= 64u; split++) {
		uint32_t a = rr_crc32c(data + 3, split);

		CHECK(rr_crc32c_update(a, data + 3 + split, 200u - split) == ref_crc(0, data + 3, 200u));
	}

	uint32_t c = 0;

	for (size_t pos = 0, step = 1; pos < BIG_LEN; pos += step, step = step * 3u % 4093u + 1u) {
		size_t n = pos + step <= BIG_LEN ? step : BIG_LEN - pos;

		c = rr_crc32c_update(c, data + pos, n);
	}

	CHECK(c == ref_crc(0, data, BIG_LEN));
	return check_vectors();
}

#ifdef RR_TEST_HOOKS
static int run_impl(const uint8_t *data, rr_crc32c_impl_t impl, const char *name)
{
	rr_status_t st = rr_crc32c_test_force(impl);

	if (st == RR_ERR_UNIMPL) {
		printf("crc32c: %s not in this build or CPU, skipped\n", name);
		return 0;
	}

	CHECK(st == RR_OK);

	uint64_t sw0 = rr_crc32c_test_count(RR_CRC32C_IMPL_PORTABLE);
	uint64_t hw0 = rr_crc32c_test_count(RR_CRC32C_IMPL_HARDWARE);
	int rc = check_against_ref(data);
	uint64_t sw = rr_crc32c_test_count(RR_CRC32C_IMPL_PORTABLE) - sw0;
	uint64_t hw = rr_crc32c_test_count(RR_CRC32C_IMPL_HARDWARE) - hw0;
	bool want_hw =
	    impl == RR_CRC32C_IMPL_HARDWARE || (impl == RR_CRC32C_IMPL_AUTO && rr_cpu_has_crc32c());

	CHECK(rr_crc32c_test_force(RR_CRC32C_IMPL_AUTO) == RR_OK);
	CHECK(rr_crc32c_test_count(RR_CRC32C_IMPL_AUTO) == 0);
	CHECK(want_hw ? sw == 0 && hw > 0 : hw == 0 && sw > 0);

	if (rc == 0) {
		printf("crc32c: %s ok\n", name);
	}

	return rc;
}
#endif

static int run_all(const uint8_t *data)
{
#if (defined(__APPLE__) && defined(__aarch64__)) || defined(__x86_64__)
	/* Every Apple arm64 chip has ARMv8 CRC; every x86-64 CPU we run on has SSE4.2. */
	CHECK(rr_cpu_has_crc32c());
#endif

#ifdef RR_TEST_HOOKS
	int rc = run_impl(data, RR_CRC32C_IMPL_PORTABLE, "portable");

	if (rc == 0) {
		rc = run_impl(data, RR_CRC32C_IMPL_HARDWARE, "hardware");
	}

	return rc != 0 ? rc : run_impl(data, RR_CRC32C_IMPL_AUTO, "auto");
#else
	return check_against_ref(data);
#endif
}

int main(void)
{
	ref_init();

	uint8_t *data = rr_alloc(RR_MEM_MISC, BIG_LEN + MAX_OFFSET);

	CHECK(data != NULL);

	uint32_t x = 0x12345678u;

	for (size_t i = 0; i < BIG_LEN + MAX_OFFSET; i++) {
		x = x * 1103515245u + 12345u;
		data[i] = (uint8_t) (x >> 24);
	}

	int rc = run_all(data);

	rr_free(data);

	if (rc == 0) {
		puts("crc32c: ok");
	}

	return rc;
}
