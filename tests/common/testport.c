/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/platform/socket.h"

/*
 * fcntl locks never conflict inside one process, so the ports this process holds are kept here.
 * held[0, base) stay with their first user; held[base, handed) are handed out since the last
 * rewind; held[handed, held_count) wait to be handed out again.
 */
static uint16_t held[RRT_PORTS_MAX];
static unsigned held_count;
static unsigned base;
static unsigned handed;

/* Index of port in held, or held_count. */
static unsigned held_at(uint16_t port)
{
	unsigned i = 0;

	while (i < held_count && held[i] != port) {
		i++;
	}

	return i;
}

/* Moves held[i] into the handed-out part, so that rrt_port_reserve does not give it again. */
static void hand_out(unsigned i)
{
	if (i < handed) {
		return;
	}

	uint16_t port = held[i];

	held[i] = held[handed];
	held[handed] = port;
	handed++;
}

void rrt_port_mark(void)
{
	base = held_count;
	handed = held_count;
}

void rrt_port_rewind(void)
{
	handed = base;
}

/* The lock stays held while fd is open: the kernel drops it when the process exits. */
static int lock_port(const char *dir, uint16_t port)
{
	char path[128];
	struct flock fl = {0};

	snprintf(path, sizeof(path), "%s/%u.lock", dir, (unsigned) port);

	int fd = open(path, O_RDWR | O_CREAT, 0600);

	if (fd < 0) {
		return -1;
	}

	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;

	if (fcntl(fd, F_SETLK, &fl) != 0) {
		close(fd);
		return -1;
	}

	return fd;
}

static int binds_now(uint16_t port)
{
	rr_socket_t s;

	if (rr_socket_listen("127.0.0.1", port, &s) != RR_OK) {
		return 0;
	}

	rr_socket_close(&s);
	return 1;
}

static int port_dir(char *dir, size_t cap)
{
	rr_socket_init();
	snprintf(dir, cap, "/tmp/rr-test-ports-%u", (unsigned) getuid());

	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "rrt_port_reserve: cannot make %s (errno %d)\n", dir, errno);
		return -1;
	}

	return 0;
}

static int take(const char *dir, uint16_t port)
{
	if (held_at(port) < held_count) {
		return 0;
	}

	int fd = lock_port(dir, port);

	if (fd < 0) {
		return 0;
	}

	if (!binds_now(port)) {
		close(fd);
		return 0;
	}

	held[held_count++] = port;
	hand_out(held_count - 1);
	return 1;
}

int rrt_port_try(uint16_t port)
{
	char dir[64];
	unsigned at = held_at(port);

	if (at < held_count) {
		hand_out(at);
		return 1;
	}

	if (held_count == RRT_PORTS_MAX || port_dir(dir, sizeof(dir)) != 0) {
		return 0;
	}

	return take(dir, port);
}

uint16_t rrt_port_reserve(void)
{
	char dir[64];
	unsigned span = RRT_PORT_LAST - RRT_PORT_FIRST + 1u;

	/* A port that an earlier case used is handed out again, once nothing listens on it. */
	while (handed < held_count) {
		uint16_t port = held[handed];

		hand_out(handed);

		if (binds_now(port)) {
			return port;
		}
	}

	if (held_count == RRT_PORTS_MAX) {
		fprintf(stderr, "rrt_port_reserve: this process holds %u ports already\n", RRT_PORTS_MAX);
		return 0;
	}

	if (port_dir(dir, sizeof(dir)) != 0) {
		return 0;
	}

	/* Processes start at different points of the range, so they rarely try the same port. */
	unsigned start = ((unsigned) getpid() * 7919u + (unsigned) time(NULL)) % span;

	for (unsigned i = 0; i < span; i++) {
		uint16_t port = (uint16_t) (RRT_PORT_FIRST + (start + i) % span);

		if (take(dir, port)) {
			return port;
		}
	}

	fprintf(stderr, "rrt_port_reserve: no free port in %u to %u\n", RRT_PORT_FIRST, RRT_PORT_LAST);
	return 0;
}
