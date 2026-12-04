#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/extblob.h"
#include "ratchet/storage/extfile.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

#define STAGE_DIR "snapshot-stage"
#define STAGE_PATH_MAX 1024u
#define WALK_DEPTH_MAX 6u
#define GLOBAL_TMP ".write.tmp"

typedef rr_status_t (*file_fn)(const char *rel, void *ctx);

typedef struct walk {
	char root[STAGE_PATH_MAX];
	char rel[STAGE_PATH_MAX];
	unsigned depth;
	file_fn fn;
	void *ctx;
} walk_t;

static rr_status_t walk_dir(const char *root, const char *rel, unsigned depth, file_fn fn,
                            void *ctx);

static rr_status_t walk_entry(const char *name, void *ctx)
{
	const walk_t *w = ctx;
	char rel[STAGE_PATH_MAX];
	char path[STAGE_PATH_MAX];
	rr_path_kind_t kind = RR_PATH_OTHER;
	int a = snprintf(rel, sizeof(rel), "%s%s%s", w->rel, w->rel[0] != '\0' ? "/" : "", name);
	int b = snprintf(path, sizeof(path), "%s/%s", w->root, rel);

	if (a < 0 || (size_t) a >= sizeof(rel) || b < 0 || (size_t) b >= sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_path_kind(path, &kind);

	if (st != RR_OK) {
		return st;
	}

	if (kind == RR_PATH_DIR) {
		return w->depth + 1 > WALK_DEPTH_MAX ? RR_ERR_LIMIT
		                                     : walk_dir(w->root, rel, w->depth + 1, w->fn, w->ctx);
	}

	return kind == RR_PATH_FILE ? w->fn(rel, w->ctx) : RR_OK;
}

/* Call fn for every regular file under root/rel. A symbolic link is skipped. */
static rr_status_t walk_dir(const char *root, const char *rel, unsigned depth, file_fn fn,
                            void *ctx)
{
	walk_t w;
	char path[STAGE_PATH_MAX];

	if (snprintf(w.root, sizeof(w.root), "%s", root) >= (int) sizeof(w.root) ||
	    snprintf(w.rel, sizeof(w.rel), "%s", rel) >= (int) sizeof(w.rel) ||
	    snprintf(path, sizeof(path), "%s%s%s", root, rel[0] != '\0' ? "/" : "", rel) >=
	        (int) sizeof(path)) {
		return RR_ERR_INVALID;
	}

	w.depth = depth;
	w.fn = fn;
	w.ctx = ctx;

	return rr_dir_list(path, walk_entry, &w);
}

static rr_status_t stage_root(const struct rr_server *srv, char *out, size_t cap)
{
	return snprintf(out, cap, "%s/" STAGE_DIR, srv->cfg.global.datadir) >= (int) cap
	           ? RR_ERR_INVALID
			   : RR_OK;
}

rr_status_t rr_srvsnap_stage_path(const struct rr_server *srv, uint64_t index, char *out,
                                  size_t cap)
{
	return snprintf(out, cap, "%s/" STAGE_DIR "/%llu", srv->cfg.global.datadir,
	                (unsigned long long) index) >= (int) cap
	           ? RR_ERR_INVALID
			   : RR_OK;
}

/* A replicated file: extensions/<ext>/topics/<id>/state.ext or extensions/<ext>/global/<name>. */
static bool replicated(const char *rel)
{
	const char *p = rel;

	if (strncmp(p, "extensions/", 11) != 0 || (p = strchr(p + 11, '/')) == NULL) {
		return false;
	}

	p++;

	if (strncmp(p, "topics/", 7) == 0) {
		const char *tail = strchr(p + 7, '/');

		return tail != NULL && strcmp(tail + 1, "state.ext") == 0;
	}

	if (strncmp(p, "global/", 7) == 0) {
		return strchr(p + 7, '/') == NULL && strcmp(p + 7, GLOBAL_TMP) != 0;
	}

	return false;
}

typedef struct link_ctx {
	char src_root[STAGE_PATH_MAX];
	char dst_root[STAGE_PATH_MAX];
	size_t count;
} link_ctx_t;

static rr_status_t make_parent(const char *path)
{
	char dir[STAGE_PATH_MAX];
	const char *slash = strrchr(path, '/');

	if (slash == NULL || (size_t) (slash - path) >= sizeof(dir)) {
		return RR_ERR_INVALID;
	}

	memcpy(dir, path, (size_t) (slash - path));
	dir[slash - path] = '\0';

	return rr_dir_create_all(dir);
}

static rr_status_t link_one(const char *rel, void *ctx)
{
	link_ctx_t *c = ctx;
	char src[STAGE_PATH_MAX];
	char dst[STAGE_PATH_MAX];

	if (!replicated(rel)) {
		return RR_OK;
	}

	if (snprintf(src, sizeof(src), "%s/%s", c->src_root, rel) >= (int) sizeof(src) ||
	    snprintf(dst, sizeof(dst), "%s/%s", c->dst_root, rel) >= (int) sizeof(dst)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = make_parent(dst);

	if (st == RR_OK) {
		st = rr_file_link(src, dst);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot: cannot link %s into the stage, status %d", src, (int) st);

		return st;
	}

	c->count++;

	return RR_OK;
}

static rr_status_t remove_entry(const char *name, void *ctx);

void rr_srvsnap_remove_tree(char *path)
{
	rr_path_kind_t kind = RR_PATH_OTHER;

	if (rr_path_kind(path, &kind) != RR_OK) {
		return;
	}

	if (kind != RR_PATH_DIR) {
		(void) rr_file_unlink(path);

		return;
	}

	(void) rr_dir_list(path, remove_entry, path);
	(void) rr_dir_remove(path);
}

static rr_status_t remove_entry(const char *name, void *ctx)
{
	char child[STAGE_PATH_MAX];

	if (snprintf(child, sizeof(child), "%s/%s", (const char *) ctx, name) < (int) sizeof(child)) {
		rr_srvsnap_remove_tree(child);
	}

	return RR_OK;
}

typedef struct keep {
	const char *root;
	char a[24];
	char b[24];
} keep_t;

static rr_status_t clean_entry(const char *name, void *ctx)
{
	const keep_t *k = ctx;
	char path[STAGE_PATH_MAX];

	if (strcmp(name, k->a) == 0 || strcmp(name, k->b) == 0) {
		return RR_OK;
	}

	if (snprintf(path, sizeof(path), "%s/%s", k->root, name) < (int) sizeof(path)) {
		rr_srvsnap_remove_tree(path);
	}

	return RR_OK;
}

void rr_srvsnap_stage_clean(struct rr_server *srv)
{
	char root[STAGE_PATH_MAX];
	keep_t k = {.root = root};

	if (srv->cfg.global.datadir[0] == '\0' || stage_root(srv, root, sizeof(root)) != RR_OK) {
		return;
	}

	snprintf(k.a, sizeof(k.a), "%llu", (unsigned long long) srv->stage_index);
	snprintf(k.b, sizeof(k.b), "%llu",
	         (unsigned long long) (srv->data.snap != NULL ? srv->data.snap->index : 0));
	(void) rr_dir_list(root, clean_entry, &k);
}

void rr_srvsnap_stage_wipe(struct rr_server *srv)
{
	char root[STAGE_PATH_MAX];

	if (srv->cfg.global.datadir[0] != '\0' && stage_root(srv, root, sizeof(root)) == RR_OK) {
		rr_srvsnap_remove_tree(root);
	}

	srv->stage_index = 0;
}

rr_status_t rr_srvsnap_stage(struct rr_server *srv, uint64_t index)
{
	link_ctx_t c;

	if (srv->stage_index == index) {
		return RR_OK;
	}

	if (srv->cfg.global.datadir[0] == '\0') {
		RR_LOG_ERROR("snapshot: no datadir, so the extension files cannot be staged");

		return RR_ERR_INVALID;
	}

	memset(&c, 0, sizeof(c));

	if (snprintf(c.src_root, sizeof(c.src_root), "%s", srv->cfg.global.datadir) >=
	        (int) sizeof(c.src_root) ||
	    rr_srvsnap_stage_path(srv, index, c.dst_root, sizeof(c.dst_root)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_srvsnap_remove_tree(c.dst_root);

	rr_status_t st = walk_dir(c.src_root, "extensions", 0, link_one, &c);

	/* No extension folder means no extension files: that is not a failure. */
	if (st == RR_ERR_NOT_FOUND && c.count == 0) {
		st = RR_OK;
	}

	if (st != RR_OK) {
		rr_srvsnap_remove_tree(c.dst_root);
		RR_LOG_ERROR("snapshot: cannot stage the extension files for index %llu (datadir = %s), "
		             "status %d",
		             (unsigned long long) index, srv->cfg.global.datadir, (int) st);

		return st;
	}

	srv->stage_index = index;
	rr_srvsnap_stage_clean(srv);

	return RR_OK;
}

typedef struct add_ctx {
	const struct rr_server *srv;
	rr_snapshot_t *s;
	char root[STAGE_PATH_MAX];
} add_ctx_t;

/* A sealed file is under the KEK of this node: send its unwrapped key so a joiner can re-wrap. */
static rr_status_t add_staged(const add_ctx_t *a, const char *path, const char *rel, uint64_t size)
{
	static const char blob_name[] = "/state.ext";
	size_t len = strlen(rel);
	bool blob = len >= sizeof(blob_name) - 1u &&
	            strcmp(rel + len - (sizeof(blob_name) - 1u), blob_name) == 0;
	uint8_t wrapped[RR_WRAPPED_KEY_BYTES];
	uint8_t dek[RR_KEY_BYTES];
	bool sealed = false;
	rr_status_t st = blob ? rr_extblob_wrapped_key(path, wrapped, &sealed)
	                      : rr_extfile_wrapped_key(path, wrapped, &sealed);

	if (st == RR_OK && sealed) {
		st = a->srv->has_kek ? rr_crypto_unwrap_key(a->srv->kek, wrapped, dek) : RR_ERR_INVALID;
	}

	if (st != RR_OK) {
		rr_crypto_cleanse(dek, sizeof(dek));
		RR_LOG_ERROR("snapshot: cannot read the key of the staged file %s, status %d", path,
		             (int) st);

		return st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st;
	}

	st = rr_srvsnap_add_file(a->s, rel, size, RR_SNAPSHOT_FILE_STAGED, sealed ? dek : NULL);
	rr_crypto_cleanse(dek, sizeof(dek));

	return st;
}

static rr_status_t add_one(const char *rel, void *ctx)
{
	add_ctx_t *a = ctx;
	char path[STAGE_PATH_MAX];
	uint64_t size = 0;
	rr_file_t f;

	if (snprintf(path, sizeof(path), "%s/%s", a->root, rel) >= (int) sizeof(path)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st == RR_OK) {
		st = rr_file_size(&f, &size);
		rr_file_close(&f);
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("snapshot: cannot open the staged file %s, status %d", path, (int) st);

		return st == RR_ERR_NOT_FOUND ? RR_ERR_CORRUPT : st;
	}

	return add_staged(a, path, rel, size);
}

rr_status_t rr_srvsnap_stage_add(const struct rr_server *srv, rr_snapshot_t *s)
{
	add_ctx_t a;

	if (srv->stage_index != s->index) {
		RR_LOG_ERROR("snapshot: the staged extension files are at index %llu, the snapshot "
		             "index is %llu",
		             (unsigned long long) srv->stage_index, (unsigned long long) s->index);

		return RR_ERR_CONFLICT;
	}

	a.srv = srv;
	a.s = s;

	if (rr_srvsnap_stage_path(srv, s->index, a.root, sizeof(a.root)) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = walk_dir(a.root, "", 0, add_one, &a);

	return st == RR_ERR_NOT_FOUND ? RR_OK : st;
}
