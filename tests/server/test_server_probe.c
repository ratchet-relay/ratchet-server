/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "ratchet/server/server.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_probe.d"
#define PROBE_MS 5000u
#define PROBES 300

typedef struct runner {
	rr_server_t *srv;
	rr_status_t st;
} runner_t;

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
}

static void *run_main(void *arg)
{
	runner_t *r = arg;

	r->st = rr_server_run(r->srv);
	return NULL;
}

/* A server that nobody ticks takes back the request: the next probe gets its own answer. */
static int probe_unticked(rr_server_t *srv)
{
	rr_server_test_group_t t;

	CHECK(rr_server_test_probe(srv, 1, &t, 20) == RR_ERR_TIMEOUT);
	return 0;
}

/* While rr_server_run ticks on its own thread, the probe reads the groups through that thread. */
static int test_probe_while_running(void)
{
	static rr_config_t cfg;
	rr_server_test_group_t t;
	runner_t r = {NULL, RR_ERR_INVALID};
	rr_thread_t th;
	uint64_t applied = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg);
	CHECK(rr_server_create(&cfg, &r.srv) == RR_OK);
	CHECK(probe_unticked(r.srv) == 0);
	CHECK(rr_thread_create(&th, run_main, &r) == RR_OK);

	/* The default group opens once the founding list is applied: until then it is not found. */
	for (int i = 0; i < 2000; i++) {
		rr_status_t st = rr_server_test_probe(r.srv, 1, &t, PROBE_MS);

		CHECK(st == RR_OK || st == RR_ERR_NOT_FOUND);

		if (st == RR_OK && t.leader) {
			break;
		}

		rr_clock_sleep_ms(1);
	}

	CHECK(t.leader);

	for (int i = 0; i < PROBES; i++) {
		CHECK(rr_server_test_probe(r.srv, (uint32_t) i % 2u, &t, PROBE_MS) == RR_OK);
		CHECK(t.leader && t.member_count == 1);
		CHECK(i % 2 == 0 || t.applied >= applied);
		applied = i % 2 == 1 ? t.applied : applied;
	}

	CHECK(rr_server_test_probe(r.srv, 99, &t, PROBE_MS) == RR_ERR_NOT_FOUND);
	rr_server_stop(r.srv);
	CHECK(rr_thread_join(&th, NULL) == RR_OK && r.st == RR_OK);
	rr_server_destroy(r.srv);
	clean();
	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);

	int rc = test_probe_while_running();

	if (rc == 0) {
		puts("server_probe ok");
	}

	return rc;
}
