/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/extfile_payload.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extfile.h"

#define MAGIC 0x46585252u /* "RRXF" */
#define FORMAT 1u
#define HEAD_BYTES                                                                                 \
	24u /* magic, format, file version, two name lengths (2 each), flags, data length */
#define FLAG_ENCRYPTED 1u
#define PATH_BYTES 1024u
#define TMP_NAME ".write.tmp"

#define TOMB_PREFIX ".tomb-"

typedef struct paths {
	char dir[PATH_BYTES];
	char file[PATH_BYTES];
	char tomb[PATH_BYTES]; /* the marker that a remove leaves: it keeps the version going up */
	char tmp[PATH_BYTES];
} paths_t;

/* True when snprintf wrote n bytes and they fit in cap. */
static bool fits(int n, size_t cap)
{
	return n >= 0 && (size_t) n < cap;
}

static rr_status_t make_paths(paths_t *p, const char *base, const char *ext, const char *name)
{
	if (strlen(base) > RR_EXTFILE_PATH_MAX || !rr_ext_name_valid(ext) ||
	    (name != NULL && !rr_extfile_name_valid(name))) {
		return RR_ERR_INVALID;
	}

	const char *n = name != NULL ? name : "";

	if (!fits(snprintf(p->dir, sizeof(p->dir), "%s/extensions/%s/global", base, ext),
	          sizeof(p->dir)) ||
	    !fits(snprintf(p->file, sizeof(p->file), "%s/%s", p->dir, n), sizeof(p->file)) ||
	    !fits(snprintf(p->tomb, sizeof(p->tomb), "%s/" TOMB_PREFIX "%s", p->dir, n),
	          sizeof(p->tomb)) ||
	    !fits(snprintf(p->tmp, sizeof(p->tmp), "%s/%s", p->dir, TMP_NAME), sizeof(p->tmp))) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

/* Write the file or its marker: the temporary file, fsync, rename, then fsync of the folder. */
static rr_status_t write_at(const paths_t *p, const char *target, const char *ext, const char *name,
                            uint32_t version, const uint8_t *kek, const uint8_t *data, size_t len)
{
	rr_status_t st = RR_OK;
	size_t ext_len = strlen(ext);
	size_t name_len = strlen(name);
	size_t stored = len + (kek != NULL ? RR_SEALED_OVERHEAD : 0);
	size_t size = HEAD_BYTES + ext_len + name_len + stored + 4u;
	uint8_t *buf = rr_alloc(RR_MEM_TXLOG, size);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_put_le32(buf, MAGIC);
	rr_put_le32(buf + 4, FORMAT);
	rr_put_le32(buf + 8, version);
	rr_put_le16(buf + 12, (uint16_t) ext_len);
	rr_put_le16(buf + 14, (uint16_t) name_len);
	rr_put_le32(buf + 16, kek != NULL ? FLAG_ENCRYPTED : 0);
	rr_put_le32(buf + 20, (uint32_t) stored);
	memcpy(buf + HEAD_BYTES, ext, ext_len);
	memcpy(buf + HEAD_BYTES + ext_len, name, name_len);

	if (kek != NULL) {
		/* The head and the names are the AAD: a file moved to another name or version fails. */
		st = rr_crypto_seal(kek, buf, HEAD_BYTES + ext_len + name_len, data, len,
		                    buf + HEAD_BYTES + ext_len + name_len);

		if (st != RR_OK) {
			rr_free(buf);
			return st;
		}
	} else if (len != 0) {
		memcpy(buf + HEAD_BYTES + ext_len + name_len, data, len);
	}

	rr_put_le32(buf + size - 4u, rr_crc32c(buf, size - 4u));

	rr_file_t f = {.fd = -1};
	bool made_dir = false;

	st = rr_dir_create_all(p->dir);
	made_dir = st == RR_OK;

	if (st == RR_OK) {
		st = rr_file_unlink(p->tmp);
		st = (st == RR_OK || st == RR_ERR_NOT_FOUND) ? RR_OK : st;
	}

	if (st == RR_OK) {
		st = rr_file_open(p->tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, buf, size, 0);

		if (st == RR_OK) {
			st = rr_file_sync(&f);
		}

		rr_file_close(&f);
	}

	if (st == RR_OK) {
		st = rr_file_rename(p->tmp, target);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(p->dir);
	}

	if (st != RR_OK && made_dir) {
		rr_file_unlink(p->tmp);
	}

	rr_free(buf);
	return st;
}

rr_status_t rr_extfile_write(const char *base, const char *ext, const char *name, uint32_t version,
                             const uint8_t *kek, const uint8_t *data, size_t len)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, ext, name);

	if (st != RR_OK || name == NULL || version == 0 || len > RR_EXTFILE_MAX_BYTES ||
	    (len != 0 && data == NULL)) {
		return RR_ERR_INVALID;
	}

	st = write_at(&p, p.file, ext, name, version, kek, data, len);

	/* The file has the higher version now, so a marker that stays behind does no harm. */
	if (st == RR_OK) {
		rr_status_t gone = rr_file_unlink(p.tomb);

		RR_UNUSED(gone);
	}

	return st;
}

/* The head and the two names, checked against the names that the caller asked for. */
static bool head_ok(const uint8_t *buf, size_t got, const char *ext, const char *name,
                    uint32_t *version, uint32_t *flags, uint32_t *data_len)
{
	size_t ext_len = strlen(ext);
	size_t name_len = strlen(name);

	if (got < HEAD_BYTES + ext_len + name_len || rr_get_le32(buf) != MAGIC ||
	    rr_get_le32(buf + 4) != FORMAT || rr_get_le32(buf + 8) == 0 ||
	    rr_get_le16(buf + 12) != ext_len || rr_get_le16(buf + 14) != name_len ||
	    (rr_get_le32(buf + 16) & ~FLAG_ENCRYPTED) != 0 ||
	    rr_get_le32(buf + 20) > RR_EXTFILE_MAX_BYTES + RR_SEALED_OVERHEAD ||
	    memcmp(buf + HEAD_BYTES, ext, ext_len) != 0 ||
	    memcmp(buf + HEAD_BYTES + ext_len, name, name_len) != 0) {
		return false;
	}

	*version = rr_get_le32(buf + 8);
	*flags = rr_get_le32(buf + 16);
	*data_len = rr_get_le32(buf + 20);
	return true;
}

/* The version in the head of a file or marker. *found is false when it is not there. */
static rr_status_t head_version(const char *path, const char *ext, const char *name,
                                uint32_t *version, bool *found)
{
	rr_file_t f = {.fd = -1};
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	*found = false;

	if (st == RR_ERR_NOT_FOUND) {
		return RR_OK;
	}

	if (st != RR_OK) {
		return st;
	}

	uint8_t buf[HEAD_BYTES + RR_EXT_NAME_BYTES + RR_EXTFILE_NAME_MAX];
	size_t got = 0;
	uint32_t v = 0;
	uint32_t flags = 0;
	uint32_t data_len = 0;

	st = rr_file_pread(&f, buf, sizeof(buf), 0, &got);
	rr_file_close(&f);

	if (st != RR_OK) {
		return st;
	}

	if (!head_ok(buf, got, ext, name, &v, &flags, &data_len)) {
		return RR_ERR_CORRUPT;
	}

	*version = v;
	*found = true;
	return RR_OK;
}

rr_status_t rr_extfile_version(const char *base, const char *ext, const char *name,
                               uint32_t *version)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, ext, name);
	bool found = false;

	*version = 0;

	if (st != RR_OK || name == NULL) {
		return RR_ERR_INVALID;
	}

	st = head_version(p.file, ext, name, version, &found);

	/* A file wins over a marker: both exist for a moment in a remove, or after a crash in it. */
	if (st == RR_OK && !found) {
		st = head_version(p.tomb, ext, name, version, &found);
	}

	return st;
}

rr_status_t rr_extfile_read(const char *base, const char *ext, const char *name, uint32_t *version,
                            const uint8_t *kek, uint8_t **data, size_t *len)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, ext, name);

	if (st != RR_OK || name == NULL) {
		return RR_ERR_INVALID;
	}

	rr_file_t f = {.fd = -1};

	st = rr_file_open(p.file, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	uint64_t size = 0;

	st = rr_file_size(&f, &size);

	size_t fixed = HEAD_BYTES + strlen(ext) + strlen(name) + 4u;

	if (st == RR_OK && (size < fixed || size > fixed + RR_EXTFILE_MAX_BYTES + RR_SEALED_OVERHEAD)) {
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
		uint32_t v = 0;
		uint32_t flags = 0;
		uint32_t data_len = 0;

		if (got != n || !head_ok(buf, got, ext, name, &v, &flags, &data_len) ||
		    n != fixed + (size_t) data_len || rr_get_le32(buf + n - 4u) != rr_crc32c(buf, n - 4u) ||
		    ((flags & FLAG_ENCRYPTED) != 0 && data_len < RR_SEALED_OVERHEAD)) {
			st = RR_ERR_CORRUPT;
		} else if (((flags & FLAG_ENCRYPTED) != 0) != (kek != NULL)) {
			st = RR_ERR_INVALID;
		} else {
			size_t plain = kek != NULL ? (size_t) data_len - RR_SEALED_OVERHEAD : data_len;
			uint8_t empty = 0;
			uint8_t *out = plain != 0 ? rr_alloc(RR_MEM_TXLOG, plain) : NULL;

			if (plain != 0 && out == NULL) {
				st = RR_ERR_NOMEM;
			} else if (kek != NULL) {
				st = rr_crypto_unseal(kek, buf, fixed - 4u, buf + fixed - 4u, data_len,
				                      out != NULL ? out : &empty);
			} else if (plain != 0) {
				memcpy(out, buf + fixed - 4u, plain);
			}

			if (st == RR_OK) {
				*data = out;
				*len = plain;
				*version = v;
			} else {
				rr_free(out);
			}
		}
	}

	rr_free(buf);
	return st;
}

/* Where the wrapped key is in the file at path: *off, and *size of the file. Only the head is
 * read. */
static rr_status_t file_locate(const char *path, uint64_t *size, size_t *off, bool *sealed)
{
	uint8_t buf[HEAD_BYTES + RR_EXT_NAME_BYTES + RR_EXTFILE_NAME_MAX];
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

	if (got < HEAD_BYTES || rr_get_le32(buf) != MAGIC || rr_get_le32(buf + 4) != FORMAT ||
	    (rr_get_le32(buf + 16) & ~FLAG_ENCRYPTED) != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t ext_len = rr_get_le16(buf + 12);
	size_t name_len = rr_get_le16(buf + 14);
	size_t stored = rr_get_le32(buf + 20);

	if (ext_len == 0 || ext_len >= RR_EXT_NAME_BYTES || name_len == 0 ||
	    name_len > RR_EXTFILE_NAME_MAX || *size != HEAD_BYTES + ext_len + name_len + stored + 4u) {
		return RR_ERR_CORRUPT;
	}

	*sealed = (rr_get_le32(buf + 16) & FLAG_ENCRYPTED) != 0;
	*off = HEAD_BYTES + ext_len + name_len;

	return *sealed && stored < RR_SEALED_OVERHEAD ? RR_ERR_CORRUPT : RR_OK;
}

rr_status_t rr_extfile_wrapped_key(const char *path, uint8_t wrapped[RR_WRAPPED_KEY_BYTES],
                                   bool *sealed)
{
	uint64_t size = 0;
	size_t off = 0;
	rr_file_t f = {.fd = -1};
	rr_status_t st = file_locate(path, &size, &off, sealed);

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

rr_status_t rr_extfile_set_wrapped_key(const char *path,
                                       const uint8_t wrapped[RR_WRAPPED_KEY_BYTES])
{
	uint64_t size = 0;
	size_t off = 0;
	bool sealed = false;
	rr_status_t st = file_locate(path, &size, &off, &sealed);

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

rr_status_t rr_extfile_remove(const char *base, const char *ext, const char *name)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, ext, name);

	if (st != RR_OK || name == NULL) {
		return RR_ERR_INVALID;
	}

	uint32_t version = 0;
	bool found = false;

	st = head_version(p.file, ext, name, &version, &found);

	if (st != RR_OK || !found) {
		return st;
	}

	if (version == UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	/* The marker first: a crash after it leaves both, and the file wins until the replay. */
	st = write_at(&p, p.tomb, ext, name, version + 1u, NULL, NULL, 0);

	if (st == RR_OK) {
		st = rr_file_unlink(p.file);
	}

	return st == RR_OK ? rr_dir_sync(p.dir) : st;
}

typedef struct visit {
	rr_status_t (*fn)(const char *name, void *ctx);
	void *ctx;
} visit_t;

static rr_status_t visit_name(const char *name, void *ctx)
{
	const visit_t *v = ctx;

	return rr_extfile_name_valid(name) ? v->fn(name, v->ctx) : RR_OK;
}

rr_status_t rr_extfile_list(const char *base, const char *ext,
                            rr_status_t (*fn)(const char *name, void *ctx), void *ctx)
{
	paths_t p;
	visit_t v = {fn, ctx};
	rr_status_t st = make_paths(&p, base, ext, NULL);

	if (st != RR_OK || fn == NULL) {
		return RR_ERR_INVALID;
	}

	st = rr_dir_list(p.dir, visit_name, &v);
	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

typedef struct used {
	const char *dir;
	const char *skip;
	uint64_t bytes;
} used_t;

static rr_status_t add_used(const char *name, void *ctx)
{
	used_t *u = ctx;
	char path[PATH_BYTES];
	rr_file_t f = {.fd = -1};
	uint64_t size = 0;

	if (u->skip != NULL && strcmp(name, u->skip) == 0) {
		return RR_OK;
	}

	snprintf(path, sizeof(path), "%s/%s", u->dir, name);

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
		rr_file_close(&f);
	}

	u->bytes += size;
	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}

rr_status_t rr_extfile_used(const char *base, const char *ext, const char *skip, uint64_t *bytes)
{
	paths_t p;
	rr_status_t st = make_paths(&p, base, ext, NULL);

	if (st != RR_OK || bytes == NULL) {
		return RR_ERR_INVALID;
	}

	used_t u = {p.dir, skip, 0};

	st = rr_extfile_list(base, ext, add_used, &u);
	*bytes = st == RR_OK ? u.bytes : 0;
	return st;
}
