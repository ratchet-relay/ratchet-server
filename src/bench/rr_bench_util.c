/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/dir.h"
#include "rr_bench.h"

rr_status_t bench_join(char *out, size_t cap, const char *dir, const char *name)
{
	int n = snprintf(out, cap, "%s/%s", dir, name);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

static rr_status_t not_empty(const char *name, void *ctx)
{
	RR_UNUSED(name);
	RR_UNUSED(ctx);
	return RR_ERR_EXISTS;
}

rr_status_t bench_make_dir(const char *dir)
{
	rr_status_t st = rr_dir_list(dir, not_empty, NULL);

	if (st == RR_ERR_NOT_FOUND) {
		st = rr_dir_create_all(dir);
	}

	return st;
}

uint32_t bench_txn_batch(uint32_t message_bytes, uint32_t batch, uint64_t txn_max_bytes)
{
	uint64_t fit = txn_max_bytes / ((uint64_t) message_bytes + BENCH_MESSAGE_OVERHEAD);

	if (fit == 0) {
		return 1;
	}

	return fit < batch ? (uint32_t) fit : batch;
}
