/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"
#include "ratchet/config/config.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/file.h"

#define CONFIG_FILE_MAX_BYTES (1024u * 1024u)

static rr_status_t read_file(const char *path, char **out, char *err, size_t err_len)
{
	rr_file_t f;
	rr_file_info_t info;
	char *buf = NULL;
	size_t n = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		snprintf(err, err_len, "cannot open the config file (path = %s)", path);
		return st;
	}

	st = rr_file_info(&f, &info);

	if (st == RR_OK && (!info.regular || info.size > CONFIG_FILE_MAX_BYTES)) {
		snprintf(err, err_len,
		         "the config file is not a regular file or is larger than 1 MB (path = %s)", path);
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		buf = rr_alloc(RR_MEM_CONFIG, (size_t) info.size + 1);
		st = buf != NULL ? rr_file_pread(&f, buf, (size_t) info.size, 0, &n) : RR_ERR_NOMEM;
	}

	if (st == RR_OK) {
		buf[n] = '\0';

		if (strlen(buf) != n) {
			snprintf(err, err_len, "the config file contains a NUL byte (path = %s)", path);
			st = RR_ERR_INVALID;
		}
	}

	rr_file_close(&f);

	if (st != RR_OK) {
		rr_free(buf);
		return st;
	}

	*out = buf;
	return RR_OK;
}

const char *rr_config_default_datadir(void)
{
	return RR_DEFAULT_DATADIR;
}

const char *rr_config_default_path(void)
{
	return RR_DEFAULT_CONFIG;
}

/* The file that rr_config_load reads, and the base of relative paths, in out (RR_PATH_MAX). */
static rr_status_t pick_files(const char *datadir, const char *path, char *conf_path, char *base,
                              const char **out, char *err, size_t err_len)
{
	const bool explicit_dir = datadir != NULL && datadir[0] != '\0';

	if (path == NULL && !explicit_dir) {
		path = RR_DEFAULT_CONFIG;
	} else if (path == NULL) {
		int n = snprintf(conf_path, RR_PATH_MAX, "%s/rr.conf", datadir);

		if (n < 0 || (size_t) n >= RR_PATH_MAX) {
			snprintf(err, err_len, "the data directory path is too long (data directory = %s)",
			         datadir);
			return RR_ERR_INVALID;
		}

		path = conf_path;
	}

	if (snprintf(base, RR_PATH_MAX, "%s", explicit_dir ? datadir : RR_DEFAULT_DATADIR) >=
	    (int) RR_PATH_MAX) {
		snprintf(err, err_len, "the data directory path is too long (data directory = %s)",
		         explicit_dir ? datadir : RR_DEFAULT_DATADIR);
		return RR_ERR_INVALID;
	}

	*out = path;
	return RR_OK;
}

rr_status_t rr_config_load(rr_config_t *cfg, const char *datadir, const char *path, char *err,
                           size_t err_len)
{
	char conf_path[RR_PATH_MAX];
	char base[RR_PATH_MAX];
	char *text = NULL;

	if (pick_files(datadir, path, conf_path, base, &path, err, err_len) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = read_file(path, &text, err, err_len);

	if (st != RR_OK) {
		return st;
	}

	st = rr_config_parse_text(cfg, text, err, err_len);
	rr_free(text);

	if (st != RR_OK) {
		return st;
	}

	snprintf(cfg->global.datadir, sizeof(cfg->global.datadir), "%s", base);
	snprintf(cfg->global.config_path, sizeof(cfg->global.config_path), "%s", path);

	return rr_config_resolve_paths(cfg, base, err, err_len);
}

rr_status_t rr_config_load_ext(rr_config_t *cfg, const char *datadir, const char *path,
                               const char *name, char *err, size_t err_len)
{
	char conf_path[RR_PATH_MAX];
	char base[RR_PATH_MAX];
	char *text = NULL;

	if (pick_files(datadir, path, conf_path, base, &path, err, err_len) != RR_OK) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = read_file(path, &text, err, err_len);

	if (st != RR_OK) {
		return st;
	}

	st = rr_config_parse_ext_text(cfg, text, name, err, err_len);
	rr_free(text);
	return st;
}
