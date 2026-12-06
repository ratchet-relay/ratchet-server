/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"

#define LOAD_MAX (64u * 1024u * 1024u)
#define FILE_PATH_MAX (RR_EXT_PATH_MAX + RR_EXT_FILE_NAME_MAX + 8u)
#define TMP_NAME ".write.tmp"

bool rr_ext_file_name_valid(const char *name)
{
	size_t n = name != NULL ? strnlen(name, RR_EXT_FILE_NAME_MAX + 1u) : 0;

	if (n == 0 || n > RR_EXT_FILE_NAME_MAX || name[0] == '.') {
		return false;
	}

	for (size_t i = 0; i < n; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
		      c == '.')) {
			return false;
		}
	}

	return true;
}

static uint64_t quota_of(const ext_slot_t *s)
{
	uint64_t sum = 0;

	for (size_t i = 0; i < s->setting_count; i++) {
		if ((s->settings[i].flags & RR_EXT_SETTING_DISK) != 0) {
			sum += s->settings[i].num;
		}
	}

	return sum;
}

static bool path_of(const ext_slot_t *s, const char *name, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/%s", s->files_dir, name);

	return s->files_dir[0] != '\0' && n > 0 && (size_t) n < cap;
}

static int code_of(rr_status_t st)
{
	return st == RR_ERR_NOT_FOUND ? RR_EXT_FILE_NOT_FOUND : RR_EXT_FILE_IO;
}

/* Only a plain file counts: a link or a folder in the way is refused. */
static rr_status_t plain_file(const char *path)
{
	rr_path_kind_t kind = RR_PATH_FILE;
	rr_status_t st = rr_path_kind(path, &kind);

	return st == RR_OK && kind != RR_PATH_FILE ? RR_ERR_INVALID : st;
}

#define AAD_TAG "RRLF"
#define AAD_MAX (sizeof(AAD_TAG) - 1u + RR_EXT_NAME_MAX + 1u + RR_EXT_FILE_NAME_MAX)

/* The tag, the extension name, a zero byte and the file name: a moved file does not open. */
static size_t aad_of(const ext_slot_t *s, const char *name, char *out)
{
	size_t tag = sizeof(AAD_TAG) - 1u;
	size_t ext = strlen(s->name) + 1u;
	size_t file = strlen(name);

	memcpy(out, AAD_TAG, tag);
	memcpy(out + tag, s->name, ext);
	memcpy(out + tag + ext, name, file);

	return tag + ext + file;
}

bool rr_ext_seal_valid(const rr_ext_seal_t *seal)
{
	return seal != NULL && seal->seal != NULL && seal->open != NULL && seal->overhead != 0 &&
	       seal->overhead <= RR_EXT_SEAL_OVERHEAD_MAX;
}

/* Replace buf (size bytes read from disk) with the plain data. Frees buf. */
static int open_sealed(const ext_slot_t *s, const char *name, uint8_t *buf, size_t size,
                       void **data, size_t *len)
{
	char aad[AAD_MAX];
	size_t plain = size >= s->seal.overhead ? size - s->seal.overhead : 0;
	uint8_t *out = NULL;
	int rc = size >= s->seal.overhead ? 0 : RR_EXT_FILE_IO;

	if (rc == 0) {
		out = rr_alloc(RR_MEM_EXT, plain > 0 ? plain : 1u);
		rc = out != NULL ? 0 : RR_EXT_FILE_IO;
	}

	if (rc == 0 && s->seal.open(s->seal.ctx, aad, aad_of(s, name, aad), buf, size, out) != 0) {
		rc = RR_EXT_FILE_IO;
	}

	rr_free(buf);

	if (rc != 0 || plain == 0) {
		rr_free(out);
		out = NULL;
	}

	if (rc != 0) {
		return rc;
	}

	*data = out;
	*len = plain;
	return 0;
}

static int file_load(void *host_ctx, const char *name, void **data, size_t *len)
{
	ext_slot_t *s = host_ctx;
	char path[FILE_PATH_MAX];

	if (!rr_ext_file_name_valid(name) || data == NULL || len == NULL ||
	    !path_of(s, name, path, sizeof(path))) {
		return RR_EXT_FILE_INVALID;
	}

	rr_status_t st = plain_file(path);

	if (st == RR_ERR_INVALID) {
		return RR_EXT_FILE_INVALID;
	}

	rr_file_t f = {.fd = -1};
	uint64_t size = 0;

	if (st == RR_OK) {
		st = rr_file_open(path, RR_FILE_READ, &f);
	}

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
	}

	uint8_t *buf = NULL;
	size_t got = 0;

	if (st == RR_OK && size > LOAD_MAX) {
		st = RR_ERR_IO;
	}

	if (st == RR_OK && size > 0) {
		buf = rr_alloc(RR_MEM_EXT, (size_t) size);
		st = buf != NULL ? rr_file_pread(&f, buf, (size_t) size, 0, &got) : RR_ERR_NOMEM;
	}

	rr_file_close(&f);

	if (st == RR_OK && got != (size_t) size) {
		st = RR_ERR_IO;
	}

	if (st != RR_OK) {
		rr_free(buf);
		return code_of(st);
	}

	if (s->files_sealed) {
		return open_sealed(s, name, buf, (size_t) size, data, len);
	}

	*data = buf;
	*len = (size_t) size;
	return 0;
}

typedef struct usage {
	const ext_slot_t *slot;
	const char *skip;
	uint64_t used;
} usage_t;

static rr_status_t add_size(const char *name, void *ctx)
{
	usage_t *u = ctx;
	char path[FILE_PATH_MAX];
	rr_file_t f = {.fd = -1};
	uint64_t size = 0;

	if (name[0] == '.' || strcmp(name, u->skip) == 0 ||
	    !path_of(u->slot, name, path, sizeof(path))) {
		return RR_OK;
	}

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
		rr_file_close(&f);
	}

	u->used += size;
	return st;
}

static rr_status_t replace_file(const ext_slot_t *s, const char *path, const void *data, size_t len)
{
	char tmp[FILE_PATH_MAX];
	rr_file_t f = {.fd = -1};

	if (!path_of(s, TMP_NAME, tmp, sizeof(tmp))) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_file_unlink(tmp);

	st = (st == RR_OK || st == RR_ERR_NOT_FOUND) ? RR_OK : st;

	if (st == RR_OK) {
		st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);
	}

	if (st == RR_OK) {
		st = len > 0 ? rr_file_pwrite(&f, data, len, 0) : RR_OK;

		if (st == RR_OK) {
			st = rr_file_sync(&f);
		}

		rr_file_close(&f);
	}

	if (st == RR_OK) {
		st = rr_file_rename(tmp, path);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(s->files_dir);
	}

	if (st != RR_OK) {
		rr_file_unlink(tmp);
	}

	return st;
}

static int file_write(void *host_ctx, const char *name, const void *data, size_t len)
{
	ext_slot_t *s = host_ctx;
	char path[FILE_PATH_MAX];

	if (!rr_ext_file_name_valid(name) || (len != 0 && data == NULL) ||
	    !path_of(s, name, path, sizeof(path))) {
		return RR_EXT_FILE_INVALID;
	}

	size_t extra = s->files_sealed ? s->seal.overhead : 0;

	if (len > quota_of(s) || extra > quota_of(s) - len) {
		return RR_EXT_FILE_QUOTA;
	}

	uint8_t *sealed = NULL;

	if (s->files_sealed) {
		char aad[AAD_MAX];

		sealed = rr_alloc(RR_MEM_EXT, len + extra);

		if (sealed == NULL) {
			return RR_EXT_FILE_IO;
		}

		const void *in = data != NULL ? data : "";

		if (s->seal.seal(s->seal.ctx, aad, aad_of(s, name, aad), in, len, sealed) != 0) {
			rr_free(sealed);
			return RR_EXT_FILE_IO;
		}

		data = sealed;
		len += extra;
	}

	if (rr_mutex_lock(&s->files_mu) != RR_OK) {
		rr_free(sealed);
		return RR_EXT_FILE_IO;
	}

	usage_t u = {.slot = s, .skip = name, .used = 0};
	rr_status_t st = rr_dir_create_all(s->files_dir);
	int rc = 0;

	if (st == RR_OK) {
		st = plain_file(path);
		st = st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	if (st == RR_OK) {
		st = rr_dir_list(s->files_dir, add_size, &u);
	}

	if (st == RR_ERR_INVALID) {
		rc = RR_EXT_FILE_INVALID;
	} else if (st == RR_OK && u.used + len > quota_of(s)) {
		rc = RR_EXT_FILE_QUOTA;
	} else if (st == RR_OK) {
		st = replace_file(s, path, data, len);
		rc = st == RR_OK ? 0 : RR_EXT_FILE_IO;
	} else {
		rc = RR_EXT_FILE_IO;
	}

	rr_mutex_unlock(&s->files_mu);
	rr_free(sealed);
	return rc;
}

static int file_remove(void *host_ctx, const char *name)
{
	ext_slot_t *s = host_ctx;
	char path[FILE_PATH_MAX];

	if (!rr_ext_file_name_valid(name) || !path_of(s, name, path, sizeof(path))) {
		return RR_EXT_FILE_INVALID;
	}

	if (rr_mutex_lock(&s->files_mu) != RR_OK) {
		return RR_EXT_FILE_IO;
	}

	rr_status_t st = rr_file_unlink(path);

	st = st == RR_ERR_NOT_FOUND ? RR_OK : st;

	if (st == RR_OK) {
		st = rr_dir_sync(s->files_dir);
		st = st == RR_ERR_NOT_FOUND ? RR_OK : st;
	}

	rr_mutex_unlock(&s->files_mu);
	return st == RR_OK ? 0 : RR_EXT_FILE_IO;
}

typedef struct visit {
	int (*fn)(void *user, const char *name);
	void *user;
	bool stopped;
} visit_t;

static rr_status_t visit_name(const char *name, void *ctx)
{
	visit_t *v = ctx;

	if (!rr_ext_file_name_valid(name)) {
		return RR_OK;
	}

	if (v->fn(v->user, name) != 0) {
		v->stopped = true;
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

static int file_list(void *host_ctx, int (*visit)(void *user, const char *name), void *user)
{
	ext_slot_t *s = host_ctx;
	visit_t v = {.fn = visit, .user = user, .stopped = false};

	if (visit == NULL || s->files_dir[0] == '\0') {
		return RR_EXT_FILE_INVALID;
	}

	rr_status_t st = rr_dir_list(s->files_dir, visit_name, &v);

	return (st == RR_OK || st == RR_ERR_NOT_FOUND || v.stopped) ? 0 : RR_EXT_FILE_IO;
}

void rr_ext_files_init(ext_slot_t *slot, const char *base_dir, const rr_ext_seal_t *seal)
{
	slot->files_mu_ready = rr_mutex_init(&slot->files_mu) == RR_OK;

	if (seal != NULL) {
		slot->seal = *seal;
		slot->files_sealed = true;
	}

	if (base_dir != NULL) {
		int n = snprintf(slot->files_dir, sizeof(slot->files_dir), "%s/extensions/%s/local",
		                 base_dir, slot->name);

		if (n < 0 || (size_t) n >= sizeof(slot->files_dir)) {
			slot->files_dir[0] = '\0';
		}
	}
}

void rr_ext_files_destroy(ext_slot_t *slot)
{
	if (slot->files_mu_ready) {
		rr_mutex_destroy(&slot->files_mu);
		slot->files_mu_ready = false;
	}
}

void rr_ext_files_fill(rr_ext_host_t *host)
{
	host->file_load = file_load;
	host->file_write = file_write;
	host->file_remove = file_remove;
	host->file_list = file_list;
}
