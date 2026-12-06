/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/file.h"

#define GROUP_OTHER_WRITE 022u

typedef uint32_t (*abi_fn)(void);
typedef const char *(*name_fn)(void);
typedef int (*init_fn)(const rr_ext_host_t *host, void **ctx);
typedef void (*shutdown_fn)(void *ctx);

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

static void warn_if_writable(const char *path, const char *what)
{
	rr_file_t f;
	rr_file_info_t info;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return;
	}

	if (rr_file_info(&f, &info) == RR_OK && (info.mode & GROUP_OTHER_WRITE) != 0) {
		RR_LOG_WARN(
		    "%s of the extension can be written by group or others, so it could be replaced "
		    "(extension = %s)",
		    what, path);
	}

	rr_file_close(&f);
}

/* The server runs the file, so a file or folder that others can write gets a WARN line. */
static rr_status_t check_file(const rr_ext_spec_t *spec)
{
	rr_file_t f;
	char dir[RR_EXT_PATH_MAX];
	const char *slash = strrchr(spec->path, '/');

	if (rr_file_open(spec->path, RR_FILE_READ, &f) != RR_OK) {
		RR_LOG_ERROR("cannot open the extension (extension = %s)", spec->path);

		return RR_ERR_NOT_FOUND;
	}

	rr_file_close(&f);
	warn_if_writable(spec->path, "the file");

	if (slash != NULL && slash != spec->path && (size_t) (slash - spec->path) < sizeof(dir)) {
		memcpy(dir, spec->path, (size_t) (slash - spec->path));
		dir[slash - spec->path] = '\0';
		warn_if_writable(dir, "the folder");
	}

	return RR_OK;
}

static rr_status_t resolve(ext_slot_t *s, const char *path, abi_fn *abi, name_fn *name,
                           init_fn *init)
{
	rr_dl_fn_t fabi = NULL;
	rr_dl_fn_t fname = NULL;
	rr_dl_fn_t finit = NULL;
	rr_dl_fn_t fshut = NULL;

	if (rr_dl_sym(&s->dl, "rr_ext_abi_version", &fabi) != RR_OK ||
	    rr_dl_sym(&s->dl, "rr_ext_name", &fname) != RR_OK ||
	    rr_dl_sym(&s->dl, "rr_ext_init", &finit) != RR_OK ||
	    rr_dl_sym(&s->dl, "rr_ext_shutdown", &fshut) != RR_OK) {
		RR_LOG_ERROR("the extension lacks rr_ext_abi_version, rr_ext_name, rr_ext_init or "
		             "rr_ext_shutdown (extension = %s)",
		             path);

		return RR_ERR_INVALID;
	}

	*abi = (abi_fn) fabi;
	*name = (name_fn) fname;
	*init = (init_fn) finit;
	s->shutdown = (shutdown_fn) fshut;

	return RR_OK;
}

static bool name_valid(const char *name)
{
	size_t len = name != NULL ? strnlen(name, RR_EXT_NAME_MAX) : 0;

	if (len == 0 || len >= RR_EXT_NAME_MAX) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		bool ok = (name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') ||
		          name[i] == '_';

		if (!ok) {
			return false;
		}
	}

	return true;
}

/* Takes the name of the extension for its log lines. Refuses a bad name and a repeated one. */
static rr_status_t take_name(struct rr_ext_manager *m, ext_slot_t *s, name_fn name_of,
                             const char *path)
{
	const char *name = name_of();

	if (!name_valid(name)) {
		RR_LOG_ERROR("the extension name must be 1 to %u characters of a-z, 0-9 and _ "
		             "(extension = %s)",
		             (unsigned) (RR_EXT_NAME_MAX - 1), path);

		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->count; i++) {
		if (strcmp(m->slots[i].name, name) == 0) {
			RR_LOG_ERROR("two extensions have the name %s (extension = %s)", name, path);

			return RR_ERR_INVALID;
		}
	}

	snprintf(s->name, sizeof(s->name), "%s", name);

	return RR_OK;
}

static const rr_ext_section_t *find_section(const rr_ext_settings_t *cfg, const char *name)
{
	for (size_t i = 0; cfg != NULL && i < cfg->section_count; i++) {
		if (strcmp(cfg->sections[i].name, name) == 0) {
			return &cfg->sections[i];
		}
	}

	return NULL;
}

/* A section that no loaded extension owns is a typo or a missing load entry. */
static rr_status_t check_sections(const struct rr_ext_manager *m, const rr_ext_settings_t *cfg)
{
	for (size_t i = 0; cfg != NULL && i < cfg->section_count; i++) {
		bool owned = false;

		for (size_t j = 0; m != NULL && j < m->count; j++) {
			owned = owned || strcmp(m->slots[j].name, cfg->sections[i].name) == 0;
		}

		if (!owned) {
			RR_LOG_ERROR("no loaded extension is named %s (line %u, [ext.%s])",
			             cfg->sections[i].name, cfg->sections[i].line, cfg->sections[i].name);

			return RR_ERR_INVALID;
		}
	}

	return RR_OK;
}

static void slot_unload(ext_slot_t *s)
{
	if (s->initialized) {
		s->shutdown(s->ctx);
		s->initialized = false;
	}

	rr_ext_thread_destroy(s);
	rr_ext_gcache_destroy(s);
	rr_ext_cell_destroy(s);
	rr_dl_close(&s->dl);
	rr_ext_files_destroy(s);
	rr_ext_region_destroy(s);
}

/* The first load fixes the size of every region of this manager. */
static void take_pool(struct rr_ext_manager *m, const rr_ext_settings_t *settings)
{
	if (m->pool_bytes != 0) {
		return;
	}

	m->pool_bytes = settings != NULL && settings->memory_pool_bytes != 0
	                    ? settings->memory_pool_bytes
	                    : RR_EXT_POOL_DEFAULT;
}

static rr_status_t load_one(struct rr_ext_manager *m, const rr_ext_spec_t *spec)
{
	rr_status_t st = check_file(spec);

	if (st != RR_OK) {
		return st;
	}

	ext_slot_t *s = &m->slots[m->count];
	abi_fn abi = NULL;
	name_fn name_of = NULL;
	init_fn init = NULL;

	memset(s, 0, sizeof(*s));
	s->owner = m;
	snprintf(s->path, sizeof(s->path), "%s", spec->path);
	snprintf(s->name, sizeof(s->name), "%s", base_name(spec->path));
	rr_ext_host_fill(s);

	if (rr_dl_open(spec->path, &s->dl) != RR_OK) {
		RR_LOG_ERROR("cannot load the extension (extension = %s)", spec->path);

		return RR_ERR_INVALID;
	}

	st = resolve(s, spec->path, &abi, &name_of, &init);

	if (st == RR_OK && abi() != RR_EXT_ABI_VERSION) {
		RR_LOG_ERROR("the extension has ABI version %u, the server has %u (extension = %s)",
		             (unsigned) abi(), (unsigned) RR_EXT_ABI_VERSION, spec->path);
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		st = take_name(m, s, name_of, spec->path);
	}

	if (st == RR_OK && m->config != NULL && m->config->seal != NULL &&
	    !rr_ext_seal_valid(m->config->seal)) {
		RR_LOG_ERROR("the seal of the local files is not valid (extension = %s)", spec->path);
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		s->section = find_section(m->config, s->name);
		rr_ext_files_init(s, m->config != NULL ? m->config->base_dir : NULL,
		                  m->config != NULL ? m->config->seal : NULL);
		rr_ext_region_init(s);
		rr_ext_thread_init(s);
		rr_ext_cell_init(s);
		rr_ext_gcache_init(s);
	}

	if (st == RR_OK) {
		m->registering = true;

		int rc = init(&s->host, &s->ctx);

		m->registering = false;

		if (rc != 0) {
			RR_LOG_ERROR("the extension failed to start with code %d (extension = %s)", rc,
			             spec->path);
			st = RR_ERR_INVALID;
		} else {
			s->initialized = true;

			if (s->settings_failed || !rr_ext_settings_all_used(s)) {
				st = RR_ERR_INVALID;
			}
		}
	}

	if (st != RR_OK) {
		slot_unload(s);

		return st;
	}

	m->count++;

	return RR_OK;
}

/* Asks one extension. True when it refused. */
static bool check_refused(ext_slot_t *s)
{
	char reason[RR_EXT_LOAD_REASON_MAX] = {0};
	rr_ext_load_check_event_t ev = {.size = (uint32_t) sizeof(ev),
	                                .reason = reason,
	                                .reason_cap = sizeof(reason),
	                                .ext = s->name};

	if (!s->has_hooks || s->hooks.on_load_check == NULL) {
		return false;
	}

	int rc = s->hooks.on_load_check(s->hooks.ctx, &ev);

	if (rc == 0) {
		return false;
	}

	rr_ext_text_clean(reason, sizeof(reason));
	RR_LOG_ERROR("the extension refused to load with code %d: %s (extension = %s)", rc,
	             reason[0] != '\0' ? reason : "no reason given", s->path);
	s->check_failed = true;

	return true;
}

/* Runs the load check for the slots from first on, again after each failure. Counts failures. */
static size_t check_pass(struct rr_ext_manager *m, size_t first)
{
	size_t failed = 0;
	size_t round;

	do {
		round = 0;

		for (size_t i = first; i < m->count; i++) {
			if (!m->slots[i].check_failed && check_refused(&m->slots[i])) {
				round++;
			}
		}

		failed += round;
	} while (round > 0);

	return failed;
}

/* Makes the slots from first on visible to the hook readers. */
static void publish(struct rr_ext_manager *m, size_t first)
{
	atomic_store_explicit(&m->published, m->count, memory_order_release);

	for (size_t i = first; i < m->count; i++) {
		RR_LOG_INFO("extension %s loaded (extension = %s)", m->slots[i].name, m->slots[i].path);
	}
}

rr_status_t rr_ext_load(const rr_ext_spec_t *specs, size_t count, const rr_ext_settings_t *settings,
                        rr_ext_manager_t **out)
{
	*out = NULL;

	if (count == 0) {
		return check_sections(NULL, settings);
	}

	if (count > RR_EXT_MAX) {
		return RR_ERR_INVALID;
	}

	struct rr_ext_manager *m = RR_NEW(RR_MEM_EXT, struct rr_ext_manager);

	if (m == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = RR_OK;

	m->config = settings;
	take_pool(m, settings);

	for (size_t i = 0; st == RR_OK && i < count; i++) {
		st = load_one(m, &specs[i]);
	}

	if (st == RR_OK) {
		st = check_sections(m, settings);
	}

	if (st == RR_OK && check_pass(m, 0) > 0) {
		st = RR_ERR_INVALID;
	}

	m->config = NULL;

	if (st != RR_OK) {
		rr_ext_unload(m);

		return st;
	}

	publish(m, 0);

	if (m->sink_count > 0) {
		rr_ext_sink_install(m);
	}

	m->late = true;
	rr_hooks_set_manager(m);
	*out = m;

	return RR_OK;
}

void rr_ext_unload(rr_ext_manager_t *m)
{
	if (m == NULL) {
		return;
	}

	rr_hooks_set_manager(NULL);

	if (m->sink_count > 0) {
		rr_log_set_sink(NULL, NULL);
	}

	for (size_t i = m->count; i > 0; i--) {
		slot_unload(&m->slots[i - 1]);
	}

	rr_free(m);
}

rr_status_t rr_ext_add(rr_ext_manager_t **mp, const rr_ext_spec_t *spec,
                       const rr_ext_settings_t *settings)
{
	struct rr_ext_manager *m = *mp;

	if (m == NULL) {
		m = RR_NEW(RR_MEM_EXT, struct rr_ext_manager);

		if (m == NULL) {
			return RR_ERR_NOMEM;
		}

		m->late = true;
	}

	rr_status_t st = RR_OK;

	if (m->count == RR_EXT_MAX) {
		RR_LOG_ERROR("cannot load more than %u extensions (extension = %s)", (unsigned) RR_EXT_MAX,
		             spec->path);
		st = RR_ERR_LIMIT;
	} else {
		size_t first = m->count;

		m->config = settings;
		take_pool(m, settings);
		st = load_one(m, spec);

		if (st == RR_OK && check_pass(m, first) > 0) {
			for (size_t i = m->count; i > first; i--) {
				slot_unload(&m->slots[i - 1]);
			}

			m->count = first;
			st = RR_ERR_INVALID;
		}

		m->config = NULL;

		if (st == RR_OK) {
			publish(m, first);
		}
	}

	if (st != RR_OK) {
		if (*mp == NULL) {
			rr_free(m);
		}

		return st;
	}

	*mp = m;
	rr_hooks_set_manager(m);

	return RR_OK;
}

bool rr_ext_has_path(const rr_ext_manager_t *m, const char *path)
{
	for (size_t i = 0; m != NULL && i < m->count; i++) {
		if (strcmp(m->slots[i].path, path) == 0) {
			return true;
		}
	}

	return false;
}

size_t rr_ext_count(const rr_ext_manager_t *m)
{
	return m != NULL ? m->count : 0;
}

const char *rr_ext_path(const rr_ext_manager_t *m, size_t index)
{
	return m != NULL && index < m->count ? m->slots[index].path : NULL;
}
