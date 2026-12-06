/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/thread.h"

/*
 * A deliberate bug for ThreadSanitizer to find: a buffer handed to another thread with a relaxed
 * store and a relaxed load, the shape of a ring with a wrong memory order. ctest passes only when
 * TSan reports it; otherwise the TSan build no longer checks memory order.
 */

static char buf[64];
static _Atomic int ready;

static void *writer(void *arg)
{
	RR_UNUSED(arg);
	memcpy(buf, "handed over", 12);
	atomic_store_explicit(&ready, 1, memory_order_relaxed);
	return NULL;
}

int main(void)
{
	rr_thread_t t;
	char out[12];

	if (rr_thread_create(&t, writer, NULL) != RR_OK) {
		return 1;
	}

	while (atomic_load_explicit(&ready, memory_order_relaxed) == 0) {
	}

	memcpy(out, buf, sizeof(out));

	if (rr_thread_join(&t, NULL) != RR_OK) {
		return 1;
	}

	printf("tsan_canary: read \"%s\"\n", out);
	return 0;
}
