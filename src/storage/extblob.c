#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extblob.h"

#define MAGIC 0x58455252u /* "RREX" */
#define VERSION 1u
#define HEAD_BYTES 16u /* magic, version, topic id, name length */
#define PATH_BYTES 1024u

typedef struct paths {
	char topic_dir[PATH_BYTES];
	char file[PATH_BYTES];
	char tmp[PATH_BYTES];
	char ext_dir[PATH_BYTES];
} paths_t;

static rr_status_t make_paths(paths_t *p, const char *base, uint32_t topic_id, const char *ext)
{
	if (strlen(base) > RR_EXTBLOB_PATH_MAX || !rr_ext_name_valid(ext) || topic_id == 0) {
		return RR_ERR_INVALID;
	}

	snprintf(p->ext_dir, sizeof(p->ext_dir), "%s/extensions/%s", base, ext);
	snprintf(p->topic_dir, sizeof(p->topic_dir), "%s/topics/%u", p->ext_dir, (unsigned) topic_id);
	snprintf(p->file, sizeof(p->file), "%s/state.ext", p->topic_dir);
	snprintf(p->tmp, sizeof(p->tmp), "%s/state.ext.tmp", p->topic_dir);
	return RR_OK;
}

rr_status_t rr_extblob_write(const char *base, uint32_t topic_id, const char *ext_name,
                             const uint8_t *blob, size_t len)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, topic_id, ext_name);

	if (st != RR_OK || len > RR_EXT_BLOB_MAX_BYTES || (len != 0 && blob == NULL)) {
		return RR_ERR_INVALID;
	}

	size_t name_len = strlen(ext_name);
	size_t size = HEAD_BYTES + name_len + 4u + len + 4u;
	uint8_t *buf = rr_alloc(RR_MEM_TXLOG, size);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_put_le32(buf, MAGIC);
	rr_put_le32(buf + 4, VERSION);
	rr_put_le32(buf + 8, topic_id);
	rr_put_le32(buf + 12, (uint32_t) name_len);
	memcpy(buf + HEAD_BYTES, ext_name, name_len);
	rr_put_le32(buf + HEAD_BYTES + name_len, (uint32_t) len);

	if (len != 0) {
		memcpy(buf + HEAD_BYTES + name_len + 4u, blob, len);
	}

	rr_put_le32(buf + size - 4u, rr_crc32c(buf, size - 4u));

	rr_file_t f = {.fd = -1};
	bool made_dir = false;

	st = rr_dir_create_all(p.topic_dir);
	made_dir = st == RR_OK;

	if (st == RR_OK) {
		st = rr_file_unlink(p.tmp);
		st = (st == RR_OK || st == RR_ERR_NOT_FOUND) ? RR_OK : st;
	}

	if (st == RR_OK) {
		st = rr_file_open(p.tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, buf, size, 0);

		if (st == RR_OK) {
			st = rr_file_sync(&f);
		}

		rr_file_close(&f);
	}

	if (st == RR_OK) {
		st = rr_file_rename(p.tmp, p.file);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(p.topic_dir);
	}

	if (st == RR_OK) {
		char topics_dir[PATH_BYTES];

		snprintf(topics_dir, sizeof(topics_dir), "%s/topics", p.ext_dir);
		st = rr_dir_sync(topics_dir);
	}

	if (st != RR_OK && made_dir) {
		rr_file_unlink(p.tmp);
	}

	rr_free(buf);
	return st;
}

rr_status_t rr_extblob_read(const char *base, uint32_t topic_id, const char *ext_name,
                            uint8_t **blob, size_t *len)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, topic_id, ext_name);

	if (st != RR_OK) {
		return st;
	}

	rr_file_t f = {.fd = -1};

	st = rr_file_open(p.file, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	uint64_t size = 0;

	st = rr_file_size(&f, &size);

	size_t name_len = strlen(ext_name);

	if (st == RR_OK && (size < HEAD_BYTES + name_len + 8u ||
	                    size > HEAD_BYTES + name_len + 8u + RR_EXT_BLOB_MAX_BYTES)) {
		st = RR_ERR_CORRUPT;
	}

	uint8_t *buf = st == RR_OK ? rr_alloc(RR_MEM_TXLOG, (size_t) size) : NULL;

	if (st == RR_OK && buf == NULL) {
		st = RR_ERR_NOMEM;
	}

	size_t got = 0;

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, (size_t) size, 0, &got);
	}

	rr_file_close(&f);

	if (st == RR_OK) {
		size_t n = (size_t) size;
		uint32_t blob_len = rr_get_le32(buf + HEAD_BYTES + name_len);

		if (got != n || rr_get_le32(buf) != MAGIC || rr_get_le32(buf + 4) != VERSION ||
		    rr_get_le32(buf + 8) != topic_id || rr_get_le32(buf + 12) != name_len ||
		    memcmp(buf + HEAD_BYTES, ext_name, name_len) != 0 ||
		    n != HEAD_BYTES + name_len + 8u + (size_t) blob_len ||
		    rr_get_le32(buf + n - 4u) != rr_crc32c(buf, n - 4u)) {
			st = RR_ERR_CORRUPT;
		} else if (blob_len == 0) {
			*blob = NULL;
			*len = 0;
		} else {
			*blob = rr_alloc(RR_MEM_TXLOG, blob_len);

			if (*blob == NULL) {
				st = RR_ERR_NOMEM;
			} else {
				memcpy(*blob, buf + HEAD_BYTES + name_len + 4u, blob_len);
				*len = blob_len;
			}
		}
	}

	rr_free(buf);
	return st;
}

static rr_status_t ignore_missing(rr_status_t st)
{
	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

rr_status_t rr_extblob_remove(const char *base, uint32_t topic_id, const char *ext_name)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, topic_id, ext_name);

	if (st != RR_OK) {
		return st;
	}

	st = ignore_missing(rr_file_unlink(p.file));

	if (st == RR_OK) {
		st = ignore_missing(rr_file_unlink(p.tmp));
	}

	if (st == RR_OK) {
		char topics_dir[PATH_BYTES];

		snprintf(topics_dir, sizeof(topics_dir), "%s/topics", p.ext_dir);

		/* A folder that still holds something stays: the removal fails and is not an error. */
		if (rr_dir_remove(p.topic_dir) == RR_OK) {
			st = ignore_missing(rr_dir_sync(topics_dir));
		}
	}

	return st;
}

typedef struct sweep {
	const char *base;
	uint32_t topic_id;
	rr_status_t st;
} sweep_t;

static rr_status_t sweep_one(const char *name, void *ctx)
{
	sweep_t *s = ctx;

	if (!rr_ext_name_valid(name)) {
		return RR_OK;
	}

	rr_status_t st = rr_extblob_remove(s->base, s->topic_id, name);

	if (st != RR_OK) {
		s->st = st;
	}

	return RR_OK;
}

rr_status_t rr_extblob_remove_topic(const char *base, uint32_t topic_id)
{
	char dir[PATH_BYTES];
	sweep_t s = {base, topic_id, RR_OK};

	if (strlen(base) > RR_EXTBLOB_PATH_MAX || topic_id == 0) {
		return RR_ERR_INVALID;
	}

	snprintf(dir, sizeof(dir), "%s/extensions", base);

	rr_status_t st = ignore_missing(rr_dir_list(dir, sweep_one, &s));

	return st != RR_OK ? st : s.st;
}
