/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/votefile.h"
#include "storage_metafile_internal.h"
#include "storage_votefile_internal.h"

void rr_vote_init(rr_vote_t *v, uint32_t group_id)
{
	memset(v, 0, sizeof(*v));
	v->group_id = group_id;
}

static void encode(const rr_vote_t *v, uint8_t *buf)
{
	rr_put_le32(buf, RR_VOTE_VERSION);
	rr_put_le32(buf + 4, v->group_id);
	rr_put_le64(buf + 8, v->term);
	rr_put_le64(buf + 16, v->voted_for);
	rr_put_le64(buf + 24, v->join_floor);
	rr_put_le32(buf + 32, rr_crc32c(buf, RR_VOTE_BYTES - 4u));
}

static rr_status_t decode(const uint8_t *buf, rr_vote_t *out)
{
	if (rr_get_le32(buf + 32) != rr_crc32c(buf, RR_VOTE_BYTES - 4u) ||
	    rr_get_le32(buf) != RR_VOTE_VERSION || rr_get_le32(buf + 4) != out->group_id) {
		return RR_ERR_CORRUPT;
	}

	out->term = rr_get_le64(buf + 8);
	out->voted_for = rr_get_le64(buf + 16);
	out->join_floor = rr_get_le64(buf + 24);
	return RR_OK;
}

rr_status_t rr_vote_load(const char *dir, rr_vote_t *out)
{
	char path[RR_META_DIR_MAX + 32];
	uint8_t buf[RR_VOTE_BYTES];
	rr_file_t f = {.fd = -1};
	uint64_t size = 0;
	size_t nread = 0;

	rr_vote_init(out, out->group_id);

	rr_status_t st = rr_meta_path(path, sizeof(path), dir, RR_VOTE_NAME);

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &f);
	}

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_size(&f, &size);

	if (st == RR_OK && size != RR_VOTE_BYTES) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, sizeof(buf), 0, &nread);
	}

	if (st == RR_OK && nread != sizeof(buf)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = decode(buf, out);
	}

	rr_file_close(&f);

	if (st != RR_OK) {
		rr_vote_init(out, out->group_id);
	}

	return st;
}

rr_status_t rr_vote_save(const char *dir, const rr_vote_t *v)
{
	char tmp[RR_META_DIR_MAX + 32];
	char dst[RR_META_DIR_MAX + 32];
	uint8_t buf[RR_VOTE_BYTES];
	rr_file_t f = {.fd = -1};
	rr_status_t st = rr_meta_path(tmp, sizeof(tmp), dir, RR_VOTE_TMP_NAME);

	if (st == RR_OK) {
		st = rr_meta_path(dst, sizeof(dst), dir, RR_VOTE_NAME);
	}

	if (st != RR_OK) {
		return st;
	}

	encode(v, buf);
	st = rr_file_unlink(tmp);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		return st;
	}

	st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_pwrite(&f, buf, sizeof(buf), 0);

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	rr_file_close(&f);

	if (st == RR_OK) {
		st = rr_file_rename(tmp, dst);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(dir);
	}

	if (st != RR_OK) {
		rr_file_unlink(tmp);
	}

	return st;
}
