/* SPDX-License-Identifier: AGPL-3.0-only */

#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/socket.h"
#include "ratchet/server/pidfile.h"
#include "ratchet/storage/metafile.h"
#include "testpki.h"
#include "testport.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "testdata/rrd_signal.d"
#define LOG ROOT "/rrd.log"
#define LOG2 ROOT "/rrd2.log"
#define FILE_LOG ROOT "/logs/rrd.log"
#define PIDFILE ROOT "/run/rrd.pid"
#define GROUP_DIR ROOT "/data/txlog/1"

static uint16_t rrd_port;

static void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

static void rm_tree(const char *path);

static rr_status_t rm_visit(const char *name, void *ctx)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", (const char *) ctx, name);

	if (rr_file_unlink(path) != RR_OK) {
		rm_tree(path);
	}

	return RR_OK;
}

static void rm_tree(const char *path)
{
	char base[512];

	snprintf(base, sizeof(base), "%s", path);

	if (rr_dir_list(path, rm_visit, base) == RR_OK) {
		rr_dir_remove(path);
	}
}

/* A certificate for the node, a config that needs nothing else, and an empty data directory. */
static int make_setup(void)
{
	char cwd[256];
	char cert[512];
	char key[512];
	char ca_path[512];
	rrt_ca_t ca;
	uint16_t port = rrt_port_reserve();
	FILE *f;

	CHECK(port != 0);
	rrd_port = port;
	rm_tree(ROOT);
	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
	CHECK(rr_dir_create("testdata") == RR_OK);
	CHECK(rr_dir_create(ROOT) == RR_OK && rr_dir_create(ROOT "/etc") == RR_OK);
	snprintf(cert, sizeof(cert), "%s/" ROOT "/etc/node.crt", cwd);
	snprintf(key, sizeof(key), "%s/" ROOT "/etc/node.key", cwd);
	snprintf(ca_path, sizeof(ca_path), "%s/" ROOT "/etc/ca.crt", cwd);
	CHECK(rrt_ca_create(&ca, "rrd signal test ca") == 0);
	CHECK(rrt_ca_write(&ca, ca_path) == 0);
	CHECK(rrt_issue_node(&ca, "127.0.0.1", port, cert, key) == 0);
	CHECK(rrt_issue_node(&ca, "127.0.0.1", port, ROOT "/etc/node2.crt", ROOT "/etc/node2.key") ==
	      0);
	rrt_ca_free(&ca);

	/* The first file logs to stderr, which the tests redirect to LOG. The second logs to a file. */
	const char *confs[4] = {ROOT "/etc/rr.conf", ROOT "/etc/rr-file.conf", ROOT "/etc/rr-bad.conf",
	                        ROOT "/etc/rr-forming.conf"};

	for (int i = 0; i < 4; i++) {
		char log_setting[600];

		if (i == 0 || i == 3) {
			snprintf(log_setting, sizeof(log_setting), "stderr");
		} else if (i == 1) {
			snprintf(log_setting, sizeof(log_setting), "%s/" FILE_LOG, cwd);
		} else {
			snprintf(log_setting, sizeof(log_setting), "%s/" ROOT "/etc/rr.conf/rrd.log", cwd);
		}

		f = fopen(confs[i], "w");
		CHECK(f != NULL);
		fprintf(f,
		        "[server]\n%s"
		        "listen_addr = 127.0.0.1\nlisten_port = %u\n"
		        "tls_cert = %s\ntls_key = %s\ntls_ca = %s\npid_file = %s/" PIDFILE
		        "\n\n[security]\nfile_encryption_enabled = false\n\n"
		        "[topic_defaults]\nencryption = false\n\n[logging]\nlevel = info\nfile = %s\n",
		        i == 3 ? "server_role = clustered\n" : "", (unsigned) port, cert, key, ca_path, cwd,
		        log_setting);
		fclose(f);
	}

	return 0;
}

/* The log of the child so far. */
static int log_has(const char *text)
{
	static char buf[1 << 16];
	FILE *f = fopen(LOG, "r");
	size_t n;

	if (f == NULL) {
		return 0;
	}

	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, text) != NULL;
}

static int wait_log(const char *text, long ms)
{
	for (long waited = 0; waited < (long) rrt_ms((uint64_t) ms); waited += 20) {
		if (log_has(text)) {
			return 0;
		}

		sleep_ms(20);
	}

	return 1;
}

/* The open file limits of the next child. 0 leaves them alone. */
static rlim_t g_soft_files;
static rlim_t g_hard_files;

/* Children not reaped yet: a failed check returns at once, and the exit handler stops them. */
static pid_t g_children[4];

static int child_track(pid_t pid)
{
	for (size_t i = 0; i < sizeof(g_children) / sizeof(g_children[0]); i++) {
		if (g_children[i] == 0) {
			g_children[i] = pid;
			return 0;
		}
	}

	return 1;
}

static void child_forget(pid_t pid)
{
	for (size_t i = 0; i < sizeof(g_children) / sizeof(g_children[0]); i++) {
		if (g_children[i] == pid) {
			g_children[i] = 0;
		}
	}
}

static void stop_children(void)
{
	for (size_t i = 0; i < sizeof(g_children) / sizeof(g_children[0]); i++) {
		if (g_children[i] != 0) {
			fprintf(stderr, "stopping rrd child %d left by a failed check\n", (int) g_children[i]);
			kill(g_children[i], SIGKILL);
			waitpid(g_children[i], NULL, 0);
			g_children[i] = 0;
		}
	}
}

/* rrd starts with its signals ignored, as a shell's background job starts with SIGINT ignored. */
static bool g_ignore_signals;

/* Runs rrd with its output in log. A NULL check flag means a normal start. */
static pid_t spawn(const char *log, const char *conf, const char *datadir, const char *check)
{
	/* The log of the last run must not satisfy wait_log before the new child truncates it. */
	unlink(log);

	pid_t pid = fork();

	if (pid == 0) {
		int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (fd < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
			_exit(90);
		}

		struct rlimit r = {.rlim_cur = g_soft_files, .rlim_max = g_hard_files};

		if (g_hard_files != 0 && setrlimit(RLIMIT_NOFILE, &r) != 0) {
			_exit(92);
		}

		if (g_ignore_signals &&
		    (signal(SIGINT, SIG_IGN) == SIG_ERR || signal(SIGTERM, SIG_IGN) == SIG_ERR ||
		     signal(SIGHUP, SIG_IGN) == SIG_ERR || signal(SIGUSR2, SIG_IGN) == SIG_ERR)) {
			_exit(93);
		}

		execl(RRD_PATH, "rrd", "--config", conf, "-D", datadir, check, (char *) NULL);
		_exit(91);
	}

	if (pid > 0 && child_track(pid) != 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -1;
	}

	return pid;
}

static pid_t start_rrd(void)
{
	return spawn(LOG, ROOT "/etc/rr.conf", ROOT "/data", NULL);
}

static int pidfile_is(pid_t pid)
{
	char text[32] = {0};
	char want[32];
	FILE *f = fopen(PIDFILE, "r");

	if (f == NULL) {
		return 0;
	}

	size_t n = fread(text, 1, sizeof(text) - 1, f);

	fclose(f);
	text[n] = '\0';
	snprintf(want, sizeof(want), "%d\n", (int) pid);
	return strcmp(text, want) == 0;
}

/* The exit status of the child within ms, or -1 when it still runs. */
static int wait_exit(pid_t pid, long ms)
{
	for (long waited = 0; waited < (long) rrt_ms((uint64_t) ms); waited += 20) {
		int status = 0;
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid) {
			child_forget(pid);
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		}

		sleep_ms(20);
	}

	return -1;
}

/* One run: start, check it is up, send sig, check the shutdown steps and the exit status. */
static int run_and_stop(int sig, const char *name)
{
	pid_t pid = start_rrd();
	rr_meta_t m;
	char want[64];

	CHECK(pid > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);

	/* The default group opens after ready, once the founding list is applied. */
	CHECK(wait_log("group default is led by node", 20000) == 0);
	CHECK(pidfile_is(pid));
	CHECK(kill(pid, sig) == 0);
	CHECK(wait_exit(pid, 30000) == 0);
	CHECK(access(PIDFILE, F_OK) != 0);

	snprintf(want, sizeof(want), "received %s: shutting down gracefully", name);
	CHECK(log_has(want));
	CHECK(log_has("shutdown: waiting for the run loop to stop"));
	CHECK(log_has("shutdown: stopping the node links"));
	CHECK(log_has("shutdown: stopping consensus"));
	CHECK(log_has("shutdown: saving the final checkpoint"));
	CHECK(log_has("shutdown: unloading the extensions"));
	CHECK(log_has("shutdown complete"));
	CHECK(!log_has("the final checkpoint failed"));

	CHECK(rr_meta_load(GROUP_DIR, 1, &m) == RR_OK);
	rr_meta_free(&m);
	return 0;
}

/* Replace the first from with to in a file, then append more. */
static int conf_edit(const char *path, const char *from, const char *to, const char *more)
{
	static char buf[1 << 14];
	FILE *f = fopen(path, "r");
	char *at;
	size_t n;

	CHECK(f != NULL);
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	at = strstr(buf, from);
	CHECK(at != NULL);

	f = fopen(path, "w");
	CHECK(f != NULL);
	fwrite(buf, 1, (size_t) (at - buf), f);
	fputs(to, f);
	fputs(at + strlen(from), f);
	fputs(more, f);
	fclose(f);
	return 0;
}

/* SIGHUP reads the config again: live settings change, others are reported, a bad file is not. */
static int test_reload(void)
{
	pid_t pid = start_rrd();

	CHECK(pid > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);

	/* A restart-only change (network_threads) and two live ones. */
	CHECK(conf_edit(
	          ROOT "/etc/rr.conf", "level = info", "level = debug",
	          "\n[storage]\ncheckpoint_interval = 7s\n\n[resources]\nnetwork_threads = 3\n") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("reload done: 2 setting(s) applied, 1 need a restart", 10000) == 0);
	CHECK(log_has("[logging] level changed from 'info' to 'debug'"));
	CHECK(log_has("[storage] checkpoint_interval changed from '30000 ms' to '7000 ms'"));
	CHECK(log_has("[resources] network_threads changed from '2' to '3': needs a restart"));

	/* Settings that client threads read are live too. */
	CHECK(conf_edit(
	          ROOT "/etc/rr.conf", "listen_addr = 127.0.0.1",
	          "listen_addr = 127.0.0.1\nmax_connections = 100\nclient_keepalive_ms = 5000\n"
	          "handshake_timeout = 3s",
	          "\n[consume]\nwindow_messages = 50\n\n[transactions]\ntxn_max_messages = 77\n") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("reload done: 5 setting(s) applied, 1 need a restart", 10000) == 0);
	CHECK(log_has("[server] max_connections changed from '256' to '100'"));
	CHECK(log_has("[server] handshake_timeout changed from '1000 ms' to '3000 ms'"));
	CHECK(log_has("[transactions] txn_max_messages changed from '1000' to '77'"));

	/* A silent connection is now kept 3 s, not the 1 s of the start. */
	rr_socket_t raw;
	uint64_t t0 = 0;
	uint64_t t1 = 0;

	CHECK(rr_socket_connect("127.0.0.1", rrd_port, 2000, &raw) == RR_OK);
	CHECK(rr_clock_monotonic_us(&t0) == RR_OK);
	CHECK(rr_socket_wait_readable(&raw, (uint32_t) rrt_ms(8000u)) == RR_OK);
	CHECK(rr_clock_monotonic_us(&t1) == RR_OK);
	rr_socket_close(&raw);
	CHECK(t1 - t0 >= 2500000u && t1 - t0 < rrt_ms(8000u) * 1000u);

	/* More connections than the slot table of this run has needs a restart. */
	CHECK(conf_edit(ROOT "/etc/rr.conf", "max_connections = 100", "max_connections = 512", "") ==
	      0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("max_connections = 512 is above the 256 of the start: needs a restart", 10000) ==
	      0);
	CHECK(conf_edit(ROOT "/etc/rr.conf", "max_connections = 512", "max_connections = 100", "") ==
	      0);

	/* The reserved counts follow the same rule. */
	CHECK(conf_edit(ROOT "/etc/rr.conf", "max_connections = 100",
	                "max_connections = 100\nreserved_admin_connections = 9", "") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("reserved_admin_connections = 9 is above the 4 of the start: needs a restart",
	               10000) == 0);
	CHECK(conf_edit(ROOT "/etc/rr.conf", "max_connections = 100\nreserved_admin_connections = 9",
	                "max_connections = 100", "") == 0);

	/* Other TLS files that load are used for new connections. */
	CHECK(conf_edit(ROOT "/etc/rr.conf", "etc/node.crt", "etc/node2.crt", "") == 0);
	CHECK(conf_edit(ROOT "/etc/rr.conf", "etc/node.key", "etc/node2.key", "") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("the new TLS files are in use", 10000) == 0);
	CHECK(wait_log("[server] tls_cert changed from", 10000) == 0);
	CHECK(wait_log("[server] tls_key changed from", 10000) == 0);

	/* A key that does not load keeps the old files, and the next reload tries again. */
	CHECK(conf_edit(ROOT "/etc/rr.conf", "etc/node2.key", "etc/missing.key", "") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("cannot load the new TLS files", 10000) == 0);
	CHECK(wait_log("0 setting(s) applied, 1 need a restart, 1 failed", 10000) == 0);
	CHECK(conf_edit(ROOT "/etc/rr.conf", "etc/missing.key", "etc/node2.key", "") == 0);

	/* A file that does not parse changes nothing, and the server runs on. */
	CHECK(conf_edit(ROOT "/etc/rr.conf", "[server]", "[nope]\nx = 1\n[server]", "") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("reload failed, the running settings are unchanged", 10000) == 0);
	CHECK(wait_exit(pid, 300) == -1);
	CHECK(conf_edit(ROOT "/etc/rr.conf", "[nope]\nx = 1\n", "", "") == 0);

	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, 30000) == 0);
	return 0;
}

/* A second signal must not cut the shutdown short: the exit is still clean. */
static int test_repeated_signal(void)
{
	pid_t pid = start_rrd();

	CHECK(pid > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(kill(pid, SIGTERM) == 0);
	kill(pid, SIGTERM);
	kill(pid, SIGINT);
	CHECK(wait_exit(pid, 30000) == 0);
	CHECK(log_has("shutdown complete"));
	return 0;
}

/* A second rrd on a locked data directory stops at once and leaves the first one alone. */
static int test_second_instance(void)
{
	pid_t first = start_rrd();

	CHECK(first > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);

	pid_t second = spawn(LOG2, ROOT "/etc/rr.conf", ROOT "/data", NULL);

	CHECK(second > 0);
	CHECK(wait_exit(second, 20000) == 1);
	CHECK(pidfile_is(first));
	CHECK(wait_exit(first, 300) == -1);
	CHECK(kill(first, SIGTERM) == 0);
	CHECK(wait_exit(first, 30000) == 0);
	CHECK(access(PIDFILE, F_OK) != 0);
	return 0;
}

static int text_has(const char *path, const char *text);

/* --check reads and validates the file and starts nothing: no folder, no lock, no pid file. */
static int test_check_only(void)
{
	FILE *f = fopen(ROOT "/bad.conf", "w");

	CHECK(f != NULL);
	fputs("[server]\nlisten_port = 70000\n", f);
	fclose(f);

	pid_t ok = spawn(LOG2, ROOT "/etc/rr.conf", ROOT "/data-check", "--check");

	CHECK(ok > 0);
	CHECK(wait_exit(ok, 20000) == 0);
	CHECK(access(ROOT "/data-check", F_OK) != 0);
	CHECK(access(PIDFILE, F_OK) != 0);

	/* rr_ctl reads the paths from rrd, so the options must print them and start nothing. */
	pid_t pp = spawn(LOG2, ROOT "/etc/rr.conf", ROOT "/data-check", "--print-pid-file");

	CHECK(pp > 0);
	CHECK(wait_exit(pp, 20000) == 0);
	CHECK(text_has(LOG2, PIDFILE));

	pid_t pl = spawn(LOG2, ROOT "/etc/rr-file.conf", ROOT "/data-check", "--print-log-file");

	CHECK(pl > 0);
	CHECK(wait_exit(pl, 20000) == 0);
	CHECK(text_has(LOG2, FILE_LOG));
	CHECK(access(ROOT "/data-check", F_OK) != 0);

	pid_t bad = spawn(LOG2, ROOT "/bad.conf", ROOT "/data-check", "--check");

	CHECK(bad > 0);
	CHECK(wait_exit(bad, 20000) == 1);
	CHECK(access(ROOT "/data-check", F_OK) != 0);
	return 0;
}

static int text_has(const char *path, const char *text)
{
	static char buf[1 << 16];
	FILE *f = fopen(path, "r");

	if (f == NULL) {
		return 0;
	}

	size_t n = fread(buf, 1, sizeof(buf) - 1, f);

	fclose(f);
	buf[n] = '\0';
	return strstr(buf, text) != NULL;
}

static int wait_text(const char *path, const char *text, long ms)
{
	for (long waited = 0; waited < (long) rrt_ms((uint64_t) ms); waited += 20) {
		if (text_has(path, text)) {
			return 1;
		}

		sleep_ms(20);
	}

	return 0;
}

/* Lines go to the file (made with its folder, mode 0640 less umask), and SIGHUP opens it again. */
static int test_log_file(void)
{
	struct stat sb;
	pid_t pid = spawn(LOG2, ROOT "/etc/rr-file.conf", ROOT "/data", NULL);

	CHECK(pid > 0);
	CHECK(wait_text(FILE_LOG, "rrd) ready", 20000));
	CHECK(stat(FILE_LOG, &sb) == 0 && (sb.st_mode & 0027) == 0);
	CHECK(!text_has(LOG2, "rrd) ready"));

	/* Rotation: move the file, send SIGHUP, and the new lines go to a new file at the same path. */
	CHECK(rename(FILE_LOG, FILE_LOG ".1") == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_text(FILE_LOG, "log file opened again", 5000));
	CHECK(!text_has(FILE_LOG, "rrd) ready"));
	CHECK(text_has(FILE_LOG ".1", "rrd) ready"));

	/* A path that cannot be opened again keeps the old file and logs an ERROR into it. */
	CHECK(rename(FILE_LOG, FILE_LOG ".2") == 0);
	CHECK(rr_dir_create(FILE_LOG) == RR_OK);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_text(FILE_LOG ".2", "cannot open the log file again", 5000));
	CHECK(wait_exit(pid, 300) == -1);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, 30000) == 0);
	return 0;
}

#define OTHER_CONF ROOT "/etc/rr-other.conf"

/* The config of another node of this host: its own port and certificate, and this pid file. */
static int write_other_conf(const char *path, const char *pid_file)
{
	char cwd[256];
	rrt_ca_t ca;
	uint16_t port = rrt_port_reserve();
	FILE *f;

	CHECK(port != 0 && port != rrd_port);
	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
	CHECK(rrt_ca_create(&ca, "rrd signal other ca") == 0);
	CHECK(rrt_ca_write(&ca, ROOT "/etc/other-ca.crt") == 0);
	CHECK(rrt_issue_node(&ca, "127.0.0.1", port, ROOT "/etc/other.crt", ROOT "/etc/other.key") ==
	      0);
	rrt_ca_free(&ca);

	f = fopen(path, "w");
	CHECK(f != NULL);
	fprintf(f,
	        "[server]\nlisten_addr = 127.0.0.1\nlisten_port = %u\n"
	        "tls_cert = %s/" ROOT "/etc/other.crt\ntls_key = %s/" ROOT
	        "/etc/other.key\ntls_ca = %s/" ROOT "/etc/other-ca.crt\npid_file = %s/%s\n\n"
	        "[security]\nfile_encryption_enabled = false\n\n"
	        "[topic_defaults]\nencryption = false\n\n[logging]\nlevel = info\nfile = stderr\n",
	        (unsigned) port, cwd, cwd, cwd, cwd, pid_file);
	fclose(f);
	return 0;
}

/*
 * A node with another data directory: the pid file of the running node keeps naming the running
 * node, also when both have the same pid_file.
 */
static int test_shared_pid_file(void)
{
	static const char *const files[2] = {ROOT "/run/other.pid", PIDFILE};
	static const char *const dirs[2] = {ROOT "/data-other-1", ROOT "/data-other-2"};
	pid_t first = start_rrd();

	CHECK(first > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(pidfile_is(first));

	for (int i = 0; i < 2; i++) {
		CHECK(write_other_conf(ROOT "/etc/rr-other.conf", files[i]) == 0);

		pid_t second = spawn(LOG2, ROOT "/etc/rr-other.conf", dirs[i], NULL);
		int code = -1;

		CHECK(second > 0);

		/* It is up, or it refused to start. */
		for (int t = 0; t < 1000 && code == -1 && !text_has(LOG2, "rrd) ready"); t++) {
			code = wait_exit(second, 20);
		}

		CHECK(code != -1 || text_has(LOG2, "rrd) ready"));
		CHECK(code == -1 || (i == 1 && text_has(LOG2, "pid_file")));
		CHECK(wait_exit(first, 100) == -1);

		if (!pidfile_is(first)) {
			fprintf(stderr, "node 1 is pid %d, node 2 is pid %d, %s has: ", (int) first,
			        (int) second, PIDFILE);

			FILE *f = fopen(PIDFILE, "r");

			for (int c = f != NULL ? fgetc(f) : EOF; c != EOF; c = fgetc(f)) {
				fputc(c, stderr);
			}

			if (f != NULL) {
				fclose(f);
			}
		}

		CHECK(pidfile_is(first));

		if (code == -1) {
			CHECK(kill(second, SIGTERM) == 0);
			CHECK(wait_exit(second, 30000) == 0);
		}

		CHECK(pidfile_is(first));
	}

	CHECK(kill(first, SIGTERM) == 0);
	CHECK(wait_exit(first, 30000) == 0);
	return 0;
}

/* A node that is refused for its pid_file stops before it opens its own storage. */
static int test_pid_file_refused_early(void)
{
	pid_t first = start_rrd();

	CHECK(first > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(access(ROOT "/data/txlog/0", F_OK) == 0);
	CHECK(write_other_conf(OTHER_CONF, PIDFILE) == 0);

	pid_t second = spawn(LOG2, OTHER_CONF, ROOT "/data-other-3", NULL);

	CHECK(second > 0);
	CHECK(wait_exit(second, 20000) == 1);
	CHECK(text_has(LOG2, "another rrd already uses this pid file"));
	CHECK(!text_has(LOG2, "group opened") && !text_has(LOG2, "server listening"));
	CHECK(access(ROOT "/data-other-3/txlog/0", F_OK) != 0);
	CHECK(pidfile_is(first));
	CHECK(kill(first, SIGTERM) == 0);
	CHECK(wait_exit(first, 30000) == 0);
	CHECK(access(PIDFILE, F_OK) != 0);
	return 0;
}

/* The pid file is held from the write to the remove: a second write is refused, nothing changes. */
static int test_pid_file_held(void)
{
	rr_file_t held;
	rr_file_t other;

	CHECK(rr_pidfile_check(PIDFILE) == RR_OK);
	CHECK(rr_pidfile_write(PIDFILE, &held) == RR_OK && held.fd >= 0);
	CHECK(pidfile_is(getpid()));
	CHECK(rr_pidfile_check(PIDFILE) == RR_ERR_EXISTS);
	CHECK(rr_pidfile_write(PIDFILE, &other) == RR_ERR_EXISTS && other.fd < 0);
	CHECK(pidfile_is(getpid()));
	rr_pidfile_remove(PIDFILE, &other);
	CHECK(pidfile_is(getpid()));
	rr_pidfile_remove(PIDFILE, &held);
	CHECK(held.fd < 0 && access(PIDFILE, F_OK) != 0);
	CHECK(rr_pidfile_check(PIDFILE) == RR_OK);

	/* No pid file is asked for. */
	CHECK(rr_pidfile_check("") == RR_OK);
	CHECK(rr_pidfile_write("", &held) == RR_OK && held.fd < 0);
	return 0;
}

/* The pid file is never written through a symlink, and a path that is no file is refused. */
static int test_pid_file_not_regular(void)
{
	static const char *const target = ROOT "/run/target";
	char text[16] = {0};
	rr_file_t f;
	FILE *t = fopen(target, "w");

	CHECK(t != NULL);
	CHECK(fputs("keep", t) >= 0 && fclose(t) == 0);
	CHECK(symlink("target", PIDFILE) == 0);
	CHECK(rr_pidfile_check(PIDFILE) == RR_ERR_INVALID);
	CHECK(rr_pidfile_write(PIDFILE, &f) == RR_ERR_INVALID && f.fd < 0);

	t = fopen(target, "r");
	CHECK(t != NULL);

	bool kept = fgets(text, sizeof(text), t) != NULL && strcmp(text, "keep") == 0;

	CHECK(fclose(t) == 0 && kept);

	pid_t pid = start_rrd();

	CHECK(pid > 0);
	CHECK(wait_exit(pid, 30000) == 1);
	CHECK(wait_log("not a regular file", 1000) == 0);

	/* A link to a missing file creates nothing. */
	CHECK(unlink(target) == 0);
	CHECK(rr_pidfile_check(PIDFILE) == RR_ERR_INVALID);
	CHECK(rr_pidfile_write(PIDFILE, &f) == RR_ERR_INVALID && access(target, F_OK) != 0);
	CHECK(unlink(PIDFILE) == 0);

	CHECK(mkfifo(PIDFILE, 0600) == 0);
	CHECK(rr_pidfile_check(PIDFILE) == RR_ERR_INVALID);
	CHECK(rr_pidfile_write(PIDFILE, &f) == RR_ERR_INVALID && f.fd < 0);
	CHECK(unlink(PIDFILE) == 0);
	return 0;
}

/* A pid file that no running rrd holds is stale, whatever pid it names: the start replaces it. */
static int test_stale_pid_file(void)
{
	FILE *f = fopen(PIDFILE, "w");

	/* The pid of a live process that is not rrd. */
	CHECK(f != NULL);
	fprintf(f, "%d\n", (int) getpid());
	CHECK(fclose(f) == 0);

	pid_t pid = start_rrd();

	CHECK(pid > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(pidfile_is(pid));

	/* A killed rrd leaves its pid file, which then names a dead process, and no lock. */
	CHECK(kill(pid, SIGKILL) == 0);
	CHECK(wait_exit(pid, 30000) == 128 + SIGKILL);
	CHECK(pidfile_is(pid));

	pid_t next = start_rrd();

	CHECK(next > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(pidfile_is(next));
	CHECK(kill(next, SIGTERM) == 0);
	CHECK(wait_exit(next, 30000) == 0);
	CHECK(access(PIDFILE, F_OK) != 0);
	return 0;
}

/* A forming node (clustered, no saved list) stops on a signal like any other node. */
static int test_forming_signal(void)
{
	pid_t pid = spawn(LOG, ROOT "/etc/rr-forming.conf", ROOT "/data-forming", NULL);

	CHECK(pid > 0);
	CHECK(wait_log("rrd ready, node links", 20000) == 0);
	CHECK(wait_log("forming: no member list yet", 5000) == 0);
	CHECK(pidfile_is(pid));
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, 30000) == 0);
	CHECK(access(PIDFILE, F_OK) != 0);
	CHECK(log_has("shutdown complete"));
	CHECK(!log_has("restarting as a member"));
	return 0;
}

/* A log file that cannot be opened stops startup. */
static int test_log_file_refused(void)
{
	pid_t pid = spawn(LOG2, ROOT "/etc/rr-bad.conf", ROOT "/data", NULL);

	CHECK(pid > 0);
	CHECK(wait_exit(pid, 20000) == 1);
	CHECK(text_has(LOG2, "cannot open the log file"));
	return 0;
}

/* rrd raises the soft limit to the hard limit, and refuses a hard limit that is too low. */
static int test_file_limit(void)
{
	g_soft_files = 300;
	g_hard_files = 4000;

	int rc = run_and_stop(SIGTERM, "SIGTERM");

	CHECK(rc == 0 && log_has("open files (limit = 4000"));
	g_hard_files = 300;

	pid_t pid = start_rrd();

	g_soft_files = 0;
	g_hard_files = 0;
	CHECK(pid > 0 && wait_exit(pid, 20000) == 1);
	CHECK(log_has("it is 300 and this node needs") && log_has("max_connections = 256"));
	return 0;
}

/* Started with its signals ignored, rrd still takes SIGINT, and its signal thread still stops. */
static int test_ignored_signals(void)
{
	g_ignore_signals = true;

	int rc = run_and_stop(SIGINT, "SIGINT");

	g_ignore_signals = false;
	CHECK(rc == 0);
	return 0;
}

/* A config with its own absolute storage folders, which -D does not move. */
static int write_shared_conf(const char *path)
{
	char cwd[256];

	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);

	FILE *f = fopen(path, "w");

	CHECK(f != NULL);
	fprintf(f,
	        "[server]\nlisten_addr = 127.0.0.1\nlisten_port = %u\npid_file = rrd.pid\n"
	        "tls_cert = %s/" ROOT "/etc/node.crt\ntls_key = %s/" ROOT "/etc/node.key\n"
	        "tls_ca = %s/" ROOT "/etc/ca.crt\n\n"
	        "[storage]\ntxlog_dir = %s/" ROOT "/shared/txlog\ndata_dir = %s/" ROOT
	        "/shared/topics\ncheckpoint_interval = 3600s\n\n"
	        "[security]\nfile_encryption_enabled = false\n\n"
	        "[topic_defaults]\nencryption = false\n\n[logging]\nlevel = info\nfile = stderr\n",
	        (unsigned) rrd_port, cwd, cwd, cwd, cwd, cwd);
	CHECK(fclose(f) == 0);
	return 0;
}

static bool same_file(const struct stat *a, const struct stat *b)
{
#ifdef __linux__
	/* A new file can get the inode of an old one within the same second. */
	if (a->st_mtim.tv_nsec != b->st_mtim.tv_nsec) {
		return false;
	}
#endif

	return a->st_ino == b->st_ino && a->st_size == b->st_size && a->st_mtime == b->st_mtime;
}

/*
 * A second rrd with another data directory and the same absolute txlog_dir and data_dir stops, and
 * writes nothing over the saved state that the first one owns.
 */
static int test_shared_storage(void)
{
	static const char *const metas[2] = {ROOT "/shared/txlog/0/meta.mta",
	                                     ROOT "/shared/txlog/1/meta.mta"};
	struct stat before[2];
	struct stat idle[2];
	struct stat after[2];

	CHECK(write_shared_conf(ROOT "/etc/rr-shared.conf") == 0);

	pid_t first = -1;

	/* The first stop saves the state of both groups, and the second start runs on it. */
	for (int run = 0; run < 2; run++) {
		first = spawn(LOG, ROOT "/etc/rr-shared.conf", ROOT "/data-first", NULL);
		CHECK(first > 0);
		CHECK(wait_log("rrd) ready", 20000) == 0);
		CHECK(wait_log("group default is led by node", 20000) == 0);

		if (run == 0) {
			CHECK(kill(first, SIGTERM) == 0);
			CHECK(wait_exit(first, 30000) == 0);
		}
	}

	sleep_ms(500);
	CHECK(stat(metas[0], &before[0]) == 0 && stat(metas[1], &before[1]) == 0);

	/* The first rrd alone does not save again: its checkpoint_interval is an hour. */
	sleep_ms(1500);
	CHECK(stat(metas[0], &idle[0]) == 0 && stat(metas[1], &idle[1]) == 0);
	CHECK(same_file(&before[0], &idle[0]) && same_file(&before[1], &idle[1]));

	pid_t second = spawn(LOG2, ROOT "/etc/rr-shared.conf", ROOT "/data-second", NULL);

	CHECK(second > 0);
	CHECK(wait_exit(second, 20000) == 1);
	CHECK(stat(metas[0], &after[0]) == 0 && stat(metas[1], &after[1]) == 0);
	CHECK(wait_exit(first, 300) == -1);
	CHECK(kill(first, SIGTERM) == 0);
	CHECK(wait_exit(first, 30000) == 0);
	CHECK(same_file(&idle[0], &after[0]));
	CHECK(same_file(&idle[1], &after[1]));
	return 0;
}

/*
 * The config of another node (its own port, certificate and pid file) with these storage folders,
 * each a name under ROOT. NULL leaves the default, a folder in the data directory of the node.
 */
static int write_storage_conf(const char *txlog_dir, const char *data_dir)
{
	char cwd[256];
	char text[1200];
	int n;

	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
	CHECK(write_other_conf(OTHER_CONF, ROOT "/run/other.pid") == 0);
	n = snprintf(text, sizeof(text), "[storage]\n");

	if (txlog_dir != NULL) {
		n += snprintf(text + n, sizeof(text) - (size_t) n, "txlog_dir = %s/" ROOT "/%s\n", cwd,
		              txlog_dir);
	}

	if (data_dir != NULL) {
		n += snprintf(text + n, sizeof(text) - (size_t) n, "data_dir = %s/" ROOT "/%s\n", cwd,
		              data_dir);
	}

	snprintf(text + n, sizeof(text) - (size_t) n, "\n[security]");
	return conf_edit(OTHER_CONF, "[security]", text, "");
}

/* The other node is refused for the folder of this setting, before it opens a group or a port. */
static int refused_for(const char *setting)
{
	char want[96];
	pid_t second = spawn(LOG2, OTHER_CONF, ROOT "/data-second-node", NULL);

	CHECK(second > 0);
	CHECK(wait_exit(second, 20000) == 1);
	snprintf(want, sizeof(want),
	         "another rrd already uses this folder, status %d (%s = ", (int) RR_ERR_EXISTS,
	         setting);
	CHECK(text_has(LOG2, want));
	CHECK(!text_has(LOG2, "group opened") && !text_has(LOG2, "server listening"));
	return 0;
}

/*
 * A second rrd with its own data directory, port and certificate is refused for each storage
 * folder that it shares with a running rrd, whichever setting or path leads to the folder.
 */
static int test_shared_folders(void)
{
	char cwd[256];
	char target[512];

	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
	CHECK(write_shared_conf(ROOT "/etc/rr-shared.conf") == 0);

	pid_t first = spawn(LOG, ROOT "/etc/rr-shared.conf", ROOT "/data-first", NULL);

	CHECK(first > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);

	CHECK(write_storage_conf("shared/txlog", NULL) == 0);
	CHECK(refused_for("txlog_dir") == 0);
	CHECK(write_storage_conf(NULL, "shared/topics") == 0);
	CHECK(refused_for("data_dir") == 0);
	CHECK(write_storage_conf("shared/txlog", "shared/topics") == 0);
	CHECK(refused_for("txlog_dir") == 0);

	/* The txlog_dir of the first is the data_dir of the second. */
	CHECK(write_storage_conf(NULL, "shared/txlog") == 0);
	CHECK(refused_for("data_dir") == 0);

	/* Another path to the same folder. */
	snprintf(target, sizeof(target), "%s/" ROOT "/shared/txlog", cwd);
	CHECK(symlink(target, ROOT "/txlog-link") == 0);
	CHECK(write_storage_conf("txlog-link", NULL) == 0);
	CHECK(refused_for("txlog_dir") == 0);
	CHECK(unlink(ROOT "/txlog-link") == 0);
	CHECK(wait_exit(first, 100) == -1);

	/* A killed rrd leaves no lock: the next start on its folders works. */
	CHECK(kill(first, SIGKILL) == 0);
	CHECK(wait_exit(first, 30000) == 128 + SIGKILL);
	first = spawn(LOG, ROOT "/etc/rr-shared.conf", ROOT "/data-first", NULL);
	CHECK(first > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(kill(first, SIGTERM) == 0);
	CHECK(wait_exit(first, 30000) == 0);
	return 0;
}

/* One node may name the same folder in two of its settings: it starts and stops as usual. */
static int test_one_folder_twice(void)
{
	static const char *const dirs[2] = {ROOT "/data-twice", ROOT "/one-folder"};
	static const char *const txlog[2] = {"both-here", "one-folder"};

	for (int i = 0; i < 2; i++) {
		/* First txlog_dir is data_dir, then both are the data directory too. */
		CHECK(write_storage_conf(txlog[i], txlog[i]) == 0);

		pid_t pid = spawn(LOG2, OTHER_CONF, dirs[i], NULL);

		CHECK(pid > 0);
		CHECK(wait_text(LOG2, "rrd) ready", 20000));
		CHECK(wait_text(LOG2, "group default is led by node", 20000));
		CHECK(kill(pid, SIGTERM) == 0);
		CHECK(wait_exit(pid, 30000) == 0);
		CHECK(!text_has(LOG2, "[ERROR]"));
	}

	return 0;
}

int main(void)
{
	CHECK(atexit(stop_children) == 0);
	CHECK(make_setup() == 0);
	CHECK(run_and_stop(SIGTERM, "SIGTERM") == 0);

	/* The second start recovers from the first stop, and SIGINT behaves the same. */
	CHECK(run_and_stop(SIGINT, "SIGINT") == 0);
	CHECK(test_ignored_signals() == 0);
	CHECK(test_file_limit() == 0);
	CHECK(test_reload() == 0);
	CHECK(test_repeated_signal() == 0);
	CHECK(test_second_instance() == 0);
	CHECK(test_check_only() == 0);
	CHECK(test_log_file() == 0);
	CHECK(test_log_file_refused() == 0);
	CHECK(test_forming_signal() == 0);
	CHECK(test_shared_storage() == 0);
	CHECK(test_shared_folders() == 0);
	CHECK(test_one_folder_twice() == 0);
	CHECK(test_shared_pid_file() == 0);
	CHECK(test_pid_file_refused_early() == 0);
	CHECK(test_pid_file_held() == 0);
	CHECK(test_pid_file_not_regular() == 0);
	CHECK(test_stale_pid_file() == 0);
	rm_tree(ROOT);
	puts("rrd_signal ok");
	return 0;
}
