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
	rm_tree(ROOT);
	puts("rrd_signal ok");
	return 0;
}
