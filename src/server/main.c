#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/config.h"
#include "core/log.h"
#include "crypto/crypto.h"
#include "ext/ext.h"
#include "platform/dir.h"
#include "server/server.h"

#define USAGE "usage: rrd -D <datadir> | rrd --config <file> [-D <datadir>]\n"

static const char *kek_problem(rr_status_t st)
{
	switch (st) {
	case RR_ERR_NOT_FOUND:
		return "the KEK file does not exist";
	case RR_ERR_DENIED:
		return "the KEK file must have mode 0600 or tighter";
	case RR_ERR_INVALID:
		return "the KEK file must be a regular file of exactly 32 bytes";
	default:
		return "the KEK file cannot be read";
	}
}

static bool make_dir(const char *setting, const char *path)
{
	rr_status_t st = rr_dir_create_all(path);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot create the folder, status %d (%s = %s)", (int) st, setting, path);
	}

	return st == RR_OK;
}

/* Relative paths are already resolved against the data directory. */
static bool make_dirs(const rr_global_config_t *g)
{
	return make_dir("data directory", g->datadir) && make_dir("txlog_dir", g->txlog_dir) &&
	       make_dir("index_dir", g->index_dir);
}

_Static_assert(RR_EXTENSIONS_MAX == RR_EXT_MAX, "the config and the loader agree on the limit");

static rr_status_t load_extensions(const rr_global_config_t *g, rr_ext_manager_t **out)
{
	rr_ext_spec_t specs[RR_EXT_MAX];

	for (uint32_t i = 0; i < g->extension_count; i++) {
		specs[i].path = g->extensions[i].path;
		memcpy(specs[i].sha256, g->extensions[i].sha256, sizeof(specs[i].sha256));
	}

	return rr_ext_load(specs, g->extension_count, out);
}

static void log_startup(const rr_global_config_t *g, const char *config_path)
{
	RR_LOG_INFO("config file %s", config_path != NULL ? config_path : "<datadir>/rr.conf");
	RR_LOG_INFO("data directory %s", g->datadir);
	RR_LOG_INFO("storage (txlog_dir = %s, index_dir = %s, data_dir = %s)", g->txlog_dir,
	            g->index_dir, g->data_dir);
	RR_LOG_INFO("%u extension(s)", (unsigned) g->extension_count);
	RR_LOG_INFO("node %u, %u peer(s), encryption %s", (unsigned) g->node_id,
	            (unsigned) g->peer_count, g->encryption_enabled ? "on" : "off");
	RR_LOG_INFO("threads (network = %u, writer = %u, indexer = %u)", (unsigned) g->network_threads,
	            (unsigned) g->writer_threads, (unsigned) g->indexer_threads);

	for (uint32_t i = 0; i < g->peer_count; i++) {
		RR_LOG_INFO("peer %d at %s:%u", (int) g->peers[i].id, g->peers[i].host,
		            (unsigned) g->peers[i].port);
	}
}

int main(int argc, char **argv)
{
	const char *datadir = getenv("RRDATA");
	const char *path = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-D") == 0 && i + 1 < argc) {
			datadir = argv[++i];
		} else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
			path = argv[++i];
		} else {
			fputs(USAGE, stderr);
			return 2;
		}
	}

	if (path == NULL && (datadir == NULL || datadir[0] == '\0')) {
		fputs(USAGE, stderr);
		return 2;
	}

	static rr_config_t cfg;
	char err[256];

	rr_config_defaults(&cfg);

	if (rr_config_load(&cfg, datadir, path, err, sizeof(err)) != RR_OK ||
	    rr_config_validate(&cfg, err, sizeof(err)) != RR_OK) {
		fprintf(stderr, "rrd: config error: %s\n", err);
		return 1;
	}

	rr_log_set_level(cfg.global.log_level);
	rr_log_set_format(cfg.global.log_format);
	RR_LOG_INFO("rrd starting, log level %s, log format %s",
	            rr_log_level_name(cfg.global.log_level), rr_log_format_name(cfg.global.log_format));

	if (!make_dirs(&cfg.global)) {
		return 1;
	}

	log_startup(&cfg.global, path);

	if (cfg.global.encryption_enabled) {
		uint8_t kek[RR_KEY_BYTES];
		rr_status_t kst = rr_crypto_load_kek(cfg.global.kek_path, kek);

		rr_crypto_cleanse(kek, sizeof(kek));

		if (kst != RR_OK) {
			RR_LOG_ERROR("%s (kek_path = %s)", kek_problem(kst), cfg.global.kek_path);
			return 1;
		}
	}

	rr_ext_manager_t *ext = NULL;
	rr_status_t st = load_extensions(&cfg.global, &ext);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot load the extensions, status %d", (int) st);
		return 1;
	}

	rr_server_t *srv = NULL;

	st = rr_server_create(&cfg, &srv);

	if (st == RR_OK) {
		if (cfg.global.peer_count > 0) {
			RR_LOG_INFO("rrd ready, node links on %s:%u (TLS 1.3, mTLS)", cfg.global.listen_addr,
			            (unsigned) cfg.global.listen_port);
		} else {
			RR_LOG_INFO("Ratchet Relay Server (rrd) ready, single node, no network listener (no peers)");
		}

		st = rr_server_run(srv);
		rr_server_destroy(srv);
	}

	rr_ext_unload(ext);

	if (st != RR_OK) {
		RR_LOG_ERROR("server failed with status %d", (int) st);
		return 1;
	}

	return 0;
}
