#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "core/mem.h"
#include "ext_manager_internal.h"
#include "platform/file.h"

#define GROUP_OTHER_WRITE 022u
#define ROOT_UID 0u

typedef uint32_t (*abi_fn)(void);
typedef const char *(*name_fn)(void);
typedef int (*init_fn)(const rr_ext_host_t *host, void **ctx);
typedef void (*shutdown_fn)(void *ctx);

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

/* A file that others could rewrite is not code the server may run. */
static rr_status_t check_file(const rr_ext_spec_t *spec)
{
	rr_file_t f;
	rr_file_info_t info;
	uint8_t digest[RR_SHA256_BYTES];
	rr_status_t st = rr_file_open(spec->path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot open the extension, status %d (extensions load = %s)", (int) st,
		             spec->path);

		return RR_ERR_NOT_FOUND;
	}

	st = rr_file_info(&f, &info);

	if (st != RR_OK || !info.regular) {
		RR_LOG_ERROR("the extension is not a regular file (extensions load = %s)", spec->path);
		st = RR_ERR_INVALID;
	} else if ((info.mode & GROUP_OTHER_WRITE) != 0) {
		RR_LOG_ERROR("the extension must not be writable by group or others (extensions load = %s)",
		             spec->path);
		st = RR_ERR_DENIED;
	} else if (info.uid != ROOT_UID && info.uid != rr_process_euid()) {
		RR_LOG_ERROR(
		    "the extension must be owned by root or the server user (extensions load = %s)",
		    spec->path);
		st = RR_ERR_DENIED;
	} else {
		st = rr_crypto_sha256_file(&f, digest);

		if (st == RR_OK && memcmp(digest, spec->sha256, sizeof(digest)) != 0) {
			RR_LOG_ERROR("the SHA-256 of the extension differs from the pinned digest "
			             "(extensions load = %s)",
			             spec->path);
			st = RR_ERR_CORRUPT;
		} else if (st != RR_OK) {
			RR_LOG_ERROR("cannot hash the extension, status %d (extensions load = %s)", (int) st,
			             spec->path);
		}
	}

	rr_file_close(&f);

	return st;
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
		             "rr_ext_shutdown (extensions load = %s)",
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
		             "(extensions load = %s)",
		             (unsigned) (RR_EXT_NAME_MAX - 1), path);

		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->count; i++) {
		if (strcmp(m->slots[i].name, name) == 0) {
			RR_LOG_ERROR("two extensions have the name %s (extensions load = %s)", name, path);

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

	rr_dl_close(&s->dl);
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
	snprintf(s->name, sizeof(s->name), "%s", base_name(spec->path));
	rr_ext_host_fill(s);

	if (rr_dl_open(spec->path, &s->dl) != RR_OK) {
		RR_LOG_ERROR("cannot load the extension (extensions load = %s)", spec->path);

		return RR_ERR_INVALID;
	}

	st = resolve(s, spec->path, &abi, &name_of, &init);

	if (st == RR_OK && abi() != RR_EXT_ABI_VERSION) {
		RR_LOG_ERROR("the extension has ABI version %u, the server has %u (extensions load = %s)",
		             (unsigned) abi(), (unsigned) RR_EXT_ABI_VERSION, spec->path);
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		st = take_name(m, s, name_of, spec->path);
	}

	if (st == RR_OK) {
		s->section = find_section(m->config, s->name);
	}

	if (st == RR_OK) {
		m->registering = true;

		int rc = init(&s->host, &s->ctx);

		m->registering = false;

		if (rc != 0) {
			RR_LOG_ERROR("the extension failed to start with code %d (extensions load = %s)", rc,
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
	RR_LOG_INFO("extension %s loaded (extensions load = %s)", s->name, spec->path);

	return RR_OK;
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

	for (size_t i = 0; st == RR_OK && i < count; i++) {
		st = load_one(m, &specs[i]);
	}

	if (st == RR_OK) {
		st = check_sections(m, settings);
	}

	m->config = NULL;

	if (st != RR_OK) {
		rr_ext_unload(m);

		return st;
	}

	if (m->sink_count > 0) {
		rr_ext_sink_install(m);
	}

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
