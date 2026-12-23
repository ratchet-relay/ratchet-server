/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/extfile_payload.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/server/snapshot.h"
#include "ratchet/server/snapshot_recv.h"
#include "ratchet/storage/extblob.h"
#include "ratchet/storage/extfile.h"
#include "ratchet/storage/segment_files.h"
#include "server_snapshot_internal.h"

#define PATH_BYTES 1024u
#define RECORD_MAX (2u + 0xffffu + 8u + 1u + RR_KEY_BYTES)
#define TOMB_PREFIX ".tomb-"
#define BLOB_FILE "state.ext"
#define META_FILE "meta.mta"
/* A staged file is a head, two names, the sealed overhead, at most 4 MB of data and a CRC. */
#define STAGED_MAX (4u * 1024u * 1024u + 1024u)

_Static_assert(RR_EXT_BLOB_MAX_BYTES == 4u * 1024u * 1024u, "staged file limit follows the blob");
_Static_assert(RR_EXTFILE_MAX_BYTES == 4u * 1024u * 1024u, "staged file limit follows the file");

typedef enum {
	ST_HEAD,
	ST_META,
	ST_REC_LEN,
	ST_REC_BODY,
	ST_REC_DEK,
	ST_SEG_HEAD,
	ST_DATA,
	ST_END
} state_t;

typedef enum { KIND_SEGMENT, KIND_BLOB, KIND_FILE } kind_t;

struct rr_snapshot_recv {
	char dir[RR_SNAPSHOT_RECV_DIR_MAX + 1u];
	char topics[RR_SNAPSHOT_RECV_TOPICS_MAX + 1u];
	uint32_t group_id;
	uint8_t kek[RR_KEY_BYTES];
	bool has_kek;
	state_t state;
	rr_status_t failed; /* RR_OK until the first error */
	uint64_t next_offset;

	uint64_t index;
	uint64_t term;
	uint64_t meta_len;
	uint32_t file_count;
	uint32_t files_seen;
	rr_meta_t meta;
	bool meta_loaded;

	uint8_t acc[RECORD_MAX]; /* head, record or segment header being collected */
	size_t acc_len;
	size_t need;

	rr_file_t file; /* the file that is being written */
	bool file_open;
	char path[PATH_BYTES];
	uint64_t file_len;
	uint64_t file_pos;
	uint32_t file_crc; /* CRC32C of a staged file without its last 4 bytes, so far */
	kind_t kind;
	uint8_t flags;
	uint8_t dek[RR_KEY_BYTES];
	uint32_t seg_topic_id;
	uint64_t seg_base;
	const char *seg_topic; /* the name in meta, for the log */
	uint32_t seg_part;
};

static rr_status_t fail(rr_snapshot_recv_t *r, rr_status_t st, const char *why)
{
	RR_LOG_ERROR("snapshot receive: %s (staging = %s, offset = %llu, status %d)", why, r->dir,
	             (unsigned long long) r->next_offset, (int) st);
	r->failed = st;

	if (r->file_open) {
		rr_file_close(&r->file);
		r->file_open = false;
	}

	return st;
}

void rr_snapshot_recv_wipe(const char *dir)
{
	char path[PATH_BYTES];

	if (snprintf(path, sizeof(path), "%s", dir) < (int) sizeof(path)) {
		rr_srvsnap_remove_tree(path);
	}
}

rr_status_t rr_snapshot_recv_open(const char *dir, const char *topics, uint32_t group_id,
                                  const uint8_t *kek, rr_snapshot_recv_t **out)
{
	if (dir == NULL || dir[0] == '\0' || strlen(dir) > RR_SNAPSHOT_RECV_DIR_MAX ||
	    (topics != NULL && (topics[0] == '\0' || strlen(topics) > RR_SNAPSHOT_RECV_TOPICS_MAX))) {
		return RR_ERR_INVALID;
	}

	rr_snapshot_recv_t *r = RR_NEW(RR_MEM_SNAPSHOT, rr_snapshot_recv_t);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	memset(r, 0, sizeof(*r));
	memcpy(r->dir, dir, strlen(dir) + 1u);

	if (topics != NULL) {
		memcpy(r->topics, topics, strlen(topics) + 1u);
	} else {
		snprintf(r->topics, sizeof(r->topics), "%s/topics", dir);
	}

	r->group_id = group_id;
	r->state = ST_HEAD;
	r->need = RR_SNAPSHOT_HEAD_BYTES;

	if (kek != NULL) {
		memcpy(r->kek, kek, RR_KEY_BYTES);
		r->has_kek = true;
	}

	rr_snapshot_recv_wipe(r->topics);
	rr_snapshot_recv_wipe(dir);

	rr_status_t st = rr_dir_create_all(dir);

	if (st == RR_OK) {
		st = rr_dir_create_all(r->topics);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot receive: cannot make the staging folders (staging = %s, "
		             "topics = %s), status %d",
		             dir, r->topics, (int) st);
		rr_snapshot_recv_close(r);

		return st;
	}

	*out = r;

	return RR_OK;
}

void rr_snapshot_recv_close(rr_snapshot_recv_t *r)
{
	if (r == NULL) {
		return;
	}

	if (r->file_open) {
		rr_file_close(&r->file);
	}

	if (r->meta_loaded) {
		rr_meta_free(&r->meta);
	}

	rr_crypto_cleanse(r->kek, sizeof(r->kek));
	rr_crypto_cleanse(r->dek, sizeof(r->dek));
	rr_free(r);
}

uint64_t rr_snapshot_recv_next_offset(const rr_snapshot_recv_t *r)
{
	return r->next_offset;
}

bool rr_snapshot_recv_done(const rr_snapshot_recv_t *r)
{
	return r->state == ST_END && r->failed == RR_OK;
}

uint64_t rr_snapshot_recv_index(const rr_snapshot_recv_t *r)
{
	return r->index;
}

uint64_t rr_snapshot_recv_term(const rr_snapshot_recv_t *r)
{
	return r->term;
}

const rr_meta_t *rr_snapshot_recv_meta(const rr_snapshot_recv_t *r)
{
	return r->meta_loaded ? &r->meta : NULL;
}

/* Make the folders above path (the part after the last '/'). */
static rr_status_t make_parent(const char *path)
{
	char dir[PATH_BYTES];
	const char *slash = strrchr(path, '/');

	if (slash == NULL || (size_t) (slash - path) >= sizeof(dir)) {
		return RR_ERR_INVALID;
	}

	memcpy(dir, path, (size_t) (slash - path));
	dir[slash - path] = '\0';

	return rr_dir_create_all(dir);
}

/* Create the file for a record. An existing file is a repeated path in the stream. */
static rr_status_t open_new(rr_snapshot_recv_t *r)
{
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (rr_path_kind(r->path, &kind) == RR_OK) {
		return fail(r, RR_ERR_CORRUPT, "a path is listed twice");
	}

	rr_status_t st = make_parent(r->path);

	if (st == RR_OK) {
		st = rr_file_open(r->path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL,
		                  &r->file);
	}

	if (st != RR_OK) {
		return fail(r, st, "cannot create a file");
	}

	r->file_open = true;
	r->file_pos = 0;

	return RR_OK;
}

static rr_status_t write_at(rr_snapshot_recv_t *r, const uint8_t *buf, size_t n)
{
	rr_status_t st = rr_file_pwrite(&r->file, buf, n, r->file_pos);

	if (st != RR_OK) {
		return fail(r, st, "cannot write a file");
	}

	r->file_pos += n;

	return RR_OK;
}

static rr_status_t start_head(rr_snapshot_recv_t *r)
{
	const uint8_t *h = r->acc;

	if (rr_get_le32(h) != RR_SNAPSHOT_MAGIC || rr_get_le32(h + 40) != rr_crc32c(h, 40)) {
		return fail(r, RR_ERR_CORRUPT, "bad head (magic or CRC)");
	}

	if (rr_get_le32(h + 4) != RR_SNAPSHOT_VERSION) {
		return fail(r, RR_ERR_CORRUPT, "bad head (version)");
	}

	if (rr_get_le32(h + 36) != r->group_id) {
		return fail(r, RR_ERR_INVALID, "the snapshot is from another group");
	}

	r->index = rr_get_le64(h + 8);
	r->term = rr_get_le64(h + 16);
	r->meta_len = rr_get_le64(h + 24);
	r->file_count = rr_get_le32(h + 32);

	if (r->index == 0 || r->term == 0 || r->meta_len == 0 || r->meta_len > RR_META_MAX_BYTES) {
		return fail(r, RR_ERR_CORRUPT, "bad head (index, term or meta length)");
	}

	if (r->file_count > RR_SNAPSHOT_FILES_MAX) {
		return fail(r, RR_ERR_LIMIT, "too many files in the snapshot");
	}

	if (snprintf(r->path, sizeof(r->path), "%s/%s", r->dir, META_FILE) >= (int) sizeof(r->path)) {
		return fail(r, RR_ERR_INVALID, "the staging folder name is too long");
	}

	r->file_len = r->meta_len;
	r->state = ST_META;

	return open_new(r);
}

/* The meta is complete: sync it, load it and check that it is the checkpoint of the head. */
static rr_status_t finish_meta(rr_snapshot_recv_t *r)
{
	rr_status_t st = rr_file_sync(&r->file);

	rr_file_close(&r->file);
	r->file_open = false;

	if (st != RR_OK) {
		return fail(r, st, "cannot sync meta.mta");
	}

	st = rr_meta_load(r->dir, r->group_id, &r->meta);
	r->meta_loaded = st == RR_OK;

	if (st != RR_OK) {
		rr_meta_free(&r->meta);

		return fail(r, st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st, "meta.mta does not load");
	}

	if (r->meta.applied_index != r->index) {
		return fail(r, RR_ERR_CORRUPT, "meta.mta is not at the index of the head");
	}

	r->state = r->file_count == 0 ? ST_END : ST_REC_LEN;
	r->need = 2;
	r->acc_len = 0;

	return RR_OK;
}

/* Digits of a canonical number: no leading zero, at most 10 digits, 1 to UINT32_MAX. */
static bool parse_id(const char *s, size_t len, uint32_t *out)
{
	uint64_t v = 0;

	if (len == 0 || len > 10 || s[0] == '0') {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return false;
		}

		v = v * 10u + (uint64_t) (s[i] - '0');
	}

	*out = (uint32_t) v;

	return v <= UINT32_MAX;
}

/* A staged path: extensions/<ext>/topics/<id>/state.ext or extensions/<ext>/global/<name>. */
static bool staged_path_ok(const char *p, size_t len, kind_t *kind)
{
	static const char prefix[] = "extensions/";
	char ext[RR_EXT_NAME_BYTES];
	const char *rest = NULL;
	size_t plen = sizeof(prefix) - 1u;

	if (len <= plen || memcmp(p, prefix, plen) != 0) {
		return false;
	}

	const char *slash = memchr(p + plen, '/', len - plen);

	if (slash == NULL || (size_t) (slash - (p + plen)) >= sizeof(ext)) {
		return false;
	}

	memcpy(ext, p + plen, (size_t) (slash - (p + plen)));
	ext[slash - (p + plen)] = '\0';
	rest = slash + 1;

	if (!rr_ext_name_valid(ext)) {
		return false;
	}

	size_t rest_len = len - (size_t) (rest - p);

	if (rest_len > 7 && memcmp(rest, "topics/", 7) == 0) {
		const char *id = rest + 7;
		const char *end = memchr(id, '/', rest_len - 7);
		uint32_t v = 0;

		if (end == NULL || !parse_id(id, (size_t) (end - id), &v)) {
			return false;
		}

		size_t left = len - (size_t) (end + 1 - p);

		*kind = KIND_BLOB;

		return left == sizeof(BLOB_FILE) - 1u && memcmp(end + 1, BLOB_FILE, left) == 0;
	}

	if (rest_len > 7 && memcmp(rest, "global/", 7) == 0) {
		char name[RR_EXTFILE_NAME_MAX + 1u];
		const char *n = rest + 7;
		size_t n_len = rest_len - 7;

		if (n_len > sizeof(TOMB_PREFIX) - 1u &&
		    memcmp(n, TOMB_PREFIX, sizeof(TOMB_PREFIX) - 1u) == 0) {
			n += sizeof(TOMB_PREFIX) - 1u;
			n_len -= sizeof(TOMB_PREFIX) - 1u;
		}

		if (n_len >= sizeof(name)) {
			return false;
		}

		memcpy(name, n, n_len);
		name[n_len] = '\0';
		*kind = KIND_FILE;

		return rr_extfile_name_valid(name);
	}

	return false;
}

/* A segment path: <topic>/<5 digit partition>/<20 digit base>.prt, the topic as meta lists it. */
static rr_status_t segment_path(rr_snapshot_recv_t *r, const char *p, size_t len)
{
	const char *s1 = memchr(p, '/', len);
	const char *s2 = s1 != NULL ? memchr(s1 + 1, '/', len - (size_t) (s1 + 1 - p)) : NULL;
	char part[16];
	char base[RR_SEGMENT_NAME_BYTES];

	if (s1 == NULL || s2 == NULL || s1 == p || (size_t) (s2 - s1 - 1) >= sizeof(part) ||
	    len - (size_t) (s2 + 1 - p) >= sizeof(base)) {
		return RR_ERR_CORRUPT;
	}

	memcpy(part, s1 + 1, (size_t) (s2 - s1 - 1));
	part[s2 - s1 - 1] = '\0';
	memcpy(base, s2 + 1, len - (size_t) (s2 + 1 - p));
	base[len - (size_t) (s2 + 1 - p)] = '\0';

	if (!rr_segment_part_parse(part, &r->seg_part) || !rr_segment_file_parse(base, &r->seg_base)) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < r->meta.topic_count; i++) {
		const rr_meta_topic_t *t = &r->meta.topics[i];

		if (strlen(t->name) == (size_t) (s1 - p) && memcmp(t->name, p, (size_t) (s1 - p)) == 0) {
			if (r->seg_part >= t->partition_count) {
				return RR_ERR_CORRUPT;
			}

			r->seg_topic_id = t->topic_id;
			r->seg_topic = t->name;
			r->kind = KIND_SEGMENT;

			return RR_OK;
		}
	}

	return RR_ERR_CORRUPT;
}

/* The record is complete in acc: check it, make the file and move to its first state. */
static rr_status_t start_file(rr_snapshot_recv_t *r)
{
	size_t plen = rr_get_le16(r->acc);
	const char *p = (const char *) r->acc + 2;
	uint64_t length = rr_get_le64(r->acc + 2 + plen);
	bool staged = (r->flags & RR_SNAPSHOT_FILE_STAGED) != 0;
	int w = 0;

	if (memchr(p, '\0', plen) != NULL) {
		return fail(r, RR_ERR_CORRUPT, "a path has a zero byte");
	}

	if ((r->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0) {
		memcpy(r->dek, r->acc + 2 + plen + 9, RR_KEY_BYTES);
	}

	if (staged) {
		if (!staged_path_ok(p, plen, &r->kind) || length < 24u || length > STAGED_MAX) {
			return fail(r, RR_ERR_CORRUPT, "bad staged file (path or length)");
		}

		w = snprintf(r->path, sizeof(r->path), "%s/%.*s", r->dir, (int) plen, p);
	} else {
		if (segment_path(r, p, plen) != RR_OK || length < RR_FILE_HEADER_BYTES) {
			return fail(r, RR_ERR_CORRUPT, "bad segment file (path or length)");
		}

		w = snprintf(r->path, sizeof(r->path), "%s/%.*s", r->topics, (int) plen, p);
	}

	if (w < 0 || (size_t) w >= sizeof(r->path)) {
		return fail(r, RR_ERR_INVALID, "a path is too long");
	}

	if ((r->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0 && !r->has_kek) {
		return fail(r, RR_ERR_INVALID, "an encrypted file needs a KEK (kek_path is not set)");
	}

	r->file_len = length;
	r->file_crc = 0;
	r->files_seen++;
	r->acc_len = 0;

	rr_status_t st = open_new(r);

	if (st != RR_OK) {
		return st;
	}

	r->state = r->kind == KIND_SEGMENT ? ST_SEG_HEAD : ST_DATA;
	r->need = RR_FILE_HEADER_BYTES;

	return RR_OK;
}

/* The first 128 bytes of a segment file: check the header and swap in the key of this node. */
static rr_status_t finish_seg_head(rr_snapshot_recv_t *r)
{
	rr_file_header_t h;
	uint8_t raw[RR_FILE_HEADER_BYTES];
	bool want_enc = (r->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0;
	const rr_meta_topic_t *t = NULL;

	for (size_t i = 0; i < r->meta.topic_count; i++) {
		if (r->meta.topics[i].topic_id == r->seg_topic_id) {
			t = &r->meta.topics[i];
		}
	}

	if (rr_file_header_decode(r->acc, &h) != RR_OK || h.type != RR_FILE_TYPE_SEGMENT ||
	    h.topic_id != r->seg_topic_id || h.base_offset != r->seg_base || t == NULL ||
	    ((h.flags & RR_FILE_FLAG_ENCRYPTED) != 0) != want_enc || want_enc != (t->encrypted != 0)) {
		RR_LOG_ERROR("snapshot receive: a segment header does not match its path or topic (topic = "
		             "%s, partition = %u)",
		             r->seg_topic, (unsigned) r->seg_part);

		return fail(r, RR_ERR_CORRUPT, "bad segment header");
	}

	if (want_enc) {
		rr_status_t st = rr_crypto_wrap_key(r->kek, r->dek, h.wrapped_dek);

		if (st != RR_OK) {
			return fail(r, st, "cannot wrap a key");
		}

		rr_file_header_encode(&h, raw);
		memcpy(r->acc, raw, sizeof(raw));
	}

	rr_crypto_cleanse(r->dek, sizeof(r->dek));

	return write_at(r, r->acc, RR_FILE_HEADER_BYTES);
}

/* All bytes of a file are in. A staged file gets its head checked and its key swapped. */
static rr_status_t finish_file(rr_snapshot_recv_t *r)
{
	bool want_enc = (r->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0;
	rr_status_t st = RR_OK;

	if (r->kind == KIND_SEGMENT) {
		st = rr_file_sync(&r->file);
		rr_file_close(&r->file);
		r->file_open = false;

		return st != RR_OK ? fail(r, st, "cannot sync a segment file") : RR_OK;
	}

	uint8_t tail[4];
	size_t got = 0;

	st = rr_file_pread(&r->file, tail, sizeof(tail), r->file_len - sizeof(tail), &got);
	rr_file_close(&r->file);
	r->file_open = false;

	if (st != RR_OK) {
		return fail(r, st, "cannot read a staged file back");
	}

	if (got != sizeof(tail) || rr_get_le32(tail) != r->file_crc) {
		return fail(r, RR_ERR_CORRUPT, "bad staged file (CRC)");
	}

	uint8_t wrapped[RR_WRAPPED_KEY_BYTES];
	bool sealed = false;

	st = r->kind == KIND_BLOB ? rr_extblob_wrapped_key(r->path, wrapped, &sealed)
	                          : rr_extfile_wrapped_key(r->path, wrapped, &sealed);

	if (st != RR_OK || sealed != want_enc) {
		return fail(r, RR_ERR_CORRUPT, "bad staged file (head or encryption flag)");
	}

	if (!sealed) {
		rr_file_t f;

		st = rr_file_open(r->path, RR_FILE_WRITE, &f);

		if (st == RR_OK) {
			st = rr_file_sync(&f);
			rr_file_close(&f);
		}

		return st != RR_OK ? fail(r, st, "cannot sync a staged file") : RR_OK;
	}

	st = rr_crypto_wrap_key(r->kek, r->dek, wrapped);
	rr_crypto_cleanse(r->dek, sizeof(r->dek));

	if (st == RR_OK) {
		st = r->kind == KIND_BLOB ? rr_extblob_set_wrapped_key(r->path, wrapped)
		                          : rr_extfile_set_wrapped_key(r->path, wrapped);
	}

	return st != RR_OK ? fail(r, st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st,
	                          "cannot wrap the key of a staged file (bad CRC or head)")
	                   : RR_OK;
}

/* Copy bytes into acc until need is reached. Returns true when acc is complete. */
static bool collect(rr_snapshot_recv_t *r, const uint8_t **p, size_t *n)
{
	size_t take = r->need - r->acc_len;

	if (take > *n) {
		take = *n;
	}

	memcpy(r->acc + r->acc_len, *p, take);
	r->acc_len += take;
	*p += take;
	*n -= take;

	return r->acc_len == r->need;
}

static rr_status_t step_record(rr_snapshot_recv_t *r)
{
	switch (r->state) {
		case ST_REC_LEN:
			if (rr_get_le16(r->acc) == 0) {
				return fail(r, RR_ERR_CORRUPT, "a record has an empty path");
			}

			r->need = 2u + rr_get_le16(r->acc) + 9u;
			r->state = ST_REC_BODY;

			return RR_OK;

		case ST_REC_BODY:
			r->flags = r->acc[r->need - 1u];

			if ((r->flags & ~(RR_SNAPSHOT_FILE_ENCRYPTED | RR_SNAPSHOT_FILE_STAGED)) != 0) {
				return fail(r, RR_ERR_CORRUPT, "a record has an unknown flag");
			}

			if ((r->flags & RR_SNAPSHOT_FILE_ENCRYPTED) != 0) {
				r->need += RR_KEY_BYTES;
				r->state = ST_REC_DEK;

				return RR_OK;
			}

			return start_file(r);

		default:
			return start_file(r);
	}
}

static rr_status_t write_data(rr_snapshot_recv_t *r, const uint8_t **p, size_t *n)
{
	uint64_t left = r->file_len - r->file_pos;
	size_t take = left < *n ? (size_t) left : *n;
	uint64_t body_left = r->file_len - 4u > r->file_pos ? r->file_len - 4u - r->file_pos : 0;
	rr_status_t st = write_at(r, *p, take);

	if (st != RR_OK) {
		return st;
	}

	if (r->state == ST_DATA && r->kind != KIND_SEGMENT) {
		r->file_crc =
		    rr_crc32c_update(r->file_crc, *p, body_left < take ? (size_t) body_left : take);
	}

	*p += take;
	*n -= take;

	if (r->file_pos < r->file_len) {
		return RR_OK;
	}

	if (r->state == ST_META) {
		return finish_meta(r);
	}

	st = finish_file(r);

	if (st != RR_OK) {
		return st;
	}

	r->state = r->files_seen == r->file_count ? ST_END : ST_REC_LEN;
	r->need = 2;
	r->acc_len = 0;

	return RR_OK;
}

static rr_status_t consume(rr_snapshot_recv_t *r, const uint8_t *p, size_t n)
{
	while (n > 0) {
		rr_status_t st = RR_OK;

		switch (r->state) {
			case ST_END:
				return fail(r, RR_ERR_CORRUPT, "bytes after the end of the stream");

			case ST_META:
			case ST_DATA:
				st = write_data(r, &p, &n);
				break;

			case ST_SEG_HEAD:
				if (collect(r, &p, &n)) {
					st = finish_seg_head(r);

					if (st == RR_OK) {
						r->acc_len = 0;
						r->state = ST_DATA;

						if (r->file_pos == r->file_len) {
							st = write_data(r, &p, &n);
						}
					}
				}

				break;

			default:
				if (collect(r, &p, &n)) {
					st = r->state == ST_HEAD ? start_head(r) : step_record(r);
					r->acc_len = r->state == ST_REC_BODY || r->state == ST_REC_DEK ? r->acc_len : 0;
				}

				break;
		}

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

rr_status_t rr_snapshot_recv_feed(rr_snapshot_recv_t *r, uint64_t offset, const uint8_t *chunk,
                                  size_t len, bool last)
{
	if (r->failed != RR_OK) {
		return r->failed;
	}

	if (offset != r->next_offset) {
		return RR_ERR_CONFLICT;
	}

	rr_status_t st = consume(r, chunk, len);

	if (st != RR_OK) {
		return st;
	}

	r->next_offset += len;

	if (last && r->state != ST_END) {
		return fail(r, RR_ERR_CORRUPT, "the stream ends before its last file");
	}

	return RR_OK;
}
