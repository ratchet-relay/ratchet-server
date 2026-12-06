/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extblob.h"

#define MAGIC 0x58455252u /* "RREX" */
#define VERSION 1u
#define HEAD_BYTES 20u /* magic, version, topic id, flags, name length */
#define FLAG_ENCRYPTED 1u
#define PATH_BYTES 1024u

typedef struct paths {
	char topic_dir[PATH_BYTES];
	char file[PATH_BYTES];
	char tmp[PATH_BYTES];
	char ext_dir[PATH_BYTES];
} paths_t;

/* True when snprintf wrote n bytes and they fit in cap. */
static bool fits(int n, size_t cap)
{
	return n >= 0 && (size_t) n < cap;
}

static rr_status_t make_paths(paths_t *p, const char *base, uint32_t topic_id, const char *ext)
{
	if (strlen(base) > RR_EXTBLOB_PATH_MAX || !rr_ext_name_valid(ext) || topic_id == 0) {
		return RR_ERR_INVALID;
	}

	if (!fits(snprintf(p->ext_dir, sizeof(p->ext_dir), "%s/extensions/%s", base, ext),
	          sizeof(p->ext_dir)) ||
	    !fits(snprintf(p->topic_dir, sizeof(p->topic_dir), "%s/topics/%u", p->ext_dir,
	                   (unsigned) topic_id),
	          sizeof(p->topic_dir)) ||
	    !fits(snprintf(p->file, sizeof(p->file), "%s/state.ext", p->topic_dir), sizeof(p->file)) ||
	    !fits(snprintf(p->tmp, sizeof(p->tmp), "%s/state.ext.tmp", p->topic_dir), sizeof(p->tmp))) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_extblob_write(const char *base, uint32_t topic_id, const char *ext_name,
                             const uint8_t *kek, const uint8_t *blob, size_t len)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, topic_id, ext_name);

	if (st != RR_OK || len > RR_EXT_BLOB_MAX_BYTES || (len != 0 && blob == NULL)) {
		return RR_ERR_INVALID;
	}

	size_t name_len = strlen(ext_name);
	size_t stored = len + (kek != NULL ? RR_SEALED_OVERHEAD : 0);
	size_t size = HEAD_BYTES + name_len + 4u + stored + 4u;
	uint8_t *buf = rr_alloc(RR_MEM_TXLOG, size);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_put_le32(buf, MAGIC);
	rr_put_le32(buf + 4, VERSION);
	rr_put_le32(buf + 8, topic_id);
	rr_put_le32(buf + 12, kek != NULL ? FLAG_ENCRYPTED : 0);
	rr_put_le32(buf + 16, (uint32_t) name_len);
	memcpy(buf + HEAD_BYTES, ext_name, name_len);
	rr_put_le32(buf + HEAD_BYTES + name_len, (uint32_t) stored);

	if (kek != NULL) {
		/* The head and the name are the AAD: a file moved to another topic or name fails to open.
		 */
		st = rr_crypto_seal(kek, buf, HEAD_BYTES + name_len, blob, len,
		                    buf + HEAD_BYTES + name_len + 4u);

		if (st != RR_OK) {
			rr_free(buf);
			return st;
		}
	} else if (len != 0) {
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

		st = fits(snprintf(topics_dir, sizeof(topics_dir), "%s/topics", p.ext_dir),
		          sizeof(topics_dir))
		         ? rr_dir_sync(topics_dir)
		         : RR_ERR_INVALID;
	}

	if (st != RR_OK && made_dir) {
		rr_file_unlink(p.tmp);
	}

	rr_free(buf);
	return st;
}

rr_status_t rr_extblob_read(const char *base, uint32_t topic_id, const char *ext_name,
                            const uint8_t *kek, uint8_t **blob, size_t *len)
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

	if (st == RR_OK &&
	    (size < HEAD_BYTES + name_len + 8u ||
	     size > HEAD_BYTES + name_len + 8u + RR_EXT_BLOB_MAX_BYTES + RR_SEALED_OVERHEAD)) {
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
		uint32_t flags = rr_get_le32(buf + 12);
		bool sealed = (flags & FLAG_ENCRYPTED) != 0;
		size_t plain = sealed ? (size_t) blob_len - RR_SEALED_OVERHEAD : blob_len;

		if (got != n || rr_get_le32(buf) != MAGIC || rr_get_le32(buf + 4) != VERSION ||
		    rr_get_le32(buf + 8) != topic_id || (flags & ~FLAG_ENCRYPTED) != 0 ||
		    rr_get_le32(buf + 16) != name_len ||
		    memcmp(buf + HEAD_BYTES, ext_name, name_len) != 0 ||
		    n != HEAD_BYTES + name_len + 8u + (size_t) blob_len ||
		    (sealed && blob_len < RR_SEALED_OVERHEAD) || plain > RR_EXT_BLOB_MAX_BYTES ||
		    rr_get_le32(buf + n - 4u) != rr_crc32c(buf, n - 4u)) {
			st = RR_ERR_CORRUPT;
		} else if (sealed != (kek != NULL)) {
			st = RR_ERR_INVALID;
		} else {
			uint8_t empty = 0;
			uint8_t *out = plain != 0 ? rr_alloc(RR_MEM_TXLOG, plain) : NULL;

			if (plain != 0 && out == NULL) {
				st = RR_ERR_NOMEM;
			} else if (sealed) {
				st = rr_crypto_unseal(kek, buf, HEAD_BYTES + name_len,
				                      buf + HEAD_BYTES + name_len + 4u, blob_len,
				                      out != NULL ? out : &empty);
			} else if (plain != 0) {
				memcpy(out, buf + HEAD_BYTES + name_len + 4u, plain);
			}

			if (st == RR_OK) {
				*blob = out;
				*len = plain;
			} else {
				rr_free(out);
			}
		}
	}

	rr_free(buf);
	return st;
}

/* Where the wrapped key is in the file at path: *off, and *size of the file. *sealed is false when
 * the file is plain. Only the head is read. */
static rr_status_t blob_locate(const char *path, uint64_t *size, size_t *off, bool *sealed)
{
	uint8_t buf[HEAD_BYTES + RR_EXT_NAME_BYTES + 4u];
	rr_file_t f = {.fd = -1};
	size_t got = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, size);
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, sizeof(buf), 0, &got);
	}

	rr_file_close(&f);

	if (st != RR_OK) {
		return st;
	}

	uint32_t flags = got >= HEAD_BYTES ? rr_get_le32(buf + 12) : 0;
	size_t name_len = got >= HEAD_BYTES ? rr_get_le32(buf + 16) : 0;

	if (got < HEAD_BYTES || rr_get_le32(buf) != MAGIC || rr_get_le32(buf + 4) != VERSION ||
	    (flags & ~FLAG_ENCRYPTED) != 0 || name_len == 0 || name_len >= RR_EXT_NAME_BYTES ||
	    got < HEAD_BYTES + name_len + 4u) {
		return RR_ERR_CORRUPT;
	}

	size_t stored = rr_get_le32(buf + HEAD_BYTES + name_len);

	if (*size != HEAD_BYTES + name_len + 8u + stored) {
		return RR_ERR_CORRUPT;
	}

	*sealed = (flags & FLAG_ENCRYPTED) != 0;
	*off = HEAD_BYTES + name_len + 4u;

	return *sealed && stored < RR_SEALED_OVERHEAD ? RR_ERR_CORRUPT : RR_OK;
}

rr_status_t rr_extblob_wrapped_key(const char *path, uint8_t wrapped[RR_WRAPPED_KEY_BYTES],
                                   bool *sealed)
{
	uint64_t size = 0;
	size_t off = 0;
	rr_file_t f = {.fd = -1};
	rr_status_t st = blob_locate(path, &size, &off, sealed);

	if (st != RR_OK || !*sealed) {
		return st;
	}

	size_t got = 0;

	st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_pread(&f, wrapped, RR_WRAPPED_KEY_BYTES, off, &got);
		rr_file_close(&f);
	}

	return st == RR_OK && got != RR_WRAPPED_KEY_BYTES ? RR_ERR_CORRUPT : st;
}

rr_status_t rr_extblob_set_wrapped_key(const char *path,
                                       const uint8_t wrapped[RR_WRAPPED_KEY_BYTES])
{
	uint64_t size = 0;
	size_t off = 0;
	bool sealed = false;
	rr_status_t st = blob_locate(path, &size, &off, &sealed);

	if (st != RR_OK || !sealed) {
		return st != RR_OK ? st : RR_ERR_INVALID;
	}

	uint8_t *buf = rr_alloc(RR_MEM_TXLOG, (size_t) size);
	rr_file_t f = {.fd = -1};
	size_t got = 0;

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	st = rr_file_open(path, RR_FILE_READ | RR_FILE_WRITE, &f);

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, (size_t) size, 0, &got);
	}

	if (st == RR_OK && (got != size || rr_get_le32(buf + size - 4u) != rr_crc32c(buf, got - 4u))) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		memcpy(buf + off, wrapped, RR_WRAPPED_KEY_BYTES);
		rr_put_le32(buf + size - 4u, rr_crc32c(buf, (size_t) size - 4u));
		st = rr_file_pwrite(&f, buf + off, RR_WRAPPED_KEY_BYTES, off);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, buf + size - 4u, 4u, size - 4u);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	rr_file_close(&f);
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

		if (!fits(snprintf(topics_dir, sizeof(topics_dir), "%s/topics", p.ext_dir),
		          sizeof(topics_dir))) {
			return RR_ERR_INVALID;
		}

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
