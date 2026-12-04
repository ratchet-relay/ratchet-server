#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/segment_files.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_server_sweep.d"
#define TXLOG ROOT "/txlog"
#define GROUP_DIR TXLOG "/1"
#define TOPICS ROOT "/topics"
#define TARGET ROOT "/target"
#define TARGET2 ROOT "/target2"
#define SEG0 "/00000/00000000000000000000.prt"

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

static void rm_dir(const char *path)
{
	char base[256];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_remove(path);
	}
}

static void clean(void)
{
	rr_file_unlink(TOPICS "/link");
	rr_file_unlink(TOPICS "/link2");
	rm_dir(TOPICS "/hollow");
	rm_dir(TOPICS "/hollow2");
	rm_dir(TARGET2);
	rm_dir(TOPICS "/orphan");
	rm_dir(TOPICS "/future");
	rm_dir(TOPICS "/mixed");
	rm_dir(TOPICS "/bad");
	rm_dir(TOPICS "/again");
	rm_dir(TOPICS "/a");
	rm_dir(TOPICS "/b");
	rm_dir(TOPICS);
	rm_dir(TARGET);
	rm_dir(GROUP_DIR);
	rm_dir(TXLOG);
	rm_dir(ROOT);
}

static void make_config(rr_config_t *cfg)
{
	rr_config_defaults(cfg);
	snprintf(cfg->global.txlog_dir, sizeof(cfg->global.txlog_dir), "%s", TXLOG);
	snprintf(cfg->global.data_dir, sizeof(cfg->global.data_dir), "%s", TOPICS);
	cfg->global.encryption_enabled = false;
	cfg->topic_defaults.encryption_enabled = false;
	rr_log_set_level(RR_LOG_ERROR);
}

/* Run until the topic change of the cluster log entry has reached the data group. */
static int run_topic(rr_server_t *srv, uint64_t index, uint32_t id)
{
	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	while (!rr_server_topic_settled(srv, index, id)) {
		CHECK(rr_server_tick(srv) == RR_OK);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < 10000000u);
	}

	return 0;
}

static int make_topic(rr_server_t *srv, const char *name, uint32_t *id)
{
	rr_server_topic_spec_t spec = {.name = name, .partition_count = 1};
	uint64_t index = 0;

	CHECK(rr_server_topic_create(srv, &spec, id, &index) == RR_OK);
	return run_topic(srv, index, *id);
}

/* A segment file of a topic id in dir, as a topic that is gone would leave it. */
static int plant(const char *dir, uint32_t topic_id)
{
	char path[256];
	rr_segment_config_t cfg = {0};
	rr_segment_t *seg = NULL;

	snprintf(path, sizeof(path), "%s/00000", dir);
	CHECK(rr_dir_create_all(path) == RR_OK);
	snprintf(path, sizeof(path), "%s" SEG0, dir);
	cfg.path = path;
	cfg.group_id = 1;
	cfg.partition_map_version = 1;
	cfg.topic_id = topic_id;
	CHECK(rr_segment_create(&cfg, &seg) == RR_OK);
	rr_segment_close(seg);
	return 0;
}

static int plant_bytes(const char *path, uint8_t fill, size_t len)
{
	rr_file_t f;
	uint8_t buf[256];

	CHECK(len <= sizeof(buf));
	memset(buf, fill, len);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, buf, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static int exists(const char *path)
{
	rr_path_kind_t kind;

	return rr_path_kind(path, &kind) == RR_OK;
}

static int test_sweep(void)
{
	static rr_config_t cfg;
	rr_server_t *srv = NULL;
	uint32_t a = 0;
	uint32_t b = 0;
	uint32_t again = 0;
	uint64_t index = 0;
	uint32_t id = 0;

	clean();
	CHECK(rr_dir_create(ROOT) == RR_OK);
	make_config(&cfg);

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(make_topic(srv, "a", &a) == 0 && make_topic(srv, "b", &b) == 0);
	CHECK(rr_server_topic_drop(srv, "a", &index) == RR_OK && run_topic(srv, index, a) == 0);
	rr_server_destroy(srv);

	/* The mark is 2 now. Files of id 1 are dead, files of id 9 are from the future. */
	CHECK(plant(TOPICS "/orphan", a) == 0);
	CHECK(plant(TOPICS "/future", 9) == 0);
	CHECK(plant(TOPICS "/mixed", a) == 0);
	CHECK(plant_bytes(TOPICS "/mixed/notes.txt", 'x', 10) == 0);
	CHECK(rr_dir_create_all(TOPICS "/bad/00000") == RR_OK);
	CHECK(plant_bytes(TOPICS "/bad" SEG0, 0x5a, 200) == 0);
	CHECK(plant(TARGET, a) == 0);
	CHECK(symlink("../target", TOPICS "/link") == 0);
	CHECK(rr_dir_create_all(TOPICS "/hollow") == RR_OK);
	CHECK(rr_dir_create_all(TOPICS "/hollow2/00000") == RR_OK);
	CHECK(rr_dir_create_all(TOPICS "/hollow2/00001") == RR_OK);
	CHECK(rr_dir_create_all(TARGET2) == RR_OK);
	CHECK(symlink("../target2", TOPICS "/link2") == 0);

	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(!exists(TOPICS "/hollow") && !exists(TOPICS "/hollow2"));
	CHECK(exists(TARGET2) && exists(TOPICS "/link2"));
	CHECK(!exists(TOPICS "/orphan"));
	CHECK(exists(TOPICS "/future" SEG0));
	CHECK(!exists(TOPICS "/mixed" SEG0) && exists(TOPICS "/mixed/notes.txt"));
	CHECK(exists(TOPICS "/bad" SEG0));
	CHECK(exists(TARGET SEG0));
	CHECK(rr_server_topic_find(srv, "b", &id) == RR_OK && id == b);
	CHECK(exists(TOPICS "/b" SEG0));

	/* A new topic of the name of a dropped one starts clean. */
	CHECK(plant(TOPICS "/again", a) == 0);
	CHECK(make_topic(srv, "again", &again) == 0 && again == 3);
	CHECK(rr_server_topic_find(srv, "again", &id) == RR_OK && id == again);
	CHECK(rr_segment_peek_topic_id(TOPICS "/again" SEG0, &id) == RR_OK && id == again);
	rr_server_destroy(srv);

	/* Restart again: the live topics keep their files. */
	CHECK(rr_server_create(&cfg, &srv) == RR_OK);
	CHECK(exists(TOPICS "/again" SEG0) && exists(TOPICS "/b" SEG0));
	rr_server_destroy(srv);
	return 0;
}

int main(void)
{
	CHECK(test_sweep() == 0);
	clean();
	printf("server_sweep ok\n");
	return 0;
}
