/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot_install.h"
#include "ratchet/storage/txlog.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_snapshot_install.d"
#define DATADIR ROOT "/data"
#define STAGING DATADIR "/snapshot-in"
#define GROUP_DIR ROOT "/txlog/1"
#define DATA_DIR ROOT "/topics"
#define TOPICS_IN DATA_DIR "/" RR_SNAPSHOT_TOPICS_STAGING
#define SEG "/orders/00000/00000000000000000000.prt"
#define BLOB "/extensions/ext_a/topics/1/state.ext"
#define OLD_GLOBAL DATADIR "/extensions/ext_a/global/g"

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rr_dir_list(path, rm_visit, path);
		rr_dir_remove(path);
	}

	return RR_OK;
}

static void wipe_root(void)
{
	rr_dir_list(ROOT, rm_visit, ROOT);
	rr_dir_remove(ROOT);
}

static int put(const char *path, const char *text)
{
	char dir[512];
	rr_file_t f;

	snprintf(dir, sizeof(dir), "%s", path);
	*strrchr(dir, '/') = '\0';
	CHECK(rr_dir_create_all(dir) == RR_OK);
	CHECK(rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) == RR_OK);
	CHECK(rr_file_truncate(&f, 0) == RR_OK);
	CHECK(rr_file_pwrite(&f, text, strlen(text), 0) == RR_OK);
	CHECK(rr_file_sync(&f) == RR_OK);
	rr_file_close(&f);

	return 0;
}

static int has(const char *path, const char *text)
{
	char buf[64] = {0};
	rr_file_t f;
	size_t got = 0;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return text == NULL;
	}

	rr_file_pread(&f, buf, sizeof(buf) - 1, 0, &got);
	rr_file_close(&f);

	return text != NULL && strcmp(buf, text) == 0;
}

static int exists(const char *path)
{
	rr_path_kind_t k;

	return rr_path_kind(path, &k) == RR_OK;
}

static rr_snapshot_install_cfg_t cfg(void)
{
	rr_snapshot_install_cfg_t c = {.staging = STAGING,
	                               .group_dir = GROUP_DIR,
	                               .data_dir = DATA_DIR,
	                               .datadir = DATADIR,
	                               .topics_staging = TOPICS_IN,
	                               .group_id = 1,
	                               .file_bytes = 1u << 20};

	return c;
}

/* The state of a node that was started and holds nothing of value, and a staged snapshot. */
static int setup(void)
{
	wipe_root();
	CHECK(put(GROUP_DIR "/log-00000000000000000001.bin", "old log") == 0);
	CHECK(put(GROUP_DIR "/meta.mta", "old meta") == 0);
	CHECK(put(GROUP_DIR "/vote.mta", "own vote") == 0);
	CHECK(put(OLD_GLOBAL, "old global") == 0);
	CHECK(put(DATA_DIR SEG, "old segment") == 0);
	CHECK(put(STAGING "/meta.mta", "new meta") == 0);
	CHECK(put(TOPICS_IN SEG, "new segment") == 0);
	CHECK(put(STAGING BLOB, "new blob") == 0);

	return 0;
}

static int test_install(void)
{
	rr_snapshot_install_cfg_t c = cfg();

	CHECK(setup() == 0);
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_OK);

	CHECK(!rr_snapshot_install_pending(&c) && !exists(GROUP_DIR "/installing"));
	CHECK(!exists(STAGING) && !exists(TOPICS_IN));
	CHECK(has(GROUP_DIR "/meta.mta", "new meta"));
	CHECK(has(GROUP_DIR "/vote.mta", "own vote"));
	CHECK(!exists(GROUP_DIR "/log-00000000000000000001.bin"));
	CHECK(has(DATA_DIR SEG, "new segment"));
	CHECK(has(DATADIR BLOB, "new blob") && !exists(OLD_GLOBAL));

	rr_txlog_config_t lc = {.dir = GROUP_DIR, .group_id = 1, .file_bytes = 1u << 20};
	rr_txlog_t *log = NULL;

	CHECK(rr_txlog_open(&lc, &log) == RR_OK);
	CHECK(rr_txlog_first_index(log) == 101 && rr_txlog_last_index(log) == 100);
	CHECK(rr_txlog_last_term(log) == 7);
	rr_txlog_close(log);

	return 0;
}

static int test_no_meta(void)
{
	rr_snapshot_install_cfg_t c = cfg();

	CHECK(setup() == 0);
	CHECK(rr_file_unlink(STAGING "/meta.mta") == RR_OK);
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_ERR_CORRUPT);
	CHECK(!rr_snapshot_install_pending(&c));
	CHECK(has(GROUP_DIR "/meta.mta", "old meta") && has(DATA_DIR SEG, "old segment"));

	return 0;
}

/* A failed install keeps the marker, and the wipe at the next start empties the node. */
static int test_failure_and_wipe(void)
{
	rr_snapshot_install_cfg_t c = cfg();
	bool wiped = true;

	CHECK(setup() == 0);
	CHECK(rr_snapshot_install_recover(&c, &wiped) == RR_OK && !wiped);
	CHECK(exists(GROUP_DIR "/meta.mta") && exists(DATA_DIR SEG));

	/* A file where the topic folder must go: the move fails after the log was started. */
	CHECK(put(ROOT "/afile", "x") == 0);
	c.data_dir = ROOT "/afile/topics";
	CHECK(rr_snapshot_install(&c, 100, 7) != RR_OK);
	CHECK(rr_snapshot_install_pending(&c));

	c = cfg();
	CHECK(put(DATA_DIR "/half/00000/x.prt", "half") == 0);
	CHECK(rr_snapshot_install_recover(&c, &wiped) == RR_OK && wiped);
	CHECK(!rr_snapshot_install_pending(&c) && !exists(GROUP_DIR "/installing"));
	CHECK(!exists(GROUP_DIR "/meta.mta") && !exists(GROUP_DIR "/log-00000000000000000101.bin"));
	CHECK(has(GROUP_DIR "/vote.mta", "own vote"));
	CHECK(!exists(DATA_DIR "/half") && !exists(DATA_DIR "/orders") && !exists(STAGING));
	CHECK(!exists(TOPICS_IN));
	CHECK(!exists(DATADIR "/extensions"));
	CHECK(rr_snapshot_install_recover(&c, &wiped) == RR_OK && !wiped);

	return 0;
}

/* A group with no topic files: the install and the wipe leave the topics and extensions alone. */
static int test_group_without_files(void)
{
	rr_snapshot_install_cfg_t c = cfg();
	bool wiped = false;

	c.data_dir = NULL;
	c.datadir = NULL;
	CHECK(setup() == 0);
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_OK && !rr_snapshot_install_pending(&c));
	CHECK(has(GROUP_DIR "/meta.mta", "new meta") && !exists(STAGING));
	CHECK(has(GROUP_DIR "/vote.mta", "own vote"));
	CHECK(has(DATA_DIR SEG, "old segment") && has(OLD_GLOBAL, "old global"));

	CHECK(put(GROUP_DIR "/installing", "1") == 0);
	CHECK(rr_snapshot_install_recover(&c, &wiped) == RR_OK && wiped);
	CHECK(!exists(GROUP_DIR "/meta.mta") && !rr_snapshot_install_pending(&c));
	CHECK(has(GROUP_DIR "/vote.mta", "own vote"));
	CHECK(has(DATA_DIR SEG, "old segment") && has(OLD_GLOBAL, "old global"));

	return 0;
}

/* A snapshot of a cluster with no topics, on a node that has no topic folder yet. */
static int test_no_topics(void)
{
	rr_snapshot_install_cfg_t c = cfg();

	wipe_root();
	CHECK(put(STAGING "/meta.mta", "new meta") == 0);
	CHECK(rr_dir_create_all(TOPICS_IN) == RR_OK);
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_OK);
	CHECK(exists(DATA_DIR) && !exists(TOPICS_IN) && !rr_snapshot_install_pending(&c));

	return 0;
}

/* The folder of the staged topics is missing: refused before anything changes, never skipped. */
static int test_no_topics_staging(void)
{
	rr_snapshot_install_cfg_t c = cfg();

	CHECK(setup() == 0);
	CHECK(put(STAGING "/topics" SEG, "misplaced segment") == 0);
	c.topics_staging = ROOT "/none";
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_ERR_CORRUPT);
	CHECK(!rr_snapshot_install_pending(&c) && exists(STAGING "/meta.mta"));
	CHECK(has(GROUP_DIR "/meta.mta", "old meta") && has(DATA_DIR SEG, "old segment"));
	CHECK(has(GROUP_DIR "/log-00000000000000000001.bin", "old log"));

	/* A file is not a folder. */
	CHECK(put(ROOT "/afile", "x") == 0);
	c.topics_staging = ROOT "/afile";
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_ERR_CORRUPT && !rr_snapshot_install_pending(&c));

	return 0;
}

/* The staged topics may be anywhere on the filesystem of data_dir: both calls remove the folder. */
static int test_topics_staging_elsewhere(void)
{
	rr_snapshot_install_cfg_t c = cfg();
	bool wiped = false;

	CHECK(setup() == 0);
	CHECK(put(ROOT "/in" SEG, "other segment") == 0);
	c.topics_staging = ROOT "/in";
	CHECK(rr_snapshot_install(&c, 100, 7) == RR_OK && !rr_snapshot_install_pending(&c));
	CHECK(has(DATA_DIR SEG, "other segment") && !exists(ROOT "/in") && !exists(STAGING));

	CHECK(put(ROOT "/in" SEG, "late segment") == 0);
	CHECK(put(GROUP_DIR "/installing", "1") == 0);
	CHECK(rr_snapshot_install_recover(&c, &wiped) == RR_OK && wiped);
	CHECK(!exists(ROOT "/in") && !exists(DATA_DIR "/orders"));

	return 0;
}

int main(void)
{
	rr_log_set_level(RR_LOG_ERROR);

	int rc = test_install() | test_no_meta() | test_failure_and_wipe() |
	         test_group_without_files() | test_no_topics() | test_no_topics_staging() |
	         test_topics_staging_elsewhere();

	wipe_root();

	if (rc == 0) {
		puts("snapshot_install ok");
	}

	return rc;
}
