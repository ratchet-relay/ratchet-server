/* SPDX-License-Identifier: AGPL-3.0-only */
/* posix_openpt, grantpt, unlockpt and ptsname are XSI, not in POSIX.1-2008 base. */
#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Usage: pty_type <prompt> <line> <command> [arguments]
 * Runs the command on a new pseudo terminal, copies its output to standard output and types the
 * line once the output shows the prompt. Exits with the command's exit code, 124 on a timeout and
 * 125 when it cannot run the command.
 */

#define TIMEOUT_S 60
#define EXIT_TIMEOUT 124
#define EXIT_HELPER 125

static char seen[65536];
static size_t seen_len;

static int write_all(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, buf, len);

		if (n < 0 && errno == EINTR) {
			continue;
		}

		if (n <= 0) {
			return -1;
		}

		buf += n;
		len -= (size_t) n;
	}

	return 0;
}

static void run_child(const char *slave, char **argv)
{
	if (setsid() < 0) {
		_exit(EXIT_HELPER);
	}

	int fd = open(slave, O_RDWR);

	if (fd < 0 || dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
		_exit(EXIT_HELPER);
	}

	if (fd > 2) {
		close(fd);
	}

	/* NOLINTNEXTLINE(clang-analyzer-optin.taint.GenericTaint): runs the command it is given. */
	execvp(argv[0], argv);
	_exit(EXIT_HELPER);
}

/* Records output so the prompt is found even when it arrives in pieces. */
static void note_output(const char *buf, size_t len)
{
	size_t room = sizeof(seen) - 1 - seen_len;
	size_t take = len < room ? len : room;

	memcpy(seen + seen_len, buf, take);
	seen_len += take;
	seen[seen_len] = '\0';
}

static int wait_child(pid_t pid)
{
	int st;

	while (waitpid(pid, &st, 0) < 0) {
		if (errno != EINTR) {
			return EXIT_HELPER;
		}
	}

	if (WIFEXITED(st)) {
		return WEXITSTATUS(st);
	}

	return WIFSIGNALED(st) ? 128 + WTERMSIG(st) : EXIT_HELPER;
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fputs("usage: pty_type <prompt> <line> <command> [arguments]\n", stderr);
		return EXIT_HELPER;
	}

	const char *prompt = argv[1];
	const char *line = argv[2];
	int master = posix_openpt(O_RDWR | O_NOCTTY);

	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) {
		perror("pty_type: pseudo terminal");
		return EXIT_HELPER;
	}

	const char *slave = ptsname(master);

	if (slave == NULL) {
		perror("pty_type: ptsname");
		return EXIT_HELPER;
	}

	pid_t pid = fork();

	if (pid < 0) {
		perror("pty_type: fork");
		return EXIT_HELPER;
	}

	if (pid == 0) {
		close(master);
		run_child(slave, argv + 3);
	}

	time_t deadline = time(NULL) + TIMEOUT_S;
	int typed = 0;

	for (;;) {
		if (time(NULL) > deadline) {
			fputs("pty_type: timed out\n", stderr);
			kill(pid, SIGKILL);
			wait_child(pid);
			return EXIT_TIMEOUT;
		}

		struct pollfd p = {.fd = master, .events = POLLIN};
		int ready = poll(&p, 1, 100);

		if (ready < 0 && errno == EINTR) {
			continue;
		}

		if (ready < 0) {
			perror("pty_type: poll");
			kill(pid, SIGKILL);
			wait_child(pid);
			return EXIT_HELPER;
		}

		if (ready == 0) {
			continue;
		}

		char buf[4096];
		ssize_t n = read(master, buf, sizeof(buf));

		if (n < 0 && errno == EINTR) {
			continue;
		}

		/* Linux reports EIO and macOS end of file once the command closed the terminal. */
		if (n <= 0) {
			break;
		}

		if (write_all(1, buf, (size_t) n) != 0) {
			perror("pty_type: write");
		}

		if (!typed) {
			note_output(buf, (size_t) n);

			if (strstr(seen, prompt) != NULL) {
				typed = 1;

				if (write_all(master, line, strlen(line)) != 0 || write_all(master, "\n", 1) != 0) {
					perror("pty_type: type");
				}
			}
		}
	}

	close(master);
	return wait_child(pid);
}
