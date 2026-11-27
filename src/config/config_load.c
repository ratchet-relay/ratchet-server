#include <stdio.h>
#include <string.h>

#include "config/config.h"
#include "config_parse_internal.h"
#include "core/mem.h"
#include "platform/file.h"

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

/* The directory part of a path. A path with no slash gives ".". */
static rr_status_t dir_of(const char *path, char *out, size_t cap)
{
	const char *slash = strrchr(path, '/');
	size_t len = slash == NULL ? 1 : (slash == path ? 1 : (size_t) (slash - path));

	if (len >= cap) {
		return RR_ERR_INVALID;
	}

	if (slash == NULL) {
		memcpy(out, ".", 2);
	} else {
		memcpy(out, path, len);
		out[len] = '\0';
	}

	return RR_OK;
}

/* Writes the "data" folder next to the folder `dir`, without "..": "etc" gives "data". */
static rr_status_t sibling_data(const char *dir, char *out, size_t cap)
{
	char parent[RR_PATH_MAX];
	size_t len = strlen(dir);

	if (len >= sizeof(parent)) {
		return RR_ERR_INVALID;
	}

	memcpy(parent, dir, len + 1);

	while (len > 1 && parent[len - 1] == '/') {
		parent[--len] = '\0';
	}

	const char *last = strrchr(parent, '/');
	const char *name = last == NULL ? parent : last + 1;
	int n;

	if (strcmp(parent, "/") == 0) {
		n = snprintf(out, cap, "/data");
	} else if (strcmp(name, ".") == 0) {
		n = snprintf(out, cap, "%.*s../data", (int) (name - parent), parent);
	} else if (strcmp(name, "..") == 0) {
		n = snprintf(out, cap, "%s/../data", parent);
	} else if (last == NULL) {
		n = snprintf(out, cap, "data");
	} else if (last == parent) {
		n = snprintf(out, cap, "/data");
	} else {
		n = snprintf(out, cap, "%.*s/data", (int) (last - parent), parent);
	}

	return n < 0 || (size_t) n >= cap ? RR_ERR_INVALID : RR_OK;
}

rr_status_t rr_config_load(rr_config_t *cfg, const char *datadir, const char *path, char *err,
                           size_t err_len)
{
	char conf_path[RR_PATH_MAX];
	char base[RR_PATH_MAX];
	char *text = NULL;

	if (path == NULL && (datadir == NULL || datadir[0] == '\0')) {
		snprintf(err, err_len, "give a data directory or a config file");
		return RR_ERR_INVALID;
	}

	if (path == NULL) {
		int n = snprintf(conf_path, sizeof(conf_path), "%s/rr.conf", datadir);

		if (n < 0 || (size_t) n >= sizeof(conf_path)) {
			snprintf(err, err_len, "the data directory path is too long (data directory = %s)",
			         datadir);
			return RR_ERR_INVALID;
		}

		path = conf_path;
	}

	rr_status_t st = RR_OK;

	if (datadir != NULL && datadir[0] != '\0') {
		if (snprintf(base, sizeof(base), "%s", datadir) >= (int) sizeof(base)) {
			st = RR_ERR_INVALID;
		}
	} else {
		char dir[RR_PATH_MAX];

		st = dir_of(path, dir, sizeof(dir));

		if (st == RR_OK) {
			st = sibling_data(dir, base, sizeof(base));
		}
	}

	if (st != RR_OK) {
		snprintf(err, err_len, "the data directory path is too long (data directory = %s)",
		         datadir != NULL ? datadir : path);
		return st;
	}

	st = read_file(path, &text, err, err_len);

	if (st != RR_OK) {
		return st;
	}

	st = rr_config_parse_text(cfg, text, err, err_len);
	rr_free(text);

	if (st != RR_OK) {
		return st;
	}

	snprintf(cfg->global.datadir, sizeof(cfg->global.datadir), "%s", base);

	return rr_config_resolve_paths(cfg, base, err, err_len);
}
