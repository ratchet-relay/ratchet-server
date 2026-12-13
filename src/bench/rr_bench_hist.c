/* SPDX-License-Identifier: AGPL-3.0-only */

#include <inttypes.h>
#include <string.h>

#include "ratchet/core/bits.h"
#include "rr_bench.h"

#define SUB_COUNT (1u << BENCH_HIST_SUB_BITS)
#define PPM 1000000u

uint32_t bench_hist_index(uint64_t us)
{
	if (us < BENCH_HIST_LINEAR) {
		return (uint32_t) us;
	}

	unsigned e = rr_log2_u64(us);
	unsigned shift = e - BENCH_HIST_SUB_BITS;
	uint32_t sub = (uint32_t) (us >> shift) & (SUB_COUNT - 1u);

	return BENCH_HIST_LINEAR + (e - BENCH_HIST_SUB_BITS - 1u) * SUB_COUNT + sub;
}

uint64_t bench_hist_lower(uint32_t index)
{
	if (index < BENCH_HIST_LINEAR) {
		return index;
	}

	uint32_t range = (index - BENCH_HIST_LINEAR) / SUB_COUNT;
	uint32_t sub = (index - BENCH_HIST_LINEAR) % SUB_COUNT;

	return (uint64_t) (SUB_COUNT + sub) << (range + 1u);
}

void bench_hist_record(bench_hist_t *h, uint64_t us)
{
	h->min = h->count == 0 || us < h->min ? us : h->min;
	h->max = us > h->max ? us : h->max;
	h->count++;
	h->sum += us;

	if (us >= BENCH_HIST_TOP) {
		h->overflow++;
		return;
	}

	h->buckets[bench_hist_index(us)]++;
}

static bool add_fits(uint64_t a, uint64_t b)
{
	return a <= UINT64_MAX - b;
}

rr_status_t bench_hist_add(bench_hist_t *a, const bench_hist_t *b)
{
	if (!add_fits(a->count, b->count) || !add_fits(a->sum, b->sum) ||
	    !add_fits(a->overflow, b->overflow)) {
		return RR_ERR_LIMIT;
	}

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		if (!add_fits(a->buckets[i], b->buckets[i])) {
			return RR_ERR_LIMIT;
		}
	}

	if (b->count == 0) {
		return RR_OK;
	}

	a->min = a->count == 0 || b->min < a->min ? b->min : a->min;
	a->max = b->max > a->max ? b->max : a->max;
	a->count += b->count;
	a->sum += b->sum;
	a->overflow += b->overflow;

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		a->buckets[i] += b->buckets[i];
	}

	return RR_OK;
}

/* ceil(n x ppm / 1,000,000) with no product above 64 bits. */
static uint64_t rank_of(uint64_t n, uint32_t ppm)
{
	return n / PPM * ppm + ((n % PPM) * ppm + PPM - 1u) / PPM;
}

uint64_t bench_hist_percentile(const bench_hist_t *h, uint32_t ppm)
{
	if (h->count == 0) {
		return 0;
	}

	if (ppm >= PPM) {
		return h->max;
	}

	uint64_t rank = rank_of(h->count, ppm);
	uint64_t seen = 0;

	rank = rank == 0 ? 1u : rank;

	for (uint32_t i = 0; i < BENCH_HIST_BUCKETS; i++) {
		seen += h->buckets[i];

		if (seen >= rank) {
			uint64_t lower = bench_hist_lower(i);

			return lower < h->min ? h->min : lower;
		}
	}

	/* The rank lies in the overflow. */
	return h->max;
}

void bench_interval_start(bench_interval_t *iv, FILE *out, uint64_t every_us, uint64_t now_us)
{
	memset(iv, 0, sizeof(*iv));
	iv->out = every_us > 0 ? out : NULL;
	iv->every_us = every_us;
	iv->start_us = now_us;
	iv->due_us = now_us + every_us;
}

static void line(bench_interval_t *iv, uint64_t now_us)
{
	const bench_hist_t *h = &iv->hist;

	fprintf(iv->out,
	        "{\"t_ms\": %" PRIu64 ", \"count\": %" PRIu64 ", \"errors\": %" PRIu64
	        ", \"p50_us\": %" PRIu64 ", \"p99_us\": %" PRIu64 ", \"max_us\": %" PRIu64 "}\n",
	        (now_us - iv->start_us) / 1000u, h->count, iv->errors,
	        bench_hist_percentile(h, 500000u), bench_hist_percentile(h, 990000u), h->max);
	fflush(iv->out);
	iv->errors = 0;
	memset(&iv->hist, 0, sizeof(iv->hist));
}

void bench_interval_tick(bench_interval_t *iv, uint64_t now_us)
{
	if (iv->out == NULL || now_us < iv->due_us) {
		return;
	}

	line(iv, now_us);

	/* A transaction that spans intervals gives one line; the next boundary stays on the grid. */
	iv->due_us += (now_us - iv->due_us) / iv->every_us * iv->every_us + iv->every_us;
}

void bench_interval_end(bench_interval_t *iv, uint64_t now_us)
{
	if (iv->out != NULL && (iv->hist.count > 0 || iv->errors > 0)) {
		line(iv, now_us);
	}
}

void bench_interval_error(bench_interval_t *iv)
{
	if (iv->out != NULL) {
		iv->errors++;
	}
}
