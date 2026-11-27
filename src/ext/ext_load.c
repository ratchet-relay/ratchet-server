#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "core/mem.h"
#include "ext_manager_internal.h"
#include "platform/file.h"

#define GROUP_OTHER_WRITE 022u
#define ROOT_UID 0u

typedef uint32_t (*abi_fn)(void);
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

static rr_status_t resolve(ext_slot_t *s, const char *path, abi_fn *abi, init_fn *init)
{
	rr_dl_fn_t fabi = NULL;
	rr_dl_fn_t finit = NULL;
	rr_dl_fn_t fshut = NULL;

	if (rr_dl_sym(&s->dl, "rr_ext_abi_version", &fabi) != RR_OK ||
	    rr_dl_sym(&s->dl, "rr_ext_init", &finit) != RR_OK ||
	    rr_dl_sym(&s->dl, "rr_ext_shutdown", &fshut) != RR_OK) {
		RR_LOG_ERROR("the extension lacks rr_ext_abi_version, rr_ext_init or rr_ext_shutdown "
		             "(extensions load = %s)",
		             path);

		return RR_ERR_INVALID;
	}

	*abi = (abi_fn) fabi;
	*init = (init_fn) finit;
	s->shutdown = (shutdown_fn) fshut;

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
	init_fn init = NULL;

	memset(s, 0, sizeof(*s));
	s->owner = m;
	snprintf(s->name, sizeof(s->name), "%s", base_name(spec->path));
	rr_ext_host_fill(s);

	if (rr_dl_open(spec->path, &s->dl) != RR_OK) {
		RR_LOG_ERROR("cannot load the extension (extensions load = %s)", spec->path);

		return RR_ERR_INVALID;
	}

	st = resolve(s, spec->path, &abi, &init);

	if (st == RR_OK && abi() != RR_EXT_ABI_VERSION) {
		RR_LOG_ERROR("the extension has ABI version %u, the server has %u (extensions load = %s)",
		             (unsigned) abi(), (unsigned) RR_EXT_ABI_VERSION, spec->path);
		st = RR_ERR_INVALID;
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
		}
	}

	if (st != RR_OK) {
		rr_dl_close(&s->dl);

		return st;
	}

	m->count++;
	RR_LOG_INFO("extension loaded (extensions load = %s)", spec->path);

	return RR_OK;
}

rr_status_t rr_ext_load(const rr_ext_spec_t *specs, size_t count, rr_ext_manager_t **out)
{
	*out = NULL;

	if (count == 0) {
		return RR_OK;
	}

	if (count > RR_EXT_MAX) {
		return RR_ERR_INVALID;
	}

	struct rr_ext_manager *m = RR_NEW(RR_MEM_EXT, struct rr_ext_manager);

	if (m == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = RR_OK;

	for (size_t i = 0; st == RR_OK && i < count; i++) {
		st = load_one(m, &specs[i]);
	}

	if (st != RR_OK) {
		rr_ext_unload(m);

		return st;
	}

	if (m->sink_count > 0) {
		rr_ext_sink_install(m);
	}

	*out = m;

	return RR_OK;
}

void rr_ext_unload(rr_ext_manager_t *m)
{
	if (m == NULL) {
		return;
	}

	if (m->sink_count > 0) {
		rr_log_set_sink(NULL, NULL);
	}

	for (size_t i = m->count; i > 0; i--) {
		slot_unload(&m->slots[i - 1]);
	}

	rr_free(m);
}
