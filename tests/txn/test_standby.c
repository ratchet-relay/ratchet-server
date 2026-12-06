/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/mem.h"
#include "ratchet/txn/standby.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static int test_order(void)
{
	rr_standby_list_t *l = NULL;
	const rr_standby_t *f = NULL;

	CHECK(rr_standby_create(&l) == RR_OK);
	CHECK(rr_standby_count(l) == 0 && rr_standby_first(l, 1, "a") == NULL);

	/* Sorted by topic id and name. Inside one subscription, the order of arrival. */
	CHECK(rr_standby_add(l, 7, "b", 2, 20) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 3, 31) == RR_OK);
	CHECK(rr_standby_add(l, 5, "a", 1, 11) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 1, 12) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 2, 99) == RR_OK);
	CHECK(rr_standby_count(l) == 5);
	CHECK(strcmp(rr_standby_at(l, 0)->name, "a") == 0 && rr_standby_at(l, 1)->session == 31);
	CHECK(rr_standby_at(l, 2)->session == 12 && rr_standby_at(l, 3)->session == 99);
	CHECK(rr_standby_at(l, 4)->topic_id == 7 && rr_standby_at(l, 5) == NULL);

	f = rr_standby_first(l, 5, "b");
	CHECK(f != NULL && f->node == 3 && f->session == 31);
	CHECK(rr_standby_first(l, 5, "c") == NULL && rr_standby_first(l, 6, "b") == NULL);

	/* The same node and session again changes nothing, and keeps its place. */
	CHECK(rr_standby_add(l, 5, "b", 3, 31) == RR_OK && rr_standby_count(l) == 5);
	CHECK(rr_standby_first(l, 5, "b")->session == 31);

	/* The same session number on another node is another entry. */
	CHECK(rr_standby_add(l, 5, "b", 4, 31) == RR_OK && rr_standby_count(l) == 6);
	CHECK(rr_standby_contains(l, 5, "b", 4, 31) && !rr_standby_contains(l, 5, "b", 5, 31));

	rr_standby_destroy(l);
	return 0;
}

static int test_remove(void)
{
	rr_standby_list_t *l = NULL;

	CHECK(rr_standby_create(&l) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 3, 31) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 1, 12) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 2, 99) == RR_OK);

	/* The next oldest takes the place of the first. */
	CHECK(rr_standby_remove(l, 5, "b", 3, 31) == RR_OK);
	CHECK(rr_standby_first(l, 5, "b")->session == 12 && rr_standby_count(l) == 2);
	CHECK(rr_standby_remove(l, 5, "b", 3, 31) == RR_ERR_NOT_FOUND);
	CHECK(rr_standby_remove(l, 5, "b", 1, 13) == RR_ERR_NOT_FOUND);
	CHECK(rr_standby_remove(l, 5, "a", 1, 12) == RR_ERR_NOT_FOUND);
	CHECK(rr_standby_count(l) == 2);
	CHECK(rr_standby_remove(l, 5, "b", 1, 12) == RR_OK);
	CHECK(rr_standby_remove(l, 5, "b", 2, 99) == RR_OK);
	CHECK(rr_standby_count(l) == 0 && rr_standby_first(l, 5, "b") == NULL);

	CHECK(rr_standby_add(l, 5, "b", 1, 1) == RR_OK);
	rr_standby_clear(l);
	CHECK(rr_standby_count(l) == 0 && !rr_standby_contains(l, 5, "b", 1, 1));
	CHECK(rr_standby_add(l, 5, "b", 1, 1) == RR_OK && rr_standby_count(l) == 1);

	rr_standby_destroy(l);
	return 0;
}

static int test_touch(void)
{
	rr_standby_list_t *l = NULL;

	CHECK(rr_standby_create(&l) == RR_OK);
	CHECK(rr_standby_add(l, 5, "b", 2, 7) == RR_OK);
	CHECK(rr_standby_first(l, 5, "b")->seen_us == 0);
	CHECK(rr_standby_touch(l, 5, "b", 2, 7, 1234) == RR_OK);
	CHECK(rr_standby_first(l, 5, "b")->seen_us == 1234);
	CHECK(rr_standby_touch(l, 5, "b", 2, 8, 99) == RR_ERR_NOT_FOUND);
	CHECK(rr_standby_add(l, 5, "b", 2, 7) == RR_OK);
	CHECK(rr_standby_first(l, 5, "b")->seen_us == 1234);

	rr_standby_destroy(l);
	return 0;
}

static int test_limit(void)
{
	rr_standby_list_t *l = NULL;

	CHECK(rr_standby_create(&l) == RR_OK);

	for (uint64_t i = 1; i <= RR_STANDBY_MAX; i++) {
		CHECK(rr_standby_add(l, 1, "a", 1, i) == RR_OK);
	}

	CHECK(rr_standby_count(l) == RR_STANDBY_MAX);
	CHECK(rr_standby_add(l, 1, "a", 1, RR_STANDBY_MAX + 1u) == RR_ERR_LIMIT);
	CHECK(rr_standby_add(l, 1, "a", 1, 1) == RR_OK);
	CHECK(rr_standby_first(l, 1, "a")->session == 1);
	CHECK(rr_standby_remove(l, 1, "a", 1, 1) == RR_OK);
	CHECK(rr_standby_add(l, 1, "a", 1, RR_STANDBY_MAX + 1u) == RR_OK);
	CHECK(rr_standby_first(l, 1, "a")->session == 2);

	rr_standby_destroy(l);
	return 0;
}

int main(void)
{
	if (test_order() != 0 || test_remove() != 0 || test_touch() != 0 || test_limit() != 0) {
		return 1;
	}

	rr_mem_stats_t s;

	rr_mem_get_total_stats(&s);

	if (s.used_bytes != 0) {
		fprintf(stderr, "FAIL leak %llu bytes\n", (unsigned long long) s.used_bytes);
		return 1;
	}

	puts("standby: ok");
	return 0;
}
