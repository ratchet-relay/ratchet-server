/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_args.h"
#include "ratchet/abi/ext.h"
#include "ratchet/config/config.h"
#include "ratchet/config/config_memory.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/logfile.h"
#include "ratchet/platform/memory.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/signal.h"
#include "ratchet/server/pidfile.h"
#include "ratchet/server/server.h"
#include "ratchet/server/shutdown.h"
#include "server_extinfo_internal.h"
#include "server_extload_internal.h"

#define USAGE                                                                                      \
	"Usage: rrd [options]\n"                                                                       \
	"       rrd --extension-info=MODULE\n"                                                         \
	"       rrd --extension-check=MODULE [--config=FILE] [-D DIR]\n\n"                             \
	"Run the Ratchet Relay server in the foreground.\n\n"                                          \
	"Options:\n"                                                                                   \
	"  --config=FILE            config file (default: DIR/rr.conf with -D or RRDATA, else\n"       \
	"                           %s)\n"                                                             \
	"  -D DIR                   data directory, the base of relative paths in the config\n"        \
	"                           (default: RRDATA, else the data directory of the install)\n"       \
	"  --check                  read and check the config file, and start nothing\n"               \
	"  --print-pid-file         print the pid_file of the config\n"                                \
	"  --print-log-file         print the log file of the config\n"                                \
	"  --extension-info=MODULE  print the name and the settings of an extension file\n"            \
	"  --extension-check=MODULE check the values in [ext.NAME] of the config against the\n"        \
	"                           extension; a setting it does not declare is not checked\n"         \
	"  -h, --help               show this text\n"                                                  \
	"  -v, --version            show the version\n"

enum {
	OPT_CONFIG = CLI_OPT_FIRST_FREE,
	OPT_CHECK,
	OPT_PRINT_PID,
	OPT_PRINT_LOG,
	OPT_EXT_INFO,
	OPT_EXT_CHECK
};

/* While a shutdown runs, the current step is logged again at this interval. */
#define SHUTDOWN_WATCH_MS 5000u

/* The signal thread reads srv. Both threads take mu to set or use it. */
typedef struct run_state {
	rr_mutex_t mu;
	rr_server_t *srv;
	atomic_bool stopping;
} run_state_t;

static run_state_t g_run;

static void stop_server(run_state_t *rs)
{
	if (rr_mutex_lock(&rs->mu) != RR_OK) {
		return;
	}

	if (rs->srv != NULL) {
		rr_server_stop(rs->srv);
	}

	rr_status_t st = rr_mutex_unlock(&rs->mu);

	RR_UNUSED(st);
}

/* A failed reopen keeps the old file and logs an ERROR into it. */
static void reopen_log_file(const char *signal_name)
{
	const char *path = rr_logfile_path();

	if (path == NULL) {
		return;
	}

	rr_status_t st = rr_logfile_reopen();

	if (st == RR_OK) {
		RR_LOG_INFO("received %s: log file opened again (file = %s)", signal_name, path);
	} else {
		RR_LOG_ERROR("received %s: cannot open the log file again, the old file stays in use, "
		             "status %d (file = %s)",
		             signal_name, (int) st, path);
	}
}

/* Before the server runs there is no config to reload: only the log file opens again. */
static void reload_server(run_state_t *rs, const char *signal_name)
{
	if (rr_mutex_lock(&rs->mu) != RR_OK) {
		return;
	}

	if (rs->srv != NULL && !atomic_load(&rs->stopping)) {
		RR_LOG_INFO("received %s: reloading the configuration", signal_name);
		rr_server_request_reload(rs->srv);
	} else if (rs->srv == NULL) {
		reopen_log_file(signal_name);
	}

	rr_status_t st = rr_mutex_unlock(&rs->mu);

	RR_UNUSED(st);
}

static void on_signal(rr_signal_kind_t kind, int signo, void *ctx)
{
	run_state_t *rs = ctx;
	const char *name = rr_signal_name(signo);

	if (kind == RR_SIGNAL_RELOAD) {
		reload_server(rs, name);
		return;
	}

	if (atomic_exchange(&rs->stopping, true)) {
		uint64_t ms = 0;
		const char *step = rr_shutdown_current(&ms);

		RR_LOG_WARN("received %s again: shutdown is already in progress (%s, for %llu s), waiting "
		            "for it to finish; a SIGKILL is safe, the next start recovers from the log",
		            name, step != NULL ? step : "starting", (unsigned long long) (ms / 1000u));
		return;
	}

	RR_LOG_WARN("received %s: shutting down gracefully", name);
	rr_shutdown_step("waiting for the run loop to stop (it finishes the current tick)");

	if (rr_shutdown_watch_start(SHUTDOWN_WATCH_MS) != RR_OK) {
		RR_LOG_WARN("cannot start the shutdown progress log, steps are still logged");
	}

	stop_server(rs);
}

static const char *pidfile_problem(rr_status_t st)
{
	switch (st) {
		case RR_ERR_EXISTS:
			return "another rrd already uses this pid file: each node needs its own pid_file";
		case RR_ERR_INVALID:
			return "the pid file is not a regular file (a symlink is not followed)";
		default:
			return "cannot check the pid file";
	}
}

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
	       make_dir("data_dir", g->data_dir);
}

_Static_assert(RR_EXTENSIONS_MAX == RR_EXT_MAX, "the config and the loader agree on the limit");

static rr_status_t load_extensions(const rr_config_t *cfg, const rr_ext_seal_t *seal,
                                   rr_ext_manager_t **out)
{
	const rr_global_config_t *g = &cfg->global;
	rr_ext_spec_t specs[RR_EXT_MAX];
	rr_extload_t x;

	for (uint32_t i = 0; i < g->extension_count; i++) {
		specs[i].path = g->extensions[i].path;
	}

	rr_extload_build(&x, cfg, seal);

	return rr_ext_load(specs, g->extension_count, &x.settings, out);
}

#define MB_BYTES (1ull << 20)

/* Resolve and check the memory settings, then set the limits before any extension loads. */
static bool apply_memory_limits(rr_global_config_t *g, rr_memory_plan_t *plan)
{
	uint64_t detected = 0;
	uint64_t available = 0;
	char err[256];

	rr_status_t st = rr_memory_detect(&detected, &available);

	if (st != RR_OK) {
		detected = 0;
		available = 0;
		RR_LOG_WARN("cannot detect the memory of this machine, status %d", (int) st);
	}

	if (rr_config_memory_plan(g, detected, available, plan, err, sizeof(err)) != RR_OK) {
		RR_LOG_ERROR("%s", err);
		return false;
	}

	if (plan->over_available) {
		RR_LOG_WARN("max_allocated_memory is larger than the memory available now "
		            "(max_allocated_memory = %llu MB, available = %llu MB)",
		            (unsigned long long) (plan->total / MB_BYTES),
		            (unsigned long long) (available / MB_BYTES));
	}

	rr_mem_set_limit(plan->total - plan->pool);
	g->extension_pool_bytes = plan->pool;
	g->memory_total_bytes = plan->total;
	rr_mem_set_tag_limit(RR_MEM_EXT, plan->pool);
	RR_LOG_INFO(
	    "memory (max_allocated_memory = %llu MB, max_extension_memory = %llu MB, "
	    "machine = %llu MB, available = %llu MB)",
	    (unsigned long long) (plan->total / MB_BYTES), (unsigned long long) (plan->pool / MB_BYTES),
	    (unsigned long long) (detected / MB_BYTES), (unsigned long long) (available / MB_BYTES));
	return true;
}

static void log_startup(const rr_global_config_t *g, const char *config_path)
{
	RR_LOG_INFO("config file %s",
	            config_path != NULL ? config_path : "<datadir>/rr.conf or the default");
	RR_LOG_INFO("data directory %s", g->datadir);
	RR_LOG_INFO("storage (txlog_dir = %s, data_dir = %s)", g->txlog_dir, g->data_dir);
	RR_LOG_INFO("%u extension(s)", (unsigned) g->extension_count);
	RR_LOG_INFO("role (server_role = %s, zone = %s, tags = %u)",
	            rr_server_role_name(g->server_role), g->zone[0] != '\0' ? g->zone : "<host>",
	            (unsigned) g->tag_count);
	RR_LOG_INFO("encryption %s", g->encryption_enabled ? "on" : "off");
	RR_LOG_INFO("threads (network = %u, node_connection = %u, client_worker = %u, writer = %u)",
	            (unsigned) g->network_threads, (unsigned) g->node_connection_threads,
	            (unsigned) g->client_worker_threads, (unsigned) g->writer_threads);
}

static void log_ready(const rr_global_config_t *g)
{
	if (g->server_role == RR_ROLE_CLUSTERED) {
		RR_LOG_INFO("rrd ready, node links on %s:%u (TLS 1.3, mTLS)", g->listen_addr,
		            (unsigned) g->listen_port);
	} else {
		RR_LOG_INFO(
		    "Ratchet Relay Server (rrd) ready, standalone, no node links (server_role = %s)",
		    rr_server_role_name(g->server_role));
	}
}

/* Runs one server. Returns true when it was founded and must start again as a member. */
static bool run_once(rr_config_t *cfg, rr_ext_manager_t **ext, const rr_ext_seal_t *seal_ops,
                     bool first, rr_status_t *status)
{
	rr_server_t *srv = NULL;
	rr_file_t pid_file;

	*status = rr_server_create(cfg, &srv);

	if (*status != RR_OK) {
		return false;
	}

	rr_server_set_extensions(srv, ext);
	rr_srvext_set_seal(srv, seal_ops);
	*status = rr_pidfile_write(cfg->global.pid_file, &pid_file);

	if (*status != RR_OK) {
		RR_LOG_ERROR("cannot write the pid file, status %d (pid_file = %s)", (int) *status,
		             cfg->global.pid_file);
		rr_server_destroy(srv);
		return false;
	}

	if (first) {
		log_ready(&cfg->global);
	}

	/* A signal that came before this point could not stop the server: do it now. */
	if (rr_mutex_lock(&g_run.mu) == RR_OK) {
		g_run.srv = srv;

		if (atomic_load(&g_run.stopping)) {
			rr_server_stop(srv);
		}

		rr_status_t ust = rr_mutex_unlock(&g_run.mu);

		RR_UNUSED(ust);
	}

	*status = rr_server_run(srv);

	if (rr_mutex_lock(&g_run.mu) == RR_OK) {
		g_run.srv = NULL;

		rr_status_t ust = rr_mutex_unlock(&g_run.mu);

		RR_UNUSED(ust);
	}

	bool again = *status == RR_OK && rr_server_founded(srv) && !atomic_load(&g_run.stopping);

	rr_server_destroy(srv);
	rr_pidfile_remove(cfg->global.pid_file, &pid_file);
	return again;
}

static rr_status_t run_server(rr_config_t *cfg, rr_ext_manager_t **ext,
                              const rr_ext_seal_t *seal_ops)
{
	rr_status_t st;
	bool first = true;

	while (run_once(cfg, ext, seal_ops, first, &st)) {
		RR_LOG_INFO("founding: the member list was saved, restarting as a member");
		first = false;
	}

	return st;
}

int main(int argc, char **argv)
{
	const char *datadir = getenv("RRDATA");
	const char *path = NULL;
	bool check_only = false;
	bool print_pid = false;
	bool print_log = false;

	static const struct option longopts[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"version", no_argument, NULL, CLI_OPT_VERSION},
	    {"config", required_argument, NULL, OPT_CONFIG},
	    {"check", no_argument, NULL, OPT_CHECK},
	    {"print-pid-file", no_argument, NULL, OPT_PRINT_PID},
	    {"print-log-file", no_argument, NULL, OPT_PRINT_LOG},
	    {"extension-info", required_argument, NULL, OPT_EXT_INFO},
	    {"extension-check", required_argument, NULL, OPT_EXT_CHECK},
	    {NULL, 0, NULL, 0}};
	const char *ext_info = NULL;
	const char *ext_check = NULL;
	bool dir_given = false;
	int code;

	while ((code = cli_getopt(argc, argv, "D:", longopts)) != -1) {
		switch (code) {
			case 'D':
				datadir = optarg;
				dir_given = true;
				break;
			case OPT_CONFIG:
				path = optarg;
				break;
			case OPT_CHECK:
				check_only = true;
				break;
			case OPT_PRINT_PID:
				print_pid = true;
				break;
			case OPT_PRINT_LOG:
				print_log = true;
				break;
			case OPT_EXT_INFO:
				ext_info = optarg;
				break;
			case OPT_EXT_CHECK:
				ext_check = optarg;
				break;
			case 'h':
				printf(USAGE, rr_config_default_path());
				return CLI_EXIT_OK;
			case CLI_OPT_VERSION:
				cli_print_version("rrd");
				return CLI_EXIT_OK;
			default:
				fprintf(stderr, USAGE, rr_config_default_path());
				return CLI_EXIT_USAGE;
		}
	}

	int modes = (ext_info != NULL) + (ext_check != NULL) + check_only + print_pid + print_log;
	bool info_alone = ext_info == NULL || (path == NULL && !dir_given);

	if (optind != argc || modes > 1 || !info_alone) {
		fprintf(stderr, USAGE, rr_config_default_path());
		return CLI_EXIT_USAGE;
	}

	if (ext_info != NULL) {
		return rr_extinfo_describe(ext_info);
	}

	if (ext_check != NULL) {
		return rr_extinfo_check(ext_check, datadir, path);
	}

	static rr_config_t cfg;
	char err[256];

	rr_config_defaults(&cfg);

	if (rr_config_load(&cfg, datadir, path, err, sizeof(err)) != RR_OK ||
	    rr_config_validate(&cfg, err, sizeof(err)) != RR_OK) {
		fprintf(stderr, "rrd: config error: %s\n", err);
		return 1;
	}

	if (print_pid || print_log) {
		puts(print_pid ? cfg.global.pid_file : cfg.global.log_file);
		return 0;
	}

	cfg.global.listener = true;

	if (check_only) {
		printf("rrd: config ok (%s)\n", path != NULL ? path : rr_config_default_path());
		return 0;
	}

	if (strcmp(cfg.global.log_file, RR_LOG_FILE_STDERR) != 0) {
		rr_status_t fst = rr_logfile_open(cfg.global.log_file);

		if (fst != RR_OK) {
			fprintf(stderr, "rrd: cannot open the log file, status %d (file = %s)\n", (int) fst,
			        cfg.global.log_file);
			return 1;
		}
	}

	rr_log_set_level(cfg.global.log_level);
	rr_log_set_format(cfg.global.log_format);
	RR_LOG_INFO("rrd starting, log level %s, log format %s",
	            rr_log_level_name(cfg.global.log_level), rr_log_format_name(cfg.global.log_format));

	rr_memory_plan_t mem_plan;

	if (!apply_memory_limits(&cfg.global, &mem_plan)) {
		return 1;
	}

	if (!make_dirs(&cfg.global)) {
		return 1;
	}

	rr_storage_lock_t lock;
	const char *lock_setting = NULL;
	const char *lock_dir = NULL;
	rr_status_t lst = rr_storage_lock(&cfg.global, &lock, &lock_setting, &lock_dir);

	if (lst != RR_OK) {
		RR_LOG_ERROR(lst == RR_ERR_EXISTS
		                 ? "another rrd already uses this folder, status %d (%s = %s)"
						 : "cannot lock the folder, status %d (%s = %s)",
		             (int) lst, lock_setting, lock_dir);
		return 1;
	}

	lst = rr_pidfile_check(cfg.global.pid_file);

	if (lst != RR_OK) {
		RR_LOG_ERROR("%s, status %d (pid_file = %s)", pidfile_problem(lst), (int) lst,
		             cfg.global.pid_file);
		return 1;
	}

	log_startup(&cfg.global, path);

	rr_extseal_t seal;
	const rr_ext_seal_t *seal_ops = NULL;

	memset(&seal, 0, sizeof(seal));

	if (cfg.global.encryption_enabled) {
		rr_status_t kst = rr_extseal_open(&seal, cfg.global.kek_path);

		if (kst != RR_OK) {
			RR_LOG_ERROR("%s (kek_path = %s)", kek_problem(kst), cfg.global.kek_path);
			return 1;
		}

		seal_ops = &seal.ops;
	}

	/* First, before any thread exists, so every thread inherits the signal block. */
	rr_signal_t sig;

	atomic_init(&g_run.stopping, false);

	if (rr_mutex_init(&g_run.mu) != RR_OK || rr_signal_start(&sig, on_signal, &g_run) != RR_OK) {
		RR_LOG_ERROR("cannot start the signal handling");
		rr_extseal_close(&seal);
		return 1;
	}

	rr_ext_manager_t *ext = NULL;
	rr_status_t st = load_extensions(&cfg, seal_ops, &ext);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot load the extensions, status %d", (int) st);
		rr_extseal_close(&seal);
		rr_signal_stop(&sig);
		return 1;
	}

	st = run_server(&cfg, &ext, seal_ops);

	rr_shutdown_step("unloading the extensions");
	rr_ext_unload(ext);
	rr_extseal_close(&seal);

	if (atomic_load(&g_run.stopping)) {
		RR_LOG_WARN("shutdown complete");
	}

	rr_shutdown_watch_stop();
	rr_signal_stop(&sig);
	rr_mutex_destroy(&g_run.mu);
	rr_storage_unlock(&lock);

	if (st != RR_OK) {
		RR_LOG_ERROR("server failed with status %d", (int) st);
		return 1;
	}

	return 0;
}
