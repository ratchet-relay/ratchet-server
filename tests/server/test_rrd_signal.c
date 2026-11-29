#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "platform/dir.h"
#include "platform/file.h"
#include "platform/socket.h"
#include "storage/metafile.h"
#include "testpki.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define ROOT "test_rrd_signal.d"
#define LOG ROOT "/rrd.log"
#define GROUP_DIR ROOT "/data/txlog/1"

static void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

static uint16_t free_port(void)
{
	rr_socket_t s;
	uint16_t port = 0;

	if (rr_socket_listen("127.0.0.1", 0, &s) == RR_OK) {
		rr_socket_port(&s, &port);
		rr_socket_close(&s);
	}

	return port;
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
	uint16_t port = free_port();
	FILE *f;

	CHECK(port != 0);
	rm_tree(ROOT);
	CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
	CHECK(rr_dir_create(ROOT) == RR_OK && rr_dir_create(ROOT "/etc") == RR_OK);
	snprintf(cert, sizeof(cert), "%s/" ROOT "/etc/node.crt", cwd);
	snprintf(key, sizeof(key), "%s/" ROOT "/etc/node.key", cwd);
	snprintf(ca_path, sizeof(ca_path), "%s/" ROOT "/etc/ca.crt", cwd);
	CHECK(rrt_ca_create(&ca, "rrd signal test ca") == 0);
	CHECK(rrt_ca_write(&ca, ca_path) == 0);
	CHECK(rrt_issue(&ca, "spiffe://rr.test/node/1", cert, key) == 0);
	rrt_ca_free(&ca);

	f = fopen(ROOT "/etc/rr.conf", "w");
	CHECK(f != NULL);
	fprintf(f,
	        "[cluster]\nnode_id = 1\n\n[server]\nlisten_addr = 127.0.0.1\nlisten_port = %u\n"
	        "tls_cert = %s\ntls_key = %s\ntls_ca = %s\n\n[security]\nencryption = false\n\n"
	        "[topic_defaults]\nencryption = false\n\n[logging]\nlevel = info\n",
	        (unsigned) port, cert, key, ca_path);
	fclose(f);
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
	for (long waited = 0; waited < ms; waited += 20) {
		if (log_has(text)) {
			return 0;
		}

		sleep_ms(20);
	}

	return 1;
}

static pid_t start_rrd(void)
{
	/* The log of the last run must not satisfy wait_log before the new child truncates it. */
	unlink(LOG);

	pid_t pid = fork();

	if (pid == 0) {
		int fd = open(LOG, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (fd < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
			_exit(90);
		}

		execl(RRD_PATH, "rrd", "--config", ROOT "/etc/rr.conf", "-D", ROOT "/data", (char *) NULL);
		_exit(91);
	}

	return pid;
}

/* The exit status of the child within ms, or -1 when it still runs. */
static int wait_exit(pid_t pid, long ms)
{
	for (long waited = 0; waited < ms; waited += 20) {
		int status = 0;
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid) {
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
	CHECK(kill(pid, sig) == 0);
	CHECK(wait_exit(pid, 30000) == 0);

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

/* SIGHUP changes nothing: the server runs on and a later SIGTERM still stops it. */
static int test_hup_ignored(void)
{
	pid_t pid = start_rrd();

	CHECK(pid > 0);
	CHECK(wait_log("rrd) ready", 20000) == 0);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_log("reload is not supported", 5000) == 0);
	CHECK(wait_exit(pid, 300) == -1);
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

int main(void)
{
	CHECK(make_setup() == 0);
	CHECK(run_and_stop(SIGTERM, "SIGTERM") == 0);

	/* The second start recovers from the first stop, and SIGINT behaves the same. */
	CHECK(run_and_stop(SIGINT, "SIGINT") == 0);
	CHECK(test_hup_ignored() == 0);
	CHECK(test_repeated_signal() == 0);
	rm_tree(ROOT);
	puts("rrd_signal ok");
	return 0;
}
