/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/rr_ext.h"
#include "ratchet/platform/dl.h"
#include "server_extinfo_internal.h"

/* A relative path value is only checked for its form, so any base will do. */
#define CHECK_BASE_DIR "/"

typedef uint32_t (*abi_fn)(void);
typedef const char *(*name_fn)(void);
typedef const rr_ext_setting_def_t *(*settings_fn)(size_t *count);

typedef struct module {
	rr_dl_t dl;
	const char *name;
	const rr_ext_setting_def_t *defs;
	size_t count;
} module_t;

static const char *const type_names[] = {"u32",      "u64",    "bool", "size",
                                         "duration", "string", "enum", "path"};

static const char *type_name(uint32_t type)
{
	return type >= RR_EXT_SETTING_U32 && type <= RR_EXT_SETTING_PATH ? type_names[type - 1u] : "?";
}

static int open_module(const char *path, module_t *m)
{
	rr_dl_fn_t fabi = NULL;
	rr_dl_fn_t fname = NULL;
	rr_dl_fn_t fset = NULL;

	memset(m, 0, sizeof(*m));

	if (rr_dl_open(path, &m->dl) != RR_OK) {
		fprintf(stderr, "cannot load %s\n", path);
		return 1;
	}

	if (rr_dl_sym(&m->dl, "rr_ext_abi_version", &fabi) != RR_OK ||
	    rr_dl_sym(&m->dl, "rr_ext_name", &fname) != RR_OK) {
		fprintf(stderr, "%s is not an extension: rr_ext_abi_version or rr_ext_name is missing\n",
		        path);
		rr_dl_close(&m->dl);
		return 1;
	}

	if (((abi_fn) fabi)() != RR_EXT_ABI_VERSION) {
		fprintf(stderr, "%s has ABI version %u, this server has %u\n", path,
		        (unsigned) ((abi_fn) fabi)(), (unsigned) RR_EXT_ABI_VERSION);
		rr_dl_close(&m->dl);
		return 1;
	}

	m->name = ((name_fn) fname)();

	if (m->name == NULL) {
		fprintf(stderr, "%s reports no name\n", path);
		rr_dl_close(&m->dl);
		return 1;
	}

	if (rr_dl_sym(&m->dl, "rr_ext_settings", &fset) == RR_OK) {
		m->defs = ((settings_fn) fset)(&m->count);

		if (m->defs == NULL || m->count > RR_EXT_SETTINGS_MAX) {
			m->defs = NULL;
			m->count = 0;
		}
	}

	return 0;
}

static void put_text(const char *s)
{
	for (; s != NULL && *s != '\0'; s++) {
		putchar(*s == '\t' || *s == '\n' || *s == '\r' ? ' ' : *s);
	}
}

int rr_extinfo_describe(const char *path)
{
	module_t m;

	if (open_module(path, &m) != 0) {
		return 1;
	}

	fputs("name\t", stdout);
	put_text(m.name);
	putchar('\n');

	for (size_t i = 0; i < m.count; i++) {
		const rr_ext_setting_def_t *d = &m.defs[i];

		if (d->size < sizeof(*d) || d->key == NULL) {
			continue;
		}

		fputs("setting\t", stdout);
		put_text(d->key);
		printf("\t%s\t%u\t%llu\t%llu\t%u\t", type_name(d->type),
		       (d->flags & RR_EXT_SETTING_SECRET) != 0 ? 1u : 0u, (unsigned long long) d->min,
		       (unsigned long long) d->max, d->default_value != NULL ? 1u : 0u);
		put_text(d->default_value);
		putchar('\t');
		put_text(d->choices);
		putchar('\n');
	}

	rr_dl_close(&m.dl);
	return 0;
}

int rr_extinfo_check(const char *path, const char *key, const char *value)
{
	module_t m;
	int rc = 2;

	if (open_module(path, &m) != 0) {
		return 1;
	}

	for (size_t i = 0; i < m.count; i++) {
		const rr_ext_setting_def_t *d = &m.defs[i];

		if (d->size < sizeof(*d) || d->key == NULL || strcmp(d->key, key) != 0) {
			continue;
		}

		if (rr_ext_setting_check(d, value, CHECK_BASE_DIR)) {
			rc = 0;
		} else {
			fprintf(stderr, "%s is not a valid %s", key, type_name(d->type));

			if (d->type == RR_EXT_SETTING_ENUM && d->choices != NULL) {
				fprintf(stderr, " (one of %s)", d->choices);
			} else if (d->max != 0 || d->min != 0) {
				fprintf(stderr, " (%llu to %llu)", (unsigned long long) d->min,
				        (unsigned long long) d->max);
			}

			fputc('\n', stderr);
			rc = 1;
		}

		break;
	}

	rr_dl_close(&m.dl);
	return rc;
}
