/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_clock.d"
#define INTERVAL_MS 1000u
#define GUARD_MS 10000u

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void clean(void)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", ROOT);

	if (rr_dir_list(ROOT, rm_visit, base) == RR_OK) {
		rr_dir_remove(ROOT);
	}
}

static void make_config(rr_config_t *cfg)
{
	rr_config_defaults(cfg);
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", ROOT "/txlog");
	snprintf(cfg->global.kek_path, sizeof(cfg->global.kek_path), "%s", ROOT "/kek.bin");
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", ROOT "/topics");
	snprintf(cfg->global.datadir, sizeof(cfg->global.datadir), "%s", ROOT);
	cfg->global.encryption_enabled = false;
	cfg->topic_defaults.encryption_enabled = false;
	cfg->global.checkpoint_interval_ms = INTERVAL_MS;
}

/* Tick for ms of real time. */
static int tick_real(rr_server_t *srv, uint64_t ms)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	do {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK);
	} while (now - start < ms * 1000u);

	return 0;
}

static bool saved(const rr_server_t *srv)
{
	return rr_server_checkpoint_index(srv, RR_GROUP_DEFAULT_ID) ==
	       rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID);
}

/* Commit one entry and tick until it is applied: the applied index is then past the checkpoint. */
static int new_entry(rr_server_t *srv, uint64_t seq)
{
	rr_txn_payload_t p = {0};
	uint64_t start = 0;
	uint64_t now = 0;
	uint64_t index = 0;

	p.producer_id = 1;
	p.txn_seq = seq;
	CHECK(rr_server_commit(srv, RR_GROUP_DEFAULT_ID, &p, &index) == RR_OK);
	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (rr_server_applied_index(srv, RR_GROUP_DEFAULT_ID) < index) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < GUARD_MS * 1000u);
	}

	CHECK(!saved(srv));
	return 0;
}

/* Tick until the checkpoint has the applied index. The guard is real time. */
static int wait_saved(rr_server_t *srv)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (!saved(srv)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < GUARD_MS * 1000u);
	}

	return 0;
}

/*
 * One checkpoint interval on a held clock: no real time ends it, the advance that completes it
 * does, and one microsecond less does not.
 */
static int held_interval(rr_server_t *srv, uint64_t seq)
{
	/* The caller's last tick started an interval at the held time. */
	CHECK(new_entry(srv, seq) == 0);
	CHECK(tick_real(srv, INTERVAL_MS + INTERVAL_MS / 2) == 0 && !saved(srv));

	rr_server_test_clock_advance(INTERVAL_MS * 1000u - 1u);
	CHECK(tick_real(srv, 50) == 0 && !saved(srv));

	rr_server_test_clock_advance(1);
	CHECK(wait_saved(srv) == 0);
	return 0;
}

#define HOUR_US (3600ull * 1000000ull)

/* The clock by itself: held, advanced, released ahead of real time, and held again. */
static int test_clock_values(void)
{
	uint64_t t0 = 0;
	uint64_t t = 0;
	uint64_t prev = 0;

	/* Not held: it runs, and an advance or a release does nothing. */
	CHECK(rr_server_test_clock_us(&prev) == RR_OK);
	rr_server_test_clock_advance(1);
	rr_clock_sleep_ms(20);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t > prev && t - prev < HOUR_US);
	prev = t;
	rr_server_test_clock_hold(false);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t >= prev && t - prev < HOUR_US);

	/* Held: real time does not move it, an advance moves it by exactly that much. */
	rr_server_test_clock_hold(true);
	CHECK(rr_server_test_clock_us(&t0) == RR_OK && t0 >= t);
	rr_clock_sleep_ms(20);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t == t0);
	rr_server_test_clock_advance(7);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t == t0 + 7);

	/* A second hold keeps the held time. */
	rr_server_test_clock_hold(true);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t == t0 + 7);

	/* Released an hour ahead of real time: it goes on from there, and it runs again. */
	rr_server_test_clock_advance(HOUR_US);
	rr_server_test_clock_hold(false);
	CHECK(rr_server_test_clock_us(&prev) == RR_OK && prev >= t0 + 7 + HOUR_US);
	rr_clock_sleep_ms(20);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t > prev && t - prev < HOUR_US);

	/* Not held, after it ran ahead: an advance still does nothing. */
	prev = t;
	rr_server_test_clock_advance(1);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t >= prev && t - prev < HOUR_US);

	/* Held again: it stops at the time it had reached. */
	rr_server_test_clock_hold(true);
	CHECK(rr_server_test_clock_us(&t0) == RR_OK && t0 >= t);
	rr_clock_sleep_ms(20);
	CHECK(rr_server_test_clock_us(&t) == RR_OK && t == t0);
	rr_server_test_clock_hold(false);
	return 0;
}

/* A server timer follows the clock: the checkpoint interval, held and then released. */
static int test_clock_server(void)
{
	rr_config_t cfg;
	rr_server_t *srv = NULL;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg);

	/* Held before the server exists: the first tick of the default group starts the interval. */
	rr_server_test_clock_hold(true);
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);

	for (int t = 0; t < 5000 && !rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID); t++) {
		CHECK(rr_server_tick(srv) == RR_OK);
		rr_clock_sleep_ms(1);
	}

	CHECK(rr_server_is_leader(srv, RR_GROUP_DEFAULT_ID));
	CHECK(held_interval(srv, 1) == 0);

	/* Released: the interval ends in real time again. */
	CHECK(new_entry(srv, 2) == 0);
	rr_server_test_clock_hold(false);
	CHECK(wait_saved(srv) == 0);

	rr_server_destroy(srv);
	clean();
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);

	int rc = test_clock_values();

	if (rc == 0) {
		rc = test_clock_server();
	}

	rr_server_test_clock_hold(false);

	if (rc == 0) {
		puts("server_clock ok");
	}

	return rc;
}
