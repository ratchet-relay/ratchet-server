/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/txn/idset.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void make_id(uint8_t *id, uint32_t n)
{
	memset(id, 0, RR_IDEM_KEY_BYTES);
	memcpy(id, &n, sizeof(n));
	id[15] = 1;
}

static int test_add_find(void)
{
	rr_idset_t *s = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint64_t owner = 99;

	CHECK(rr_idset_create(&s) == RR_OK);

	/* Enough ids to grow the table several times. */
	for (uint32_t i = 0; i < 5000; i++) {
		make_id(id, i);
		CHECK(rr_idset_add(s, id, i + 1u, 0) == RR_OK);
	}

	CHECK(rr_idset_count(s) == 5000);

	for (uint32_t i = 0; i < 5000; i++) {
		make_id(id, i);
		CHECK(rr_idset_find(s, id, &owner) == 1 && owner == 0);
		CHECK(rr_idset_add(s, id, 9999, 0) == RR_ERR_EXISTS);
	}

	make_id(id, 5000);
	CHECK(rr_idset_find(s, id, NULL) == 0);
	CHECK(rr_idset_count(s) == 5000);
	rr_idset_destroy(s);
	return 0;
}

static int test_reserve(void)
{
	rr_idset_t *s = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];
	uint8_t other[RR_IDEM_KEY_BYTES];
	uint64_t owner = 0;

	CHECK(rr_idset_create(&s) == RR_OK);
	make_id(id, 1);
	make_id(other, 2);

	/* A reserved id is taken, with its owner. Only that owner can release it. */
	CHECK(rr_idset_add(s, id, RR_IDSET_SEQ_RESERVED, 17) == RR_OK);
	CHECK(rr_idset_find(s, id, &owner) == 1 && owner == 17);
	CHECK(rr_idset_add(s, id, 5, 0) == RR_ERR_EXISTS);
	CHECK(rr_idset_release(s, id, 18) == 0);
	CHECK(rr_idset_release(s, id, 17) == 1);
	CHECK(rr_idset_find(s, id, NULL) == 0);
	CHECK(rr_idset_count(s) == 0);

	/* A committed id cannot be released as a reservation. */
	CHECK(rr_idset_add(s, other, 5, 0) == RR_OK);
	CHECK(rr_idset_release(s, other, 17) == 0);
	CHECK(rr_idset_find(s, other, &owner) == 1 && owner == 0);
	rr_idset_destroy(s);
	return 0;
}

/* Releasing in the middle of a probe run must not lose the entries behind it. */
static int test_release_keeps_others(void)
{
	rr_idset_t *s = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];

	CHECK(rr_idset_create(&s) == RR_OK);

	for (uint32_t i = 0; i < 2000; i++) {
		make_id(id, i);
		CHECK(rr_idset_add(s, id, RR_IDSET_SEQ_RESERVED, 7) == RR_OK);
	}

	for (uint32_t i = 0; i < 2000; i += 2) {
		make_id(id, i);
		CHECK(rr_idset_release(s, id, 7) == 1);
	}

	for (uint32_t i = 0; i < 2000; i++) {
		make_id(id, i);
		CHECK(rr_idset_find(s, id, NULL) == (i % 2 == 0 ? 0 : 1));
	}

	CHECK(rr_idset_count(s) == 1000);
	rr_idset_destroy(s);
	return 0;
}

/* Below the floor an id is gone, and the same id can be added again. */
static int test_floor(void)
{
	rr_idset_t *s = NULL;
	uint8_t a[RR_IDEM_KEY_BYTES];
	uint8_t b[RR_IDEM_KEY_BYTES];
	uint8_t r[RR_IDEM_KEY_BYTES];

	CHECK(rr_idset_create(&s) == RR_OK);
	make_id(a, 1);
	make_id(b, 2);
	make_id(r, 3);
	CHECK(rr_idset_add(s, a, 1, 0) == RR_OK);
	CHECK(rr_idset_add(s, b, 10, 0) == RR_OK);
	CHECK(rr_idset_add(s, r, RR_IDSET_SEQ_RESERVED, 4) == RR_OK);

	rr_idset_set_floor(s, 5);
	CHECK(rr_idset_find(s, a, NULL) == 0);
	CHECK(rr_idset_find(s, b, NULL) == 1);
	CHECK(rr_idset_find(s, r, NULL) == 1);

	rr_idset_set_floor(s, 2);
	CHECK(rr_idset_find(s, a, NULL) == 0);

	CHECK(rr_idset_prune(s) == RR_OK);
	CHECK(rr_idset_count(s) == 2);
	CHECK(rr_idset_find(s, b, NULL) == 1 && rr_idset_find(s, r, NULL) == 1);
	CHECK(rr_idset_add(s, a, 20, 0) == RR_OK);
	CHECK(rr_idset_find(s, a, NULL) == 1);
	rr_idset_destroy(s);
	return 0;
}

/* Committed ids in the window, those below the bound first. Reservations and stale ids stay out. */
static int test_split(void)
{
	rr_idset_t *s = NULL;
	rr_idindex_entry_t *list = NULL;
	uint8_t id[RR_IDEM_KEY_BYTES];
	size_t below = 9;
	size_t rest = 9;
	uint32_t seen[2000] = {0};

	CHECK(rr_idset_create(&s) == RR_OK);
	CHECK(rr_idset_split(s, 10, &list, &below, &rest) == RR_OK);
	CHECK(list == NULL && below == 0 && rest == 0);

	for (uint32_t i = 0; i < 1000; i++) {
		make_id(id, i);
		CHECK(rr_idset_add(s, id, RR_IDSET_SEQ_RESERVED, 7) == RR_OK);
	}

	CHECK(rr_idset_split(s, 10, &list, &below, &rest) == RR_OK);
	CHECK(list == NULL && below == 0 && rest == 0);

	for (uint32_t i = 1000; i < 2000; i++) {
		make_id(id, i);
		CHECK(rr_idset_add(s, id, i, 0) == RR_OK);
	}

	rr_idset_set_floor(s, 1100);
	CHECK(rr_idset_split(s, 1500, &list, &below, &rest) == RR_OK);
	CHECK(list != NULL && below == 400 && rest == 500);

	for (size_t i = 0; i < below + rest; i++) {
		uint32_t n = 0;

		memcpy(&n, list[i].id, sizeof(n));
		CHECK(n < 2000 && seen[n] == 0 && list[i].seq == n);
		CHECK(i < below ? list[i].seq >= 1100 && list[i].seq < 1500 : list[i].seq >= 1500);
		seen[n] = 1;
	}

	rr_free(list);
	CHECK(rr_idset_split(s, 1100, &list, &below, &rest) == RR_OK);
	CHECK(list != NULL && below == 0 && rest == 900);
	rr_free(list);
	CHECK(rr_idset_split(s, UINT64_MAX, &list, &below, &rest) == RR_OK);
	CHECK(list != NULL && below == 900 && rest == 0);
	rr_free(list);
	rr_idset_destroy(s);
	return 0;
}

int main(void)
{
	int rc = test_add_find();

	if (rc == 0) {
		rc = test_reserve();
	}

	if (rc == 0) {
		rc = test_release_keeps_others();
	}

	if (rc == 0) {
		rc = test_floor();
	}

	if (rc == 0) {
		rc = test_split();
	}

	printf(rc == 0 ? "idset: all tests passed\n" : "idset: FAILED\n");
	return rc;
}
