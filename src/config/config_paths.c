/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"

static rr_status_t resolve_one(char *path, const char *base)
{
	if (path[0] == '\0' || path[0] == '/') {
		return RR_OK;
	}

	char tmp[RR_PATH_MAX];
	int n = snprintf(tmp, sizeof(tmp), "%s/%s", base, path);

	if (n < 0 || (size_t) n >= sizeof(tmp)) {
		return RR_ERR_INVALID;
	}

	memcpy(path, tmp, (size_t) n + 1);
	return RR_OK;
}

rr_status_t rr_config_resolve_paths(rr_config_t *cfg, const char *base, char *err, size_t err_len)
{
	rr_global_config_t *g = &cfg->global;
	struct {
		const char *name;
		char *path;
	} paths[] = {{"tls_cert", g->tls_cert_path},
	             {"tls_key", g->tls_key_path},
	             {"tls_ca", g->tls_ca_path},
	             {"peer_tls_ca", g->peer_tls_ca_path},
	             {"data_dir", g->data_dir},
	             {"txlog_dir", g->txlog_dir},
	             {"kek_path", g->kek_path},
	             {"pid_file", g->pid_file},
	             {"file", g->log_file},
	             {"extension_path", g->extension_path}};

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		if (paths[i].path == g->log_file && strcmp(g->log_file, RR_LOG_FILE_STDERR) == 0) {
			continue;
		}

		if (resolve_one(paths[i].path, base) != RR_OK) {
			snprintf(err, err_len,
			         "%s is too long once resolved against the data directory (%s = %s, data "
			         "directory = %s)",
			         paths[i].name, paths[i].name, paths[i].path, base);
			return RR_ERR_INVALID;
		}
	}

	for (uint32_t i = 0; i < g->extension_count; i++) {
		rr_extension_config_t *e = &g->extensions[i];
		char tmp[RR_PATH_MAX];

		if (e->path[0] == '/') {
			continue;
		}

		if (g->extension_path[0] == '\0') {
			snprintf(err, err_len,
			         "extension %s has no folder because extension_path is empty (extension_path = "
			         ", extension = %s)",
			         e->path, e->path);
			return RR_ERR_INVALID;
		}

		int n = snprintf(tmp, sizeof(tmp), "%s/%s", g->extension_path, e->path);

		if (n < 0 || (size_t) n >= sizeof(tmp)) {
			snprintf(err, err_len,
			         "extension %s is too long once resolved (extension_path = %s, extension = %s)",
			         e->path, g->extension_path, e->path);
			return RR_ERR_INVALID;
		}

		memcpy(e->path, tmp, (size_t) n + 1);
	}

	return RR_OK;
}
